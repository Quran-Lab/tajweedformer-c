/* The model downloader: the folder's signed manifest, then the CPU set (the tokens, the calibration, the engine
 * files of the contexts asked for and the sample clips; never the expected table of 2.x builds, CoreML or NPU
 * files, and the reference data only when it is asked for by its role), each file resumed with HTTP Range from
 * its .part and checked against its size and SHA-256, then moved into place. Layout 3 (manifest format 3): the
 * profile comes from the tags, gzip files are checked as stored, decoded and checked again, and only the decoded
 * file is kept. The manifest is written last, so a folder with a manifest.json is complete for what was asked.
 *
 * 3.1.3: every request of one download goes on one kept connection; a request ends when no byte arrives for 30 s
 * (it has no limit on its whole time); and a file whose transfer breaks is resumed inside the call from its .part,
 * with the validator of the answer that started it, at most five times (fetch_raw).
 *
 * SPEC 2a: files come from the build's folder (/models/{repo}/{build}/{folder}/{path}, immutable); the manifest must
 * name its version in the signed text, the version must be the one the signed config named, and the manifest's
 * SHA-256 must start with the build the config named. SDK 4.0 (18.4.5): the config names no base; every file after the
 * lease comes only from the model folder the lease answer named. An answer without one (every answer carries it)
 * downloads nothing: an invalid response (as the Apple SDK, 018935d).
 *
 * SDK 4.0.1 (ENDPOINTS_40.md 28.4): the folder is a PATH, asked of the `models` hosts in their failover order
 * (tf_endpoints.c), manifest and files alike; there is no fixed manifest host (4.0.0 read the manifest from
 * cdn.quranlab.ai whatever the lease said). The manifest comes from the folder of the lease the install holds for the
 * build, else from the folder the API names in every lease answer for it (MODEL_BASE's path, the repo, the build, the
 * config's folder); the files from the lease answer's folder. A lease base whose host is not one of the role's is asked
 * first. A file's resume after an unreachable failure (16.2's five, with their pauses) goes to the next host, cycling,
 * with Range and no If-Range: the validator is kept with the host that gave it and sent to that host only. Size and
 * SHA-256 decide, whatever host served the bytes; the next file starts at the host that answered last.
 *
 * SDK 4.0 (PROTECTED_MODEL.md 18.2): every model file of an encrypted build is a qle1 container. Its CDN form is
 * downloaded as it is served (<dest>/cdn/<decoded path>.qle), checked against the container's signed size and
 * SHA-256 (16.1), and handed to the Core (o->install), which turns it into the device form (<dest>/dev/<decoded
 * path>.qld) and checks the plaintext's SHA-256 inside; the CDN form is deleted after. No plaintext of a model file
 * is ever written. The manifest's acceptance is followed by o->after_manifest (the lease, which the install needs).
 * The build's layout file is installed before the files whose install mark it keys. Plain entries (the calibration,
 * the sample clips) are public data and stored as in 3.x.
 *
 * 4.0.1 (perf_plan row 5): the files of one call download on up to tf__download_lanes (4) lanes at once, each on its
 * own kept connection, the largest first, so the weights start at once and the small files fill the other lanes.
 * Each file is hashed as its bytes are written (a resumed file hashes the bytes it already had first), so no file is
 * read again after its last byte. With a lease hook the lanes start before it, from the build's folder the manifest
 * came from (through the models hosts), while the hook makes the install key (a TPM key on Windows: about 1.5 s),
 * attests and asks the lease on the caller's thread; nothing is installed before the lease is in, and the files are
 * used only when the lease answer names that same folder (its path: the host does not matter, 28.4). Another folder: what the lanes fetched is dropped and the
 * files come from the lease answer's folder. No lease (an error, or an answer without a folder): every file this
 * call fetched is removed before the error goes on. The Core's installs stay on the caller's thread, one at a time,
 * the layout first; the progress callback is called on the caller's thread.
 *
 * 4.0.5 (STEERING_40.md 34.4): a model file's request, or a resume, with no status 1.5 s after it was sent is also sent,
 * unchanged but for If-Range, to the next host of the order; the first status decides (taken: that transfer goes on and
 * the other is cancelled before it writes a byte; a refusal or a slow down end it; unreachable leaves it to the other,
 * and when both are, the order goes on after both).
 * 4.0.5 (SPLIT_40.md section 35): the download's largest file is its split file. While its request runs, the decide of
 * 35.6 (tf_split.c) reads its bytes, the other files' bytes per host and a tick every 500 ms; what it asks for is done
 * here: a range of the file on a second host (each on a thread of its own, written in place in the partial file), a cut
 * of a request at a byte (nothing at or past it is written), a remainder resumed, P. While a range of the file is in
 * flight the written ranges are kept beside the partial file (<file>.part.ranges), so a process that ends resumes each
 * missing range at its next start. The file's SHA-256 is made over its bytes in order as the file's request writes them,
 * then over the rest, read back once; a mismatch with two hosts asks the host that brought the most bytes for the
 * others' ranges (35.7). */
#ifndef _CRT_SECURE_NO_WARNINGS
#define _CRT_SECURE_NO_WARNINGS
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "tf_internal.h"
#include "tf_thread.h"
#ifdef _WIN32
#include <io.h>
#else
#include <unistd.h>
#endif

int tf_gunzip_file(const char *in_path, const char *out_path);

/* 24.3: a model file that cannot be written or moved into place is the download's storage failure */
static int on_storage(int rc) {
  tf__cause_now(rc, "download", "storage", 0, NULL, NULL);
  return rc;
}

int tf__download_stall_ms = 30000;
int tf__download_pause_ms = 1000;
int tf__download_lanes = 4;
int tf__download_early = 1;
int tf__download_rereads; /* tests: files read again after their last byte (a transport that gave no on_data) */

TfDownload tf__download_defaults(void) {
  TfDownload o;
  memset(&o, 0, sizeof o);
  o.repo = "Quran-Lab/tajweedformer-v4";
  o.folder = "sdk/v4.0";
  return o;
}

/* 4.0.1: what the lanes of one call share, under `lock`: the progress, the caller's counters, the call's stop */
typedef struct {
  TfMutex lock;
  TfCond cv;             /* a lane finished a file, failed or ended; bytes came */
  const TfDownload *o;   /* the caller's options: fetched and resumed are written under the lock only */
  long long done, total; /* bytes as stored, over the files asked for */
  volatile int stop;     /* every lane's cancel flag: tf__http_cancel(&stop) ends the call's requests in flight */
  /* 4.0.5 (SPLIT_40.md): the download's split file (its largest), the switch read at its start, and the split file's run
   * while one is going (the other files' bytes and unreachable hosts are its `lane` and `host_out` events) */
  const TfJson *split_f;
  TfSplitSwitch sw;
  int in_share;
  struct SplitRun *split;
  char last_host[TF_EP_HOST]; /* 34.9.7: the host of the download's last request (its outcome) */
  double first_byte;          /* 38.8: tf__now_s of the first byte that came over the network (0: none yet) */
  long long kept;             /* 38.8: the kept bytes the download used */
  char file_host[TF_EP_HOST]; /* and of its last file in place */
} Shared;
typedef struct {
  const TfDownload *o;   /* this lane's options: the caller's, with the call's stop as the cancel flag */
  Shared *sh;
  TfHttpConn *conn;      /* 3.1.3: one kept connection to the model host per lane */
  char base[512];        /* where files are read: the lease answer's model folder (ends in '/'), or, before the
                            lease, the build's folder the manifest came from (4.0.1) */
  long long counted;     /* the bytes of the file in hand counted in sh->done */
  int touched;           /* this call wrote bytes of the file in hand */
  /* 4.0.1 (28.4): the models hosts, the folder's path every request asks for, and a base's host that is not one of
   * the role's (asked first; first_origin: a test's stand-in base, reached there) */
  TfEndpoints *ep;
  char path[512], first[TF_EP_HOST], first_origin[300];
  const TfJson *cur_f; /* 4.0.5: the manifest entry this lane fetches */
} Run;
/* one request for a file: what the transport's callbacks need */
typedef struct {
  Run *run;
  const char *host;       /* 4.0.1: the host this request goes to (the validator of a file is kept with its host) */
  int fallback;           /* 4.0.1: this file has been asked of more than one host (24.2 fallback); 4.0.2: when this
                           * request asks its host, that host counted */
  int fallback_held;      /* 4.0.2: the same when this request's host is held (28.11) and not asked */
  const char *part;       /* the partial file the body goes to; NULL for the manifest */
  const char *whole;      /* where a whole file sent for a range goes, beside the partial file */
  long long from;         /* the request's first byte */
  long long size;         /* the file's size, from the manifest */
  char etag[80];          /* the validator of a whole file that came for a range, until it is in place */
  TfSha256 sha;           /* 4.0.1: the file's bytes from its first, as they are written */
  long long hashed;       /* how many went into sha */
  double t_sent, t_head;  /* 4.0.2 (34.6): when this request went out and when its status came (tf__dl_now) */
  int asked, headed;      /* 4.0.2: this request went to its host (a held host's answer is none); its status came */
  long long got;          /* and the bytes its body brought */
  /* 4.0.5 (34.4): this request's race with its second request (NULL: none), its side, and what decided it */
  struct Hedge *hedge;
  int hedge_i, lost;
  volatile int own_cancel; /* cancels this request alone (the loser of 34.4, a cut of section 35) */
  const char *hedge_host;  /* the next host of the order, for the second request (NULL: none) */
  /* 4.0.5 (section 35): the split file's run, this request's index in it (-1 before its status), and its cut */
  struct SplitRun *sr;
  int sr_ix;
  volatile long long stop;
  int hedged_to, hedged_both; /* 34.4: the second request's answer is this one's; both were unreachable */
  struct Catch *catchup;      /* 38.5: the kept bytes hashed beside the transfer */
  long long hole_end;         /* 35.8: the end of the missing range this request asks for (a resume after a restart) */
  int nolen;                  /* a 2xx whose body declared no length: its bytes are never resumed from (a captive
                               * portal's page or another object; only a length is a promise of the file) */
} Xfer;

/* The network failures of one file that one call rides out: after each the call waits (tf__download_pause_ms,
 * doubling: 1, 2, 4, 8, 16 s) and resumes from the partial file; the failure after the fifth resume is the
 * call's error. Progress does not start the count again: with it a server that sends a little and breaks off
 * each time could hold one call for hours, and nothing is lost at the bound, because the partial file and its
 * validator stay and the next call goes on from them with five resumes of its own. */
#define TF_DOWNLOAD_RESUMES 5

static long long file_size(const char *p) {
  FILE *f = fopen(p, "rb");
  if (!f) return -1;
  fseek(f, 0, SEEK_END);
  const long long n = ftell(f);
  fclose(f);
  return n;
}

static int ctx_wanted(const char *ctx, size_t n, const char *contexts) {
  if (!contexts) return 1;
  for (const char *s = contexts; *s;) {
    const char *e = strchr(s, ',');
    const size_t k = e ? (size_t)(e - s) : strlen(s);
    if (k == n && !strncmp(s, ctx, n)) return 1;
    if (!e) break;
    s = e + 1;
  }
  return 0;
}
/* layout 1/2 (manifest format 2): top-level files and engine context folders; the expected table of a 2.x folder
 * is never fetched */
static int in_profile2(const char *path, const char *contexts, const char *only_role) {
  if (only_role) return 0;
  if (!strncmp(path, "coreml/", 7) || !strncmp(path, "npu/", 4) || !strcmp(path, "expected_tj3.zfx")) return 0;
  const char *slash = strchr(path, '/');
  if (!slash) return 1;
  if (strchr(slash + 1, '/')) return 0;
  if (!strncmp(path, "selftest/", 9)) return 1;
  return ctx_wanted(path, (size_t)(slash - path), contexts);
}
/* layout 3: 1 when a format 3 entry belongs to what is asked for, 0 when not, -1 when its platforms field is
 * malformed. platforms is "*" (every platform; what make_manifest3.py writes and the signed text carries) or a
 * list of platform names (a list may also hold "*"). The profile: platform native or *, soc *, need required,
 * context * or one asked for; plus the sample clips (role selftest, optional in the manifest); minus the roles
 * expected (2.x builds: the scorer's table, never read by 3.0) and reference (fetched only by its role). */
static int in_profile3(const TfJson *f, const char *contexts, const char *only_role, int want_recited);
/* 4.1.0: 1 when the download of `contexts` (the CPU set) takes the manifest's entry f, 0 when not, -1 for a bad entry */
int tf__download_wants(const TfJson *m, const TfJson *f, const char *contexts, int want_recited) {
  const TfJson *fm = tf_json_get(m, "format");
  if (fm && fm->type == TJ_NUM && (int)fm->num == 3) return in_profile3(f, contexts, NULL, want_recited);
  return in_profile2(tf_json_str(tf_json_get(f, "path")), contexts, NULL);
}
static int in_profile3(const TfJson *f, const char *contexts, const char *only_role, int want_recited) {
  const char *need = tf_json_str(tf_json_get(f, "need")), *cx = tf_json_str(tf_json_get(f, "context"));
  const char *soc = tf_json_str(tf_json_get(f, "soc")), *role = tf_json_str(tf_json_get(f, "role"));
  const TfJson *pl = tf_json_get(f, "platforms");
  int plat = 0;
  if (pl && pl->type == TJ_STR) {
    if (strcmp(pl->str, "*")) return -1;
    plat = 1;
  } else if (pl && pl->type == TJ_ARR) {
    for (int k = 0; k < pl->n; ++k) {
      if (!tf_json_str(&pl->kids[k])) return -1;
      if (!strcmp(pl->kids[k].str, "native") || !strcmp(pl->kids[k].str, "*")) plat = 1;
    }
  } else {
    return -1;
  }
  if (!plat || (soc && strcmp(soc, "*"))) return 0;
  const int ctx_ok = !cx || !strcmp(cx, "*") || ctx_wanted(cx, strlen(cx), contexts);
  if (only_role) return role && !strcmp(role, only_role) && ctx_ok;
  if (role && (!strcmp(role, "expected") || !strcmp(role, "reference"))) return 0;
  if (role && !strcmp(role, "selftest")) return ctx_ok;
  if (role && !strcmp(role, "recited")) return want_recited && ctx_ok; /* 17.1, 17.5: optional in the manifest */
  if (!need || strcmp(need, "required")) return 0;
  return ctx_ok;
}

static int file_ok(const char *full, long long size, const char *sha_hex) {
  uint8_t want[32], got[32];
  long long n = 0;
  return !tf_hex_decode(sha_hex, want, 32) && !tf_sha256_file(full, got, &n) && n == size && !memcmp(got, want, 32);
}

/* {prefix}/{repo}/{revision}/{folder}/: the build's folder as the API names it in every lease answer (MODEL_BASE's
 * path, /models). 4.0.1: a path, asked of the models hosts (28.4); the legacy /hf/ shape of a bare host is gone with
 * the fixed host. Returns 0, or -1 when it does not fit in n bytes. */
int tf__model_folder(char *out, size_t n, const char *prefix, const char *repo, const char *revision, const char *folder) {
  size_t pl = strlen(prefix);
  while (pl && prefix[pl - 1] == '/') pl--;
  const int w = snprintf(out, n, "%.*s/%s/%s/%s/", (int)pl, prefix, repo, revision, folder);
  return w < 0 || (size_t)w >= n ? -1 : 0;
}
/* the folder a base names: its path, and its host when that is not one of the role's (asked first); a path alone is
 * the folder on the models hosts. A base that is no base of 28.4 (a test's stand-in, tf__lease_test_base) is reached
 * at its own origin. 0 when it names none. */
static int folder_of(Run *run, const char *base) {
  char host[TF_EP_HOST], path[512];
  run->first[0] = run->first_origin[0] = 0;
  if (base && base[0] == '/' && strlen(base) < sizeof run->path && base[strlen(base) - 1] == '/' && !strstr(base, "..")) {
    snprintf(run->path, sizeof run->path, "%s", base); /* a folder's path alone: the models hosts in their order */
    return 1;
  }
  if (tf__ep_base_parts(base, host, path, sizeof path)) {
    snprintf(run->path, sizeof run->path, "%s", path);
    snprintf(run->first, sizeof run->first, "%s", host);
    return 1;
  }
  const char *a = base && tf__lease_test_base ? strstr(base, "://") : NULL;
  const char *slash = a ? strchr(a + 3, '/') : NULL;
  if (!slash || strlen(slash) >= sizeof run->path || (size_t)(slash - base) >= sizeof run->first_origin) return 0;
  snprintf(run->first_origin, sizeof run->first_origin, "%.*s", (int)(slash - base), base);
  snprintf(run->first, sizeof run->first, "%.*s", (int)(slash - a - 3), a + 3);
  snprintf(run->path, sizeof run->path, "%s", slash);
  return 1;
}
static void origin_of(const Run *run, const char *host, char *out, size_t n) {
  if (run->first_origin[0] && !strcmp(host, run->first)) snprintf(out, n, "%s", run->first_origin);
  else tf__ep_origin(run->ep, TF_EP_MODELS, host, out, n);
}

/* 4.0.1 (28.4): two bases name the same folder when their paths are the same, whatever host each names */
static int same_folder(const char *a, const char *b) {
  Run x, y;
  memset(&x, 0, sizeof x);
  memset(&y, 0, sizeof y);
  return folder_of(&x, a) && folder_of(&y, b) && !strcmp(x.path, y.path);
}
int tf__download_same_folder(const char *a, const char *b) { return same_folder(a, b); }

/* ------------------------------------------------------------------ 4.0.5: section 35's run of the split file */
int tf__hedge_ms = 1500;
const TfSplitSwitch *tf__split_test_switch;
int tf__split_test_in_share;
const char *tf__split_conn = "other";
/* 35.6: the process memory, every decide's, under its lock (taken inside a run's lock, never around one) */
static TfMutex g_mem_lock;
static volatile long g_mem_state; /* 0, 1 (being made), 2 (ready) */
static TfSplitMem g_mem;
static void mem_ready(void) {
#ifdef _WIN32
  if (InterlockedCompareExchange(&g_mem_state, 1, 0) == 0) {
#else
  if (__sync_bool_compare_and_swap(&g_mem_state, 0, 1)) {
#endif
    tf_mutex_init(&g_mem_lock);
    g_mem_state = 2;
  }
  while (g_mem_state != 2) tf__sleep_ms(1);
}
void tf__split_mem_reset(void) {
  mem_ready();
  tf_mutex_lock(&g_mem_lock);
  memset(&g_mem, 0, sizeof g_mem);
  tf_mutex_unlock(&g_mem_lock);
}
void tf__split_mem_get(TfSplitMem *out) {
  mem_ready();
  tf_mutex_lock(&g_mem_lock);
  *out = g_mem;
  tf_mutex_unlock(&g_mem_lock);
}
static int mem_bad_host(const char *host) {
  mem_ready();
  tf_mutex_lock(&g_mem_lock);
  int bad = 0;
  for (int i = 0; i < g_mem.n_bad && !bad; ++i) bad = !strcmp(g_mem.bad[i], host);
  tf_mutex_unlock(&g_mem_lock);
  return bad;
}
static long long split_now(void) { return (long long)(tf__dl_now() * 1000.0 + 0.5); }

#define SR_REQS 32
typedef struct SrReq {
  char id[TF_SPLIT_ID];
  char host[TF_EP_HOST];
  long long lo, end, pos;     /* its range, and the next byte it writes */
  volatile long long stop;    /* a range's own cut (the file's request's is its Xfer's) */
  volatile long long *stopp;  /* where the cut is written */
  volatile int cancel;        /* a range's own cancel */
  volatile int *cancelp;      /* the flag that cancels it alone */
  int range, ended, taken, failed; /* a range of the decide (on its thread); it ended; its status was taken; it was not */
  TfThread th;
  int th_on;
  struct SplitRun *sr;
  /* 34.6: its request in the day's counts */
  double t_sent, t_head;
  long long got;
} SrReq;
typedef struct SplitRun {
  TfMutex lock;
  TfCond cv;
  TfSplit *d;
  Run *run;
  char rel[512], part[1100], ranges[1120];
  long long size, from0; /* the file's size; the bytes already in the partial file before its request */
  SrReq q[SR_REQS];
  int nq, nmain;
  long long todo[8][2]; /* resume actions, for the lane */
  int ntodo;
  int refused, restart, ranged, p_set, quit, cancelled;
  TfHttpResponse refusal;
  char refused_host[TF_EP_HOST];
  TfThread tick;
  int tick_on;
  long long wasted, range_bytes; /* 35.9 wasted; the bytes the ranges wrote (they count in the progress themselves) */
  char order[TF_EP_MAX][TF_EP_HOST];
  int n_order, main_ix;
} SplitRun;
static void sr_do(SplitRun *sr, const TfSplitAct *a, int n);
/* one event of the run's decide and what it asks (the run's lock held) */
static void sr_event(SplitRun *sr, TfSplitEv *ev) {
  TfSplitAct acts[24];
  mem_ready();
  tf_mutex_lock(&g_mem_lock);
  const int n = tf__split_event(sr->d, ev, acts, 24);
  tf_mutex_unlock(&g_mem_lock);
  sr_do(sr, acts, n);
  tf_cond_signal(&sr->cv);
}
static SrReq *sr_find(SplitRun *sr, const char *id) {
  for (int i = 0; i < sr->nq; ++i)
    if (!strcmp(sr->q[i].id, id)) return &sr->q[i];
  return NULL;
}
/* 34.6, 35.9: counts of a request of the split file */
static void sr_count(SplitRun *sr, const char *host, const char *field, long long n) {
  if (sr->run->o->client) tf__client_count_split(sr->run->o->client, host, field, n);
}
/* the written ranges beside the partial file (35.8): what each request wrote, less what may not have left the transport's
 * buffer yet (a range still running claims up to 256 KiB less than it reached), so a process that ends never claims a byte
 * that is not in the file */
static void sr_map_write(SplitRun *sr) {
  TfBuf b;
  tf_buf_init(&b);
  tf_buf_printf(&b, "{\"v\":1,\"size\":%lld,\"have\":[[0,%lld]", sr->size, sr->from0);
  for (int i = 0; i < sr->nq; ++i) {
    const SrReq *r = &sr->q[i];
    long long hi = r->ended ? r->pos : r->pos - (256 << 10);
    if (hi > r->lo) tf_buf_printf(&b, ",[%lld,%lld]", r->lo, hi);
  }
  tf_buf_puts(&b, "]}\n");
  if (b.p) tf_write_file(sr->ranges, b.p, b.n);
  tf_buf_free(&b);
}
/* the bytes [0, size) all written: every request's [lo, pos) and what was there before */
static int sr_covered(const SplitRun *sr) {
  long long iv[SR_REQS + 1][2];
  int n = 0;
  iv[n][0] = 0;
  iv[n++][1] = sr->from0;
  for (int i = 0; i < sr->nq; ++i)
    if (sr->q[i].pos > sr->q[i].lo) {
      iv[n][0] = sr->q[i].lo;
      iv[n++][1] = sr->q[i].pos;
    }
  long long reach = 0;
  for (int done = 0; !done;) {
    done = 1;
    for (int i = 0; i < n; ++i)
      if (iv[i][0] <= reach && iv[i][1] > reach) {
        reach = iv[i][1];
        done = 0;
      }
  }
  return reach >= sr->size;
}
static int sr_running(const SplitRun *sr) {
  for (int i = 0; i < sr->nq; ++i)
    if (!sr->q[i].ended) return 1;
  return 0;
}
static void sr_range_main(void *arg);

/* the file in hand counts `v` bytes in the progress (bytes of the files asked for that are here) */
static void set_counted(Run *run, long long v) {
  if (v == run->counted) return;
  Shared *sh = run->sh;
  tf_mutex_lock(&sh->lock);
  sh->done += v - run->counted;
  tf_cond_signal(&sh->cv);
  tf_mutex_unlock(&sh->lock);
  run->counted = v;
}
/* bytes that came over the network in this call (the telemetry's downloads entry counts them) */
static void net_bytes(void *user, long long n) {
  Xfer *x = (Xfer *)user;
  x->got += n;
  Run *run = x->run;
  Shared *sh = run->sh;
  if (x->sr && x->sr_ix >= 0) {
    /* 35.6: the split file's request wrote n more bytes */
    SplitRun *sr = x->sr;
    tf_mutex_lock(&sr->lock);
    SrReq *q = &sr->q[x->sr_ix];
    q->pos += n;
    q->got += n;
    TfSplitEv ev = {TF_SE_BYTES, split_now(), q->id, NULL, NULL, 0, 0, n, 0};
    sr_event(sr, &ev);
    tf_mutex_unlock(&sr->lock);
  } else {
    /* 35.6 `lane`: another file's bytes count in their host's rate (the download's lock is held while the split run is
     * used: the run's lane takes it away under that lock, so it is never used after its end) */
    tf_mutex_lock(&sh->lock);
    SplitRun *sr = sh->split;
    if (sr && x->host) {
      tf_mutex_lock(&sr->lock);
      TfSplitEv ev = {TF_SE_LANE, split_now(), NULL, x->host, NULL, 0, 0, n, 0};
      if (!sr->quit) sr_event(sr, &ev);
      tf_mutex_unlock(&sr->lock);
    }
    tf_mutex_unlock(&sh->lock);
  }
  run->touched = 1;
  tf_mutex_lock(&sh->lock);
  if (sh->o->fetched) *sh->o->fetched += n;
  sh->done += n;
  if (!sh->first_byte) sh->first_byte = tf__now_s();
  tf_cond_signal(&sh->cv);
  tf_mutex_unlock(&sh->lock);
  run->counted += n;
}
static int hash_prefix(const char *path, long long n, TfSha256 *c);
/* 4.0.5 (CONTINUITY_40.md 38.5 item 2): the kept bytes of a partial file are hashed beside the transfer, never read whole
 * before its first request. A thread hashes them while the request goes out; the bytes that arrive before it is done
 * wait in memory (32 MiB at most: a hash runs far faster than a download), then every new byte is hashed as it is
 * written. Past the cap (or a read that fails) the file is read back once at its end, as before 4.0.1. */
#define CATCH_CAP (32LL << 20)
typedef struct Catch {
  TfMutex lock;
  TfSha256 sha;
  long long hashed, from;
  int stream, overflow, failed;
  unsigned char *q;
  size_t qn, qcap;
  const char *path;
  TfThread th;
  int on;
} Catch;
static void catch_main(void *arg) {
  Catch *k = (Catch *)arg;
  TfSha256 c;
  tf_sha256_init(&c);
  const int bad = hash_prefix(k->path, k->from, &c);
  tf_mutex_lock(&k->lock);
  if (bad) {
    k->failed = 1;
  } else {
    k->sha = c;
    k->hashed = k->from;
    if (k->qn) {
      tf_sha256_update(&k->sha, k->q, k->qn);
      k->hashed += (long long)k->qn;
    }
  }
  free(k->q);
  k->q = NULL;
  k->qn = k->qcap = 0;
  k->stream = 1;
  tf_mutex_unlock(&k->lock);
}
/* 4.0.1: the same bytes into the file's hash, in the order they were written */
static void on_data(void *user, const void *p, size_t n) {
  Xfer *x = (Xfer *)user;
  Catch *k = x->catchup;
  if (k) {
    tf_mutex_lock(&k->lock);
    if (k->stream) {
      if (!k->failed && !k->overflow) {
        tf_sha256_update(&k->sha, p, n);
        k->hashed += (long long)n;
      }
    } else if (!k->overflow) {
      if (k->qn + n > (size_t)CATCH_CAP) {
        k->overflow = 1;
        free(k->q);
        k->q = NULL;
        k->qn = k->qcap = 0;
      } else {
        if (k->qn + n > k->qcap) {
          size_t cap = k->qcap ? k->qcap * 2 : 1 << 20;
          while (cap < k->qn + n) cap *= 2;
          unsigned char *nq = (unsigned char *)realloc(k->q, cap);
          if (!nq) {
            k->overflow = 1;
          } else {
            k->q = nq;
            k->qcap = cap;
          }
        }
        if (!k->overflow) {
          memcpy(k->q + k->qn, p, n);
          k->qn += n;
        }
      }
    }
    tf_mutex_unlock(&k->lock);
    return;
  }
  tf_sha256_update(&x->sha, p, n);
  x->hashed += (long long)n;
}
/* the hash of the kept bytes and of what came since, into the Xfer (hashed -1: the file is read back at its end) */
static void catch_finish(Xfer *x) {
  Catch *k = x->catchup;
  if (!k) return;
  if (k->on) tf_thread_join(k->th);
  if (!k->on) catch_main(k); /* no thread could start: hashed here */
  x->sha = k->sha;
  x->hashed = k->failed || k->overflow ? -1 : k->hashed;
  free(k->q);
  tf_mutex_destroy(&k->lock);
  free(k);
  x->catchup = NULL;
}
static void catch_start(Xfer *x, const char *part, long long from) {
  Catch *k = (Catch *)calloc(1, sizeof *k);
  if (!k) {
    x->hashed = hash_prefix(part, from, &x->sha) ? -1 : from;
    return;
  }
  tf_mutex_init(&k->lock);
  tf_sha256_init(&k->sha);
  k->from = from;
  k->path = part;
  x->catchup = k;
  k->on = !tf_thread_start(&k->th, catch_main, k);
}
/* the first n bytes of a partial file into the hash (a resume hashes what it already has once); -1 when it cannot */
static int hash_prefix(const char *path, long long n, TfSha256 *c) {
  FILE *f = fopen(path, "rb");
  if (!f) return -1;
  unsigned char buf[1 << 16];
  long long left = n;
  while (left > 0) {
    const size_t want = left > (long long)sizeof buf ? sizeof buf : (size_t)left;
    const size_t k = fread(buf, 1, want, f);
    if (!k) break;
    tf_sha256_update(c, buf, k);
    left -= (long long)k;
  }
  fclose(f);
  return left ? -1 : 0;
}

/* The validator of a partial file: the ETag of the answer that started it, kept beside it as <file>.part.etag.
 * A resume sends it as If-Range with the Range, so a server whose file is no longer that one answers 200 with
 * the whole file, which replaces the partial file, and not with bytes that do not belong to it. Only a strong
 * ETag validates a range (RFC 9110, 13.1.5); a weak one is not kept. Without a validator the resume goes with
 * the Range alone, as before 3.1.3: the URL names the build, and the SHA-256 of the whole file is checked
 * before it is moved into place, whatever was sent. That check is the last word in every case. */
static char *etag_path(const char *part) {
  char *p = (char *)malloc(strlen(part) + sizeof(".etag"));
  if (p) snprintf(p, strlen(part) + sizeof(".etag"), "%s.etag", part);
  return p;
}
/* 4.0.1 (28.4): an ETag is one store's, and each model host has its own store. The validator is kept with the host
 * that gave it (a second line) and sent to that host only; a resume on another host goes with the Range alone. A
 * validator an earlier SDK kept has no host and is sent to none. */
static void etag_write(const char *part, const char *etag, const char *host) {
  char *p = etag_path(part);
  if (!p) return;
  if (etag && etag[0] == '"' && host && *host) {
    char text[80 + TF_EP_HOST + 2];
    const int n = snprintf(text, sizeof text, "%s\n%s", etag, host);
    if (n > 0 && (size_t)n < sizeof text) tf_write_file(p, text, (size_t)n);
    else remove(p);
  } else {
    remove(p);
  }
  free(p);
}
static void etag_read(const char *part, char out[80], char host[TF_EP_HOST]) {
  char *p = etag_path(part), *text = NULL;
  size_t n = 0;
  out[0] = host[0] = 0;
  if (p && !tf_read_file(p, &text, &n) && text) {
    const char *nl = (const char *)memchr(text, '\n', n);
    size_t en = nl ? (size_t)(nl - text) : n;
    while (en && (text[en - 1] == '\r' || text[en - 1] == ' ')) en--;
    if (en >= 2 && en < 80 && text[0] == '"' && nl) {
      memcpy(out, text, en);
      out[en] = 0;
      size_t hn = n - (size_t)(nl + 1 - text);
      while (hn && (nl[hn] == '\n' || nl[hn] == '\r' || nl[hn] == ' ')) hn--;
      if (hn && hn < TF_EP_HOST) snprintf(host, TF_EP_HOST, "%.*s", (int)hn, nl + 1);
      if (!host[0]) out[0] = 0;
    }
  }
  free(text);
  free(p);
}
/* the status and the headers of a file request are in, the file is open and no byte of the body is written */
/* the status and the headers of a file request are in, the file is open and no byte of the body is written */
static void split_main_taken(Xfer *x, const TfHttpResponse *r);
static void on_head(void *user, const TfHttpResponse *r) {
  Xfer *x = (Xfer *)user;
  x->t_head = tf__dl_now(); /* 34.6: the time to the status */
  x->headed = 1;
  /* 4.0.5 (35.6): the split file's request was taken, writing from its first byte */
  if (x->sr && x->sr_ix < 0 && x->part && (r->status == 206 || (r->status == 200 && x->from == 0))) split_main_taken(x, r);
  if (!x->part || r->status != 200) return; /* a 206 continues the partial file: its validator stays */
  if (x->from > 0) {
    /* a whole file for a range request: it is written beside the partial file, which keeps its bytes and
     * its validator until all of the whole file is here (fetch_raw). The count and the hash start again for it */
    snprintf(x->etag, sizeof x->etag, "%s", r->etag);
    set_counted(x->run, 0);
    tf_sha256_init(&x->sha);
    x->hashed = 0;
    return;
  }
  /* a 200 to a request without a range starts the partial file, with this answer's validator and its host */
  etag_write(x->part, r->etag, x->host);
}
/* Is this the answer a file request asked for? Asked before a byte of it is written. A 200 whose length,
 * when the answer names one, is the file's; or a 206, to a request that named a range, whose Content-Range
 * starts at the request's first byte and names the file's size. A 200 of another length, a 206 of another
 * start or total or without a Content-Range, and a 206 nobody asked for are refused: a failed attempt, with
 * nothing written. Every other status passes here (fetch_raw says what it is). */
static int accept_file(const Xfer *x, const TfHttpResponse *r) {
  if (!x->part) return 1;
  if (r->status == 200) return r->content_length < 0 || r->content_length == x->size;
  if (r->status == 206) return x->from > 0 && r->range_start == x->from && r->range_total == x->size;
  return 1;
}
/* 4.0.5 (34.4): a model request and its second request. The first status decides: a file taken (that request writes,
 * the other is cancelled before its first byte), a refusal or a slow down (the request ends so, the other is cancelled);
 * an unreachable status leaves it to the other. A 4xx is read whole before its class is known (a refusal is a JSON
 * error): while it is, the other request's status waits for it. */
typedef struct Hedge {
  TfMutex lock;
  TfCond cv;
  TfHedgeState st;
  int status[2], ended[2], pending4xx, started2;
  volatile int *cancel[2];
  Run *run;
  const char *host1;
  double t_sent1;
  char url2[4096];
  TfHttpRequest q2;
  TfHttpResponse r2;
  int rc2, cls2, proto2;
  TfErrState err2;
  TfHttpState hs2;
  Xfer x2;
  TfThread th;
  int th_on;
} Hedge;
static void hedge_cancel_other(Hedge *h, int i) {
  if (h->cancel[1 - i]) tf__http_cancel(h->cancel[1 - i]);
}
/* a partial file cut back to n bytes (0: removed with its validator): what was past n is no file's */
static void cut_to(const char *part, long long n) {
  if (n <= 0) {
    remove(part);
    etag_write(part, NULL, NULL);
    return;
  }
  FILE *f = fopen(part, "r+b");
  if (!f) return;
#ifdef _WIN32
  _chsize_s(_fileno(f), n);
#else
  if (ftruncate(fileno(f), (off_t)n)) { /* the next request reads the size and resumes from what is there */
  }
#endif
  fclose(f);
}
static int accept_head(void *user, const TfHttpResponse *r) {
  Xfer *x = (Xfer *)user;
  const int ok = accept_file(x, r);
  if (ok && x->part && (r->status == 200 || r->status == 206) && r->content_length < 0) x->nolen = 1;
  Hedge *h = x->hedge;
  if (!h) return ok;
  const int i = x->hedge_i;
  tf_mutex_lock(&h->lock);
  while (h->pending4xx == 1 - i && h->st.decided < 0) tf_cond_wait_ms(&h->cv, &h->lock, 50);
  h->status[i] = 1;
  int mine = 1;
  if (h->st.decided >= 0) {
    mine = h->st.decided == i;
  } else if (r->status >= 200 && r->status < 300) {
    tf__hedge_status(&h->st, i, ok ? TF_HEDGE_TAKEN : TF_HEDGE_UNREACHABLE);
  } else if (r->status == 429) {
    tf__hedge_status(&h->st, i, TF_HEDGE_SLOW);
  } else if (r->status == 404 && x->run && x->run->o->public_file) {
    /* 4.1.0: a public file's 404 is "not here", whatever its body: never a refusal that ends the race */
    tf__hedge_status(&h->st, i, TF_HEDGE_UNREACHABLE);
  } else if (r->status >= 400 && r->status < 500) {
    h->pending4xx = i; /* its body says (hedge_end) */
  } else {
    tf__hedge_status(&h->st, i, TF_HEDGE_UNREACHABLE);
  }
  if (h->st.decided == i) hedge_cancel_other(h, i);
  tf_cond_signal(&h->cv);
  tf_mutex_unlock(&h->lock);
  if (!mine) {
    x->lost = 1; /* the other request's status decided: nothing of this one is written */
    return 0;
  }
  return ok;
}
/* the request `i` of the race ended: a 4xx it was reading is now a refusal or unreachable; one without a status is over */
static void hedge_end(Hedge *h, int i, int rc, const TfHttpResponse *r) {
  tf_mutex_lock(&h->lock);
  if (h->pending4xx == i) {
    h->pending4xx = -1;
    tf__hedge_status(&h->st, i, tf__ep_class(NULL, rc, r) == TF_EP_REFUSED ? TF_HEDGE_REFUSED : TF_HEDGE_UNREACHABLE);
    if (h->st.decided == i) hedge_cancel_other(h, i);
  } else if (!h->status[i]) {
    tf__hedge_status(&h->st, i, TF_HEDGE_UNREACHABLE);
  }
  h->ended[i] = 1;
  tf_cond_signal(&h->cv);
  tf_mutex_unlock(&h->lock);
}
/* the second request: sent HEDGE_S after the first when the first has no status yet, to the next host of the order */
static void hedge_main(void *arg) {
  Hedge *h = (Hedge *)arg;
  const TfDownload *o = h->run->o;
  tf_mutex_lock(&h->lock);
  for (;;) {
    const double left = h->t_sent1 + tf__hedge_ms / 1000.0 - tf__now_s(); /* the real clock (a test's tf__dl_clock never) */
    if (h->status[0] || h->ended[0] || left <= 0 || (o->cancel && *o->cancel)) break;
    tf_cond_wait_ms(&h->cv, &h->lock, left * 1000.0 > 50 ? 50 : (long)(left * 1000.0) + 1);
  }
  const int go = !h->status[0] && !h->ended[0] && !(o->cancel && *o->cancel);
  h->started2 = go;
  tf_mutex_unlock(&h->lock);
  if (!go) return;
  if (o->client) tf__client_count_split(o->client, h->host1, "hedged", 1); /* 34.6: the first had no status at 1.5 s */
  h->x2.t_sent = tf__dl_now();
  h->x2.asked = 1;
  tf__clear_error();
  h->rc2 = tf_http(&h->q2, &h->r2);
  h->cls2 = tf__http_class(h->rc2, &h->r2); /* 34.9.1, on the thread that made the request */
  h->proto2 = tf__http_proto(&h->r2);
  tf__err_save(&h->err2);
  tf__http_state_save(&h->hs2);
  hedge_end(h, 1, h->rc2, &h->r2);
}

/* 28.3: a manifest is taken on a host only when it is the signed manifest of the build asked for (the same checks as
 * below, which run again on the answer the request ends on) */
static int manifest_taken(void *user, const TfHttpResponse *r) {
  const Run *run = (const Run *)user;
  const TfDownload *o = run->o;
  if (r->status != 200 || !r->body) return 0;
  TfErrSave *keep = tf__error_save();
  TfJson *m = NULL;
  const int rc = tf__manifest_accept(r->body, r->body_n, o->check_build ? o->revision : NULL, o->want_version,
                                     o->trusted_key_hex ? o->trusted_key_hex : TF_QURANLAB_KEY_HEX, 0, &m, NULL, NULL, NULL);
  tf_json_free(m);
  tf__cause_clear();
  tf__error_restore(keep, 1);
  return rc == 0;
}
/* One model request: the manifest (host NULL: the models hosts in their order, 28.3) or a file's request to one host
 * (fetch_raw picks it, 28.4). `net` is set to 1 when it failed on the network (no answer, a connection that ended, a
 * stall): the failures a file request is resumed after. */
static int get(Run *run, const char *host, const char *rel, Xfer *x, const char *if_range, TfHttpResponse *r, int *net) {
  const TfDownload *o = run->o;
  char url[4096], key[512], path[1600], origin[320];
  *net = 0;
  if (snprintf(path, sizeof path, "%s%s", run->path, rel) >= (int)sizeof path)
    return tf__fail(TF_ERR_INVALID_ARGUMENT, "the model URL of %s is too long", rel);
  if (host) {
    origin_of(run, host, origin, sizeof origin);
    snprintf(url, sizeof url, "%s%s", origin, path);
  }
  /* SPEC 15.4: every model request (the manifest, a file, a Range request) carries the install's app token, and
   * in 3.1.0 the key too. Both headers are made here and nowhere else. 4.1.0: a public file (the
   * reference pack) carries neither. */
  snprintf(key, sizeof key, "x-qlab-key: %s", o->key ? o->key : "");
  for (int attempt = 0; attempt < 2; ++attempt) {
    char auth[1200] = "", token[1024] = "";
    if (o->client && !o->public_file) {
      /* no token, no request */
      if (tf__client_model_token(o->client, attempt > 0, token, sizeof token)) return tf__error_as(TF_ERR_DOWNLOAD_FAILED);
      snprintf(auth, sizeof auth, "authorization: Bearer %s", token);
    }
    const char *hdr[] = {o->public_file ? NULL : key, auth[0] ? auth : NULL, NULL};
    TfHttpRequest q;
    memset(&q, 0, sizeof q);
    q.method = "GET";
    q.url = host ? url : NULL;
    q.headers = hdr;
    q.download_file = x->part;
    q.download_whole = x->whole;
    q.download_size = x->part ? x->size : 0;
    q.accept = accept_head;
    q.range_from = x->from;
    q.if_range = if_range;
    /* 3.1.3: no byte for 30 s ends the request; there is no limit on the whole transfer (it was one hour) */
    q.stall_ms = tf__download_stall_ms;
    q.head_ms = TF_EP_HEAD_MS; /* 4.0.1 (28.3 item 6): the first byte within 10 s, then the next host */
    q.conn = run->conn;
    q.cancel = o->cancel;
    q.on_head = on_head;
    q.bytes_user = x;
    if (x->part) {
      q.on_bytes = net_bytes;
      q.on_data = on_data;
      q.cancel2 = &x->own_cancel; /* 4.0.5: this request alone (34.4's loser, a cut of section 35) */
      if (x->sr) q.stop_at = &x->stop;
    }
    int hrc;
    if (host) {
      /* 4.0.2 (28.11 item 2): a host whose Retry-After has not passed is not asked; its answer stands until then */
      int slow = 0;
      char err[33];
      const long long left = tf__ep_gate(run->ep, TF_EP_MODELS, path, host, &slow, err);
      /* the token request above was the api role's; 24.2 (4.0.2): a held host is not one of the hosts asked */
      tf__ep_note(TF_EP_MODELS, left > 0 ? x->fallback_held : x->fallback);
      if (left > 0) {
        tf__ep_gated(r, slow ? 429 : 503, left, err);
        hrc = 0;
      } else {
        x->t_sent = tf__dl_now(); /* after the token: the time to the status is the model host's */
        x->asked = 1;
        /* 4.0.5 (34.4): a second request to the next host of the order when this one has no status at 1.5 s (not to a
         * host a Retry-After holds for this path) */
        Hedge *h = NULL;
        int slow2 = 0;
        char err2[33];
        if (x->part && x->hedge_host && strcmp(x->hedge_host, host) && tf__hedge_ms > 0 && attempt == 0 &&
            tf__ep_gate(run->ep, TF_EP_MODELS, path, x->hedge_host, &slow2, err2) <= 0 && (h = (Hedge *)calloc(1, sizeof *h)) != NULL) {
          tf_mutex_init(&h->lock);
          tf_cond_init(&h->cv);
          tf__hedge_init(&h->st);
          h->pending4xx = -1;
          h->run = run;
          h->host1 = host;
          h->t_sent1 = tf__now_s();
          h->x2 = *x;
          h->x2.catchup = x->catchup; /* one hash of the kept bytes, whichever request writes after them */
          h->x2.host = x->hedge_host;
          h->x2.hedge_i = 1;
          h->x2.own_cancel = 0;
          h->x2.t_sent = h->x2.t_head = 0;
          h->x2.asked = h->x2.headed = 0;
          h->x2.got = 0;
          h->x2.hedge = h;
          x->hedge = h;
          x->hedge_i = 0;
          h->cancel[0] = &x->own_cancel;
          h->cancel[1] = &h->x2.own_cancel;
          char o2[320];
          origin_of(run, x->hedge_host, o2, sizeof o2);
          snprintf(h->url2, sizeof h->url2, "%s%s", o2, path);
          h->q2 = q;
          h->q2.url = h->url2;
          h->q2.if_range = NULL; /* 34.4 item 3: a second request never carries If-Range (28.4) */
          h->q2.bytes_user = &h->x2;
          h->q2.cancel2 = &h->x2.own_cancel;
          if (x->sr) h->q2.stop_at = &h->x2.stop;
          h->th_on = !tf_thread_start(&h->th, hedge_main, h);
        }
        hrc = tf_http(&q, r);
        if (!hrc) tf__ep_gate_note(run->ep, TF_EP_MODELS, path, host, r);
        if (h) {
          hedge_end(h, 0, hrc, r);
          if (h->th_on) tf_thread_join(h->th);
          if (h->started2 && !h->rc2) tf__ep_gate_note(run->ep, TF_EP_MODELS, path, x->hedge_host, &h->r2);
          const TfDownload *od = run->o;
          if (h->st.decided == 1) {
            /* the second request's status decided: its answer is this request's, on its host; the first is counted here as
             * a request of its host that was cancelled (not unreachable, 34.6) */
            if (od->client) {
              const int came = x->headed;
              tf__client_count_host(od->client, host, 0, came ? (x->t_head - x->t_sent) * 1000.0 : -1.0, x->got, 0, 0, -1, came ? tf__http_proto(r) : 0);
              tf__client_count_move(od->client, host, x->hedge_host, TF_MOVE_HEDGE); /* 34.9.7: the second decided first */
            }
            tf_http_response_free(r);
            *r = h->r2;
            memset(&h->r2, 0, sizeof h->r2);
            hrc = h->rc2;
            tf__err_restore(&h->err2);
            tf__http_state_restore(&h->hs2);
            *x = h->x2;
            x->hedged_to = 1;
            if (x->sr && x->sr_ix >= 0) { /* the split run's record of the request points at the lane's Xfer from now */
              tf_mutex_lock(&x->sr->lock);
              x->sr->q[x->sr_ix].stopp = &x->stop;
              x->sr->q[x->sr_ix].cancelp = &x->own_cancel;
              tf_mutex_unlock(&x->sr->lock);
            }
          } else if (h->started2) {
            /* the first decided, or neither did: the second is counted on its host (unreachable only when it was) */
            if (od->client) {
              const int came = h->x2.headed;
              const int unreach = h->st.decided < 0 && h->st.over[1] && !h->x2.lost;
              tf__client_count_host(od->client, x->hedge_host, unreach, came ? (h->x2.t_head - h->x2.t_sent) * 1000.0 : -1.0, h->x2.got, 0, 0,
                                    h->st.decided == 0 ? -1 : h->cls2, came ? h->proto2 : 0);
            }
            tf_http_response_free(&h->r2);
            if (h->st.decided < 0) x->hedged_both = 1; /* both unreachable: the order goes on after both */
          }
          x->hedge = NULL;
          tf_cond_destroy(&h->cv);
          tf_mutex_destroy(&h->lock);
          free(h);
        }
      }
    } else {
      TfEpReq er;
      memset(&er, 0, sizeof er);
      er.role = TF_EP_MODELS;
      er.path = path;
      er.first = run->first[0] && !run->first_origin[0] ? run->first : NULL;
      er.stage = "manifest";
      er.taken = manifest_taken;
      er.user = run;
      er.hosts_client = o->client; /* 34.6: the manifest is a model request of its host */
      hrc = tf__ep_http(run->ep, &er, &q, r, NULL);
    }
    if (hrc) {
      const char *stage = strcmp(rel, "manifest.json") ? "download" : "manifest";
      /* a failed write is the device's, not the network's; the .part stays either way */
      if (tf__error_code() == TF__ERR_IO) {
        tf__cause(stage, "storage", 0, NULL, NULL);
        return tf__error_as(TF_ERR_STORAGE_FAILED);
      }
      tf__cause_transport(stage, r->status); /* no answer, a stall, a cancel, or not the answer asked for */
      *net = !(o->cancel && *o->cancel);
      return tf__error_as(TF_ERR_DOWNLOAD_FAILED);
    }
    /* the protocol this answer came on, for the diagnosis: a record on this device, in no telemetry */
    if (o->client && r->protocol[0]) tf__client_set_download_protocol(o->client, r->protocol);
    /* 401 invalid_token without a reason: the token is renewed once and the request repeated once */
    char why[48];
    if (r->status == 401 && o->client && attempt == 0 && r->body && strstr(r->body, "invalid_token") &&
        !tf__body_stop_reason(r->body, r->body_n, why)) {
      tf_http_response_free(r);
      continue;
    }
    break;
  }
  return 0;
}

/* an error status of the CDN as a catalogue error: the key's answers by their code, anything else a stopped
 * download */
static int http_error(const Run *run, const char *rel, const TfHttpResponse *r) {
  const char *b = r->body ? r->body : "";
  /* 24.3: the answer is the cause (redirect, rate_limited, refused with its error, http) */
  const char *stage = strcmp(rel, "manifest.json") ? "download" : "manifest";
  tf__cause_answer(stage, r->status, r->body, r->body_n);
  /* SPEC 15.4: a redirect is not followed (tf_http.c). It is a failed download and never a stop: whatever its
   * body says, no refusal is remembered and nothing is removed */
  if (r->status >= 300 && r->status < 400)
    return tf__fail(TF_ERR_DOWNLOAD_FAILED, "the model host answered the request for %s with a redirect (HTTP %d), which is never followed", rel, r->status);
  /* SPEC 15.3: a reason of the list refuses the key or the app, and stops the model on this device */
  char stop[48];
  if (tf__body_stop_reason(r->body, r->body_n, stop)) {
    if (run->o->client) tf__client_refuse(run->o->client, stop);
    return tf__key_reason(stop) ? tf__fail(TF_ERR_INVALID_KEY, NULL)
                                : tf__fail_rejected(stop, run->o->client ? tf__client_app(run->o->client) : NULL);
  }
  /* else the refusal's code: the body's reason when the catalogue knows it, else its error (NAMING section 7) */
  char code[64] = "";
  TfJson *j = r->body ? tf_json_parse(r->body, r->body_n, NULL) : NULL;
  const char *why = tf_json_str(tf_json_get(j, "reason")), *err = tf_json_str(tf_json_get(j, "error"));
  if (why && strlen(why) < sizeof code && tf__reason_known(why)) snprintf(code, sizeof code, "%s", why);
  else if (err && strlen(err) < sizeof code) snprintf(code, sizeof code, "%s", err);
  tf_json_free(j);
  /* model_attestation_required and model_not_allowed are refusals of this request only (SPEC 15.4), and so is
   * any other refusal the catalogue knows that came without a reason: an error with its own words, no stop */
  if ((r->status == 401 || r->status == 403) && tf__reason_known(code))
    return tf__fail_rejected(code, run->o->client ? tf__client_app(run->o->client) : NULL);
  if (r->status == 429 && !strcmp(code, "model_limit"))
    return tf__fail(TF_ERR_DOWNLOAD_FAILED, "Quran Lab's daily limit for model downloads is reached; try again later");
  if (r->status == 503 && !strcmp(code, "network_blocked"))
    return tf__fail(TF_ERR_DOWNLOAD_FAILED, "Quran Lab does not serve this network at the moment; try again later or from another network");
  if (r->status == 401 && !strcmp(code, "invalid_token")) {
    /* the token renewed once and still not taken: a failed download, as 15.4 says; the token's own answer, never a
       refusal (ERRORS_40.md 24.3, model_gate.json: no error of its own), so the report's reason is http */
    const int rc = tf__fail(TF_ERR_DOWNLOAD_FAILED, "Quran Lab did not take this install's token for %s", rel);
    tf__cause_now(rc, stage, "http", 401, NULL, "invalid_token");
    return rc;
  }
  if (r->status == 403 && strstr(b, "sdk_too_old")) return tf__fail_sdk_too_old(NULL);
  /* a 401 or 403 without a reason: a key the CDN does not know, a refusal (the answer named nothing: http) */
  if (r->status == 401 || r->status == 403) {
    const int rc = r->status == 401 ? tf__fail(TF_ERR_INVALID_KEY, NULL) : tf__fail(TF_ERR_SERVER_REJECTED, "HTTP %d for %s", r->status, rel);
    tf__cause_now(rc, stage, code[0] ? "refused" : "http", r->status, NULL, code);
    return rc;
  }
  return tf__fail(TF_ERR_DOWNLOAD_FAILED, "HTTP %d for %s", r->status, rel);
}

/* how many bits of v are set (the hosts a file was asked of) */
static int bits_n(unsigned v) {
  int n = 0;
  for (; v; v &= v - 1) n++;
  return n;
}

/* The pause before the `nth` resume (0 for the first). 1 when the download was cancelled, at once. */
void (*tf__download_on_pause)(long long ms);
static int pause_before_resume(const TfDownload *o, int nth) {
  long long ms = (long long)tf__download_pause_ms << nth;
  if (tf__download_on_pause) {
    tf__download_on_pause(ms);
    ms = 0;
  }
  while (ms > 0 && !(o->cancel && *o->cancel)) {
    const int step = ms > 50 ? 50 : (int)ms;
    tf__sleep_ms(step);
    ms -= step;
  }
  return o->cancel && *o->cancel;
}

/* ------------------------------------------------------------------ 4.0.5, section 35: the split run's requests */
/* ------------------------------------------------------------------ 4.0.5 (CONTINUITY_40.md 38.3, 38.6): the rules */
int tf__cont_first_answer(long long size, long long from, int if_range, int single, int status, long long start, long long end, long long total,
                          long long length, const char **why) {
  *why = NULL;
  if (status == 206)
    return start == from && total == size && end == size - 1 && length == size - from ? TF_CONT_GO_ON : TF_CONT_FAILED_ATTEMPT;
  if (status == 200) {
    if (length >= 0 && length != size) return TF_CONT_FAILED_ATTEMPT;
    *why = if_range ? "validator" : "other"; /* the whole file, beside the kept bytes, takes their place once all came */
    return TF_CONT_BESIDE;
  }
  if (status == 416 && single) {
    *why = "too_long"; /* 16.1: the kept bytes run past the server's file */
    return TF_CONT_RESTART;
  }
  return TF_CONT_FAILED_ATTEMPT; /* the kept bytes stay, the next host */
}
int tf__cont_lease(int confirmed, const char *a) {
  if (!strcmp(a, "stop")) return TF_LEASE_REMOVE; /* 15.3: no model file stays */
  if (!strcmp(a, "same_folder")) return TF_LEASE_CONFIRM;
  if (!strcmp(a, "unreachable")) return TF_LEASE_KEEP; /* from 4.0.5: kept, still unconfirmed, asked again */
  if (confirmed) return TF_LEASE_KEEP;                 /* a folder an answer already named stays named */
  if (!strcmp(a, "other_folder")) return TF_LEASE_DROP | TF_LEASE_REFETCH;
  return TF_LEASE_DROP;                                 /* refused, no folder: as 18.4.1 step 4 */
}
int tf__cont_record_keep(const char *how) { return !(!strcmp(how, "ready") || !strcmp(how, "remove_models") || !strcmp(how, "stop")); }

/* the headers of a model request (SPEC 15.4: the key, and the app token); -1 when there is no token */
static int model_headers(Run *run, int renew, char key[512], char auth[1200]) {
  const TfDownload *o = run->o;
  snprintf(key, 512, "x-qlab-key: %s", o->key ? o->key : "");
  auth[0] = 0;
  if (o->client) {
    char token[1024];
    if (tf__client_model_token(o->client, renew, token, sizeof token)) return -1;
    snprintf(auth, 1200, "authorization: Bearer %s", token);
  }
  return 0;
}
/* a range's status: 35.7 item 1, its 206 names exactly its start, its end and the file's size; any other 2xx is not it
 * (ignored, nothing written); every other status is read whole and classed at its end */
static int sr_accept(void *user, const TfHttpResponse *r) {
  SrReq *q = (SrReq *)user;
  SplitRun *sr = q->sr;
  if (r->status < 200 || r->status >= 300) return 1;
  if (r->status != 206 || r->range_start != q->lo || r->range_end != q->end - 1 || r->range_total != sr->size) return 0;
  tf_mutex_lock(&sr->lock);
  q->taken = 1;
  q->t_head = tf__dl_now();
  if (!sr->quit) {
    if (q->range) {
      TfSplitEv ev = {TF_SE_STATUS, split_now(), q->id, NULL, "taken", 0, 0, 0, 0};
      sr_event(sr, &ev);
    } else {
      /* a resume the decide asked for (16.2's pause and host): reported back as req */
      TfSplitEv ev = {TF_SE_REQ, split_now(), q->id, q->host, NULL, q->lo, q->end, 0, 0};
      sr_event(sr, &ev);
    }
  }
  tf_mutex_unlock(&sr->lock);
  return 1;
}
static void sr_bytes(void *user, long long n) {
  SrReq *q = (SrReq *)user;
  SplitRun *sr = q->sr;
  tf_mutex_lock(&sr->lock);
  q->pos += n;
  q->got += n;
  sr->range_bytes += n;
  if (!sr->quit) {
    TfSplitEv ev = {TF_SE_BYTES, split_now(), q->id, NULL, NULL, 0, 0, n, 0};
    sr_event(sr, &ev);
  }
  tf_mutex_unlock(&sr->lock);
  /* the progress: bytes of the files asked for that are here (never under the run's lock) */
  Shared *sh = sr->run->sh;
  tf_mutex_lock(&sh->lock);
  if (sh->o->fetched) *sh->o->fetched += n;
  sh->done += n;
  tf_cond_signal(&sh->cv);
  tf_mutex_unlock(&sh->lock);
}
/* One range of the split file on its host (a range of the decide on its own thread, or a resume on the lane): written in
 * place in the partial file, nothing at or past its cut. How it ended goes to the decide: a range taken ends done (it
 * reached its end or its cut), broken or cancelled; one that never got its range is ignored, a slow down, a refusal or
 * unreachable (a resume that was not taken is the lane's to ask again). */
static void sr_range_request(SplitRun *sr, SrReq *q) {
  Run *run = sr->run;
  const TfDownload *o = run->o;
  char path[1600], url[4096], origin[320], key[512], auth[1200], why[48];
  snprintf(path, sizeof path, "%s%s", run->path, sr->rel);
  int slow = 0, rc = -1, sent = 0;
  char err[33];
  TfHttpResponse r;
  memset(&r, 0, sizeof r);
  /* 28.11 item 2: a host whose Retry-After for this path has not passed is not asked */
  const long long held = tf__ep_gate(run->ep, TF_EP_MODELS, path, q->host, &slow, err);
  for (int attempt = 0; held <= 0 && attempt < 2; ++attempt) {
    if (model_headers(run, attempt > 0, key, auth)) break;
    const char *hdr[] = {key, auth[0] ? auth : NULL, NULL};
    origin_of(run, q->host, origin, sizeof origin);
    snprintf(url, sizeof url, "%s%s", origin, path);
    TfHttpRequest rq;
    memset(&rq, 0, sizeof rq);
    rq.method = "GET";
    rq.url = url;
    rq.headers = hdr;
    rq.download_file = sr->part;
    rq.download_size = sr->size;
    rq.range_from = q->lo;
    rq.range_to = q->end; /* never If-Range (28.4) */
    rq.stop_at = &q->stop;
    rq.accept = sr_accept;
    rq.on_bytes = sr_bytes;
    rq.bytes_user = q;
    rq.stall_ms = tf__download_stall_ms;
    rq.head_ms = TF_EP_HEAD_MS;
    rq.cancel = o->cancel;
    rq.cancel2 = &q->cancel;
    q->t_sent = tf__dl_now();
    sent = 1;
    tf_http_response_free(&r);
    rc = tf_http(&rq, &r);
    if (!rc) tf__ep_gate_note(run->ep, TF_EP_MODELS, path, q->host, &r);
    if (!rc && r.status == 401 && o->client && attempt == 0 && r.body && strstr(r.body, "invalid_token") && !tf__body_stop_reason(r.body, r.body_n, why))
      continue;
    break;
  }
  const int fkind = rc ? tf__http_failure(NULL, NULL) : -1;
  const int call_stopped = o->cancel && *o->cancel;
  const int rcls = sent ? tf__http_class(rc, &r) : -1, rproto = sent ? tf__http_proto(&r) : 0; /* 34.9.1 */
  int unreachable = 0;
  tf_mutex_lock(&sr->lock);
  if (q->taken) {
    const char *how = q->pos >= q->stop || r.cut || (!rc && q->pos >= q->end) ? "done" : call_stopped || sr->quit ? "cancelled" : "broken";
    unreachable = !strcmp(how, "broken");
    sr->wasted += r.wasted;
    if (r.wasted > 0) sr_count(sr, q->host, "wasted", r.wasted); /* 35.9: discarded after a cut, on the host that sent them */
    q->ended = 1;
    if (!sr->quit) {
      TfSplitEv ev = {TF_SE_END, split_now(), q->id, NULL, how, 0, 0, 0, 0};
      sr_event(sr, &ev);
    }
  } else {
    const char *kind;
    if (held > 0) {
      kind = slow ? "slow_down" : "unreachable";
    } else if (!sent || (rc && fkind == TF__FAIL_CANCELLED)) {
      kind = q->pos >= q->stop ? "done" : "cancelled";
    } else if (r.status >= 200 && r.status < 300) {
      kind = "ignored";
    } else if (r.status == 429 || (r.status == 503 && r.retry_after > 0)) {
      kind = "slow_down";
    } else if (!rc && tf__ep_class(NULL, 0, &r) == TF_EP_REFUSED) {
      kind = "refusal";
      if (!sr->refused) {
        sr->refusal = r; /* the call's answer (28.3, 35.3 item 3) */
        memset(&r, 0, sizeof r);
      }
    } else {
      kind = "unreachable";
      unreachable = 1;
    }
    q->ended = 1;
    if (!sr->quit && q->range) {
      if (!strcmp(kind, "done") || !strcmp(kind, "cancelled")) {
        TfSplitEv ev = {TF_SE_END, split_now(), q->id, NULL, kind, 0, 0, 0, 0};
        sr_event(sr, &ev);
      } else {
        TfSplitEv ev = {TF_SE_STATUS, split_now(), q->id, NULL, kind, 0, 0, 0, 0};
        sr_event(sr, &ev);
      }
    }
    q->failed = 1;
  }
  tf_cond_signal(&sr->cv);
  tf_mutex_unlock(&sr->lock);
  /* 34.6: this range is a model request of its host */
  if (sent && o->client) {
    const double end = tf__dl_now();
    tf__client_count_host(o->client, q->host, unreachable, q->t_head > 0 ? (q->t_head - q->t_sent) * 1000.0 : -1.0, q->got,
                          q->t_head > 0 ? end - q->t_head : 0, 0, rcls, rproto);
  }
  tf_http_response_free(&r);
}
static void sr_range_main(void *arg) {
  SrReq *q = (SrReq *)arg;
  sr_range_request(q->sr, q);
}
/* the decide's tick, at least every TICK_MS while the split file downloads; the written ranges are kept with it */
static void sr_tick_main(void *arg) {
  SplitRun *sr = (SplitRun *)arg;
  const TfDownload *o = sr->run->o;
  long long next = split_now() + tf__split_c.tick_ms;
  tf_mutex_lock(&sr->lock);
  while (!sr->quit) {
    const long long now = split_now();
    if (now < next) {
      tf_cond_wait_ms(&sr->cv, &sr->lock, (long)(next - now > 50 ? 50 : next - now));
      continue;
    }
    next = now + tf__split_c.tick_ms;
    if (o->cancel && *o->cancel) /* the call ends: so do its ranges */
      for (int i = 0; i < sr->nq; ++i)
        if (!sr->q[i].ended && sr->q[i].cancelp) tf__http_cancel(sr->q[i].cancelp);
    TfSplitEv ev = {TF_SE_TICK, now, NULL, NULL, NULL, 0, 0, 0, 0};
    sr_event(sr, &ev);
    if (sr->ranged) sr_map_write(sr);
  }
  tf_mutex_unlock(&sr->lock);
}
/* what the decide asked for (the run's lock held) */
static void sr_do(SplitRun *sr, const TfSplitAct *a, int n) {
  for (int i = 0; i < n; ++i) {
    switch (a[i].type) {
    case TF_SA_START: {
      if (sr->nq >= SR_REQS) {
        TfSplitEv ev = {TF_SE_STATUS, split_now(), a[i].id, NULL, "unreachable", 0, 0, 0, 0};
        sr_event(sr, &ev);
        break;
      }
      SrReq *q = &sr->q[sr->nq++];
      memset(q, 0, sizeof *q);
      snprintf(q->id, sizeof q->id, "%s", a[i].id);
      snprintf(q->host, sizeof q->host, "%s", a[i].host);
      q->lo = q->pos = a[i].lo;
      q->end = q->stop = a[i].end;
      q->stopp = &q->stop;
      q->cancelp = &q->cancel;
      q->range = 1;
      q->sr = sr;
      sr->ranged = 1;
      if (i > 0 && a[i - 1].type == TF_SA_COUNT && a[i - 1].what && !strcmp(a[i - 1].what, "slow_switches") && strcmp(a[i - 1].host, q->host) &&
          sr->run->o->client)
        tf__client_count_move(sr->run->o->client, a[i - 1].host, q->host, TF_MOVE_SLOW); /* 34.9.7: 34.5's cut */
      if (tf_thread_start(&q->th, sr_range_main, q)) {
        q->ended = 1;
        TfSplitEv ev = {TF_SE_STATUS, split_now(), q->id, NULL, "unreachable", 0, 0, 0, 0};
        sr_event(sr, &ev);
      } else {
        q->th_on = 1;
      }
      break;
    }
    case TF_SA_CUT: {
      SrReq *q = sr_find(sr, a[i].id);
      if (!q) break;
      *q->stopp = a[i].at;
      /* when its write position is at the cut already, it ends now; else when it reaches it (the transport's stop) */
      if (q->pos >= a[i].at && !q->ended && q->cancelp) tf__http_cancel(q->cancelp);
      break;
    }
    case TF_SA_RESUME:
      if (sr->ntodo < 8) {
        sr->todo[sr->ntodo][0] = a[i].lo;
        sr->todo[sr->ntodo][1] = a[i].end;
        sr->ntodo++;
      }
      break;
    case TF_SA_P:
      /* 35.8: P for the connection type (one here: a desktop SDK cannot tell the types apart) */
      tf__ep_settle(sr->run->ep, TF_EP_MODELS, a[i].host, 0);
      sr->p_set = 1;
      break;
    case TF_SA_COUNT:
      sr_count(sr, a[i].host, a[i].what, a[i].n);
      break;
    case TF_SA_REFUSED:
      sr->refused = 1;
      break;
    case TF_SA_RESTART:
      sr->restart = 1;
      break;
    default: /* the verdict: counted by the decide already */
      break;
    }
  }
}
static void split_main_taken(Xfer *x, const TfHttpResponse *r) {
  SplitRun *sr = x->sr;
  tf_mutex_lock(&sr->lock);
  if (sr->nq >= SR_REQS || sr->quit) {
    tf_mutex_unlock(&sr->lock);
    return;
  }
  SrReq *q = &sr->q[sr->nq];
  memset(q, 0, sizeof *q);
  snprintf(q->id, sizeof q->id, "r%d", ++sr->nmain);
  snprintf(q->host, sizeof q->host, "%s", x->host ? x->host : "");
  q->lo = q->pos = r->status == 206 ? x->from : 0;
  q->end = sr->size;
  q->stop = -1;
  q->stopp = &x->stop;
  q->cancelp = &x->own_cancel;
  q->taken = 1;
  q->sr = sr;
  q->t_sent = x->t_sent;
  q->t_head = x->t_head;
  x->sr_ix = sr->nq++;
  sr->from0 = q->lo;
  sr->main_ix = x->sr_ix;
  /* 35.6 host_out: the hosts a Retry-After holds for this path are never B */
  char path[1600];
  snprintf(path, sizeof path, "%s%s", sr->run->path, sr->rel);
  for (int i = 0; i < sr->n_order; ++i) {
    int slow = 0;
    char err[33];
    if (tf__ep_gate(sr->run->ep, TF_EP_MODELS, path, sr->order[i], &slow, err) > 0) {
      TfSplitEv ev = {TF_SE_HOST_OUT, split_now(), NULL, sr->order[i], "held", 0, 0, 0, 0};
      sr_event(sr, &ev);
    }
  }
  TfSplitEv ev = {TF_SE_MAIN, split_now(), q->id, q->host, NULL, q->lo, 0, 0, 0};
  sr_event(sr, &ev);
  if (!sr->tick_on) sr->tick_on = !tf_thread_start(&sr->tick, sr_tick_main, sr);
  tf_mutex_unlock(&sr->lock);
}
static SplitRun *sr_new(Run *run, const char *rel, const char *part, long long size, const TfEpOrder *ord) {
  SplitRun *sr = (SplitRun *)calloc(1, sizeof *sr);
  if (!sr) return NULL;
  const Shared *sh = run->sh;
  const TfSplitSwitch *sw = &sh->sw;
  for (int i = 0; i < ord->n && i < TF_EP_MAX; ++i) snprintf(sr->order[sr->n_order++], TF_EP_HOST, "%s", ord->host[i]);
  char nh[TF_EP_MAX][TF_EP_HOST];
  for (int i = 0; i < sw->n_no_helper; ++i) snprintf(nh[i], TF_EP_HOST, "%s", sw->no_helper[i]);
  mem_ready();
  sr->d = tf__split_new(size, sr->order, sr->n_order, nh, sw->n_no_helper, sh->in_share, &g_mem, tf__split_conn);
  if (!sr->d) {
    free(sr);
    return NULL;
  }
  tf_mutex_init(&sr->lock);
  tf_cond_init(&sr->cv);
  sr->run = run;
  snprintf(sr->rel, sizeof sr->rel, "%s", rel);
  snprintf(sr->part, sizeof sr->part, "%s", part);
  snprintf(sr->ranges, sizeof sr->ranges, "%s.ranges", part);
  sr->size = size;
  sr->main_ix = -1;
  Shared *shw = run->sh;
  tf_mutex_lock(&shw->lock);
  if (!shw->split) shw->split = sr;
  tf_mutex_unlock(&shw->lock);
  return sr;
}
/* the run ends: its tick and every range it started end (cancelled when still going), and it is freed */
static void sr_end(SplitRun *sr) {
  if (!sr) return;
  Shared *sh = sr->run->sh;
  tf_mutex_lock(&sh->lock);
  if (sh->split == sr) sh->split = NULL;
  tf_mutex_unlock(&sh->lock);
  tf_mutex_lock(&sr->lock);
  sr->quit = 1;
  for (int i = 0; i < sr->nq; ++i)
    if (sr->q[i].range && !sr->q[i].ended) tf__http_cancel(&sr->q[i].cancel);
  tf_cond_signal(&sr->cv);
  tf_mutex_unlock(&sr->lock);
  if (sr->tick_on) tf_thread_join(sr->tick);
  for (int i = 0; i < sr->nq; ++i)
    if (sr->q[i].th_on) tf_thread_join(sr->q[i].th);
  tf_http_response_free(&sr->refusal);
  tf__split_free(sr->d);
  tf_cond_destroy(&sr->cv);
  tf_mutex_destroy(&sr->lock);
  free(sr);
}
/* the bytes [from, size) of a file into the hash (35.7 item 2: the rest, read back once); -1 when they cannot be read */
static int hash_range(const char *path, long long from, long long size, TfSha256 *c) {
  FILE *f = fopen(path, "rb");
  if (!f) return -1;
#ifdef _WIN32
  if (_fseeki64(f, from, SEEK_SET)) {
#else
  if (fseeko(f, (off_t)from, SEEK_SET)) {
#endif
    fclose(f);
    return -1;
  }
  unsigned char buf[1 << 16];
  long long left = size - from;
  while (left > 0) {
    const size_t want = left > (long long)sizeof buf ? sizeof buf : (size_t)left;
    const size_t k = fread(buf, 1, want, f);
    if (!k) break;
    tf_sha256_update(c, buf, k);
    left -= (long long)k;
  }
  fclose(f);
  return left ? -1 : 0;
}
#define FILL_NONE (-1)
static int map_read(const char *path, long long size, long long have[][2], int max);
static void map_save(const char *path, long long size, long long have[][2], int n);
static int hole_accept(void *user, const TfHttpResponse *r);
/* 35.8: the missing ranges of a partial file whose written ranges were kept (a process that ended with ranges of section
 * 35 under way), each asked for P first, as 16.2's resumes (their pause, the next host, at most five a file and call).
 * FILL_NONE: there is no such partial file (or it was not whole and good: it is gone and the file starts from byte 0);
 * 0: the file is in place; else the call's error (the partial file and its ranges stay for the next call). */
static int fill_holes(Run *run, const char *rel, long long size, const char *sha, const char *part, const char *to, const TfEpOrder *ord,
                      int *k, int *resumes, const char **host_out) {
  const TfDownload *o = run->o;
  char mp[1200];
  snprintf(mp, sizeof mp, "%s.ranges", part);
  if (!tf_file_exists(mp)) return FILL_NONE;
  long long have[64][2];
  int nh = file_size(part) >= 0 ? map_read(mp, size, have, 62) : 0;
  if (nh <= 0) { /* ranges that say nothing of this file: neither is trusted */
    remove(mp);
    remove(part);
    return FILL_NONE;
  }
  long long total = 0;
  for (int i = 0; i < nh; ++i) total += have[i][1] - have[i][0];
  set_counted(run, total);
  if (run->sh->o->resumed) {
    tf_mutex_lock(&run->sh->lock);
    *run->sh->o->resumed = 1;
    tf_mutex_unlock(&run->sh->lock);
  }
  char path[1600];
  snprintf(path, sizeof path, "%s%s", run->path, rel);
  for (;;) {
    /* the first missing range [a, b) */
    long long a = 0;
    int i = 0;
    while (i < nh && have[i][0] <= a) {
      if (have[i][1] > a) a = have[i][1];
      ++i;
    }
    if (a >= size) break;
    const long long b = i < nh ? have[i][0] : size;
    const char *host = ord->host[*k % ord->n];
    *host_out = host;
    Xfer x;
    memset(&x, 0, sizeof x);
    x.run = run;
    x.host = host;
    x.part = part;
    x.from = a;
    x.size = size;
    x.hole_end = b;
    x.stop = -1;
    int slow = 0, rc = -1, net = 1;
    char err[33], key[512], auth[1200], why[48], url[4096], origin[320];
    TfHttpResponse r;
    memset(&r, 0, sizeof r);
    if (tf__ep_gate(run->ep, TF_EP_MODELS, path, host, &slow, err) <= 0) {
      for (int attempt = 0; attempt < 2; ++attempt) {
        if (model_headers(run, attempt > 0, key, auth)) return tf__error_as(TF_ERR_DOWNLOAD_FAILED);
        const char *hdr[] = {key, auth[0] ? auth : NULL, NULL};
        origin_of(run, host, origin, sizeof origin);
        snprintf(url, sizeof url, "%s%s", origin, path);
        TfHttpRequest q;
        memset(&q, 0, sizeof q);
        q.method = "GET";
        q.url = url;
        q.headers = hdr;
        q.download_file = part;
        q.download_size = size;
        q.range_from = a;
        q.range_to = b;
        q.accept = hole_accept;
        q.on_bytes = net_bytes;
        q.bytes_user = &x;
        q.stall_ms = tf__download_stall_ms;
        q.head_ms = TF_EP_HEAD_MS;
        q.cancel = o->cancel;
        x.t_sent = tf__dl_now();
        x.asked = 1;
        tf_http_response_free(&r);
        rc = tf_http(&q, &r);
        if (!rc) tf__ep_gate_note(run->ep, TF_EP_MODELS, path, host, &r);
        if (!rc && r.status == 401 && o->client && attempt == 0 && r.body && strstr(r.body, "invalid_token") && !tf__body_stop_reason(r.body, r.body_n, why))
          continue;
        break;
      }
    } else {
      tf__ep_gated(&r, slow ? 429 : 503, 1, err);
      rc = 0;
    }
    if (x.got > 0 && nh < 62) { /* what came is kept, whatever followed */
      have[nh][0] = a;
      have[nh++][1] = a + x.got;
      map_save(mp, size, have, nh);
      nh = map_read(mp, size, have, 62);
    }
    const int cls = tf__ep_class(NULL, rc, &r);
    int hcls = x.asked ? tf__http_class(rc, &r) : -1;
    if (!rc && r.status == 206 && x.got < b - a) hcls = TF_CLS_CUT;
    if (o->client && x.asked)
      tf__client_count_host(o->client, host, cls == TF_EP_UNREACHABLE && x.got < b - a, -1.0, x.got, 0, 0, hcls, tf__http_proto(&r));
    if (!rc && r.status == 206 && x.got == b - a) {
      tf_http_response_free(&r);
      continue;
    }
    net = cls == TF_EP_UNREACHABLE || (!rc && r.status == 206);
    if (!net) {
      rc = rc ? tf__error_as(TF_ERR_DOWNLOAD_FAILED) : http_error(run, rel, &r);
      tf_http_response_free(&r);
      return rc;
    }
    tf_http_response_free(&r);
    if (o->cancel && *o->cancel) return tf__fail(TF_ERR_DOWNLOAD_FAILED, "the download was cancelled");
    if (*resumes >= TF_DOWNLOAD_RESUMES || pause_before_resume(o, *resumes)) {
      tf__cause("download", "network", 0, NULL, NULL);
      return tf__fail(TF_ERR_DOWNLOAD_FAILED, "the download of %s failed", rel);
    }
    (*resumes)++;
    (*k)++;
  }
  /* every byte is here: the whole file is checked, read back once */
  remove(mp);
  if (!file_ok(part, size, sha)) {
    remove(part);
    return FILL_NONE; /* not the file: it starts again from byte 0 (16.1) */
  }
  remove(to);
  if (rename(part, to)) return on_storage(tf__fail(TF_ERR_STORAGE_FAILED, "cannot move %s into place", rel));
  etag_write(part, NULL, NULL);
  set_counted(run, size);
  return 0;
}
#define SPLIT_RESTART (-77)
/* After the split file's request ended with ranges of section 35 under way: their ends, the resumes the decide asks for
 * (16.2's pause, the next host, at most five a file and call), then the file's hash and, on a mismatch with two hosts, the
 * verify of 35.7 item 3. 0: the partial file is the whole file, its SHA-256 the manifest's; SPLIT_RESTART: it starts again
 * from byte 0; else the call's error. */
static int split_rest(SplitRun *sr, Xfer *x, const uint8_t want[32], int *resumes, const TfEpOrder *ord, int *k) {
  Run *run = sr->run;
  const TfDownload *o = run->o;
  int verify = 0;
  for (;;) {
    tf_mutex_lock(&sr->lock);
    while (!sr->refused && !sr->restart && !sr->ntodo && sr_running(sr) && !(o->cancel && *o->cancel)) tf_cond_wait_ms(&sr->cv, &sr->lock, 100);
    if (o->cancel && *o->cancel) {
      tf_mutex_unlock(&sr->lock);
      return tf__fail(TF_ERR_DOWNLOAD_FAILED, "the download was cancelled");
    }
    if (sr->refused) {
      tf_mutex_unlock(&sr->lock);
      return http_error(run, sr->rel, &sr->refusal); /* 35.3 item 3: a refusal is the call's answer */
    }
    if (sr->restart) {
      tf_mutex_unlock(&sr->lock);
      return SPLIT_RESTART;
    }
    if (sr->ntodo) {
      const long long lo = sr->todo[0][0], end = sr->todo[0][1];
      memmove(sr->todo, sr->todo + 1, sizeof sr->todo[0] * (size_t)--sr->ntodo);
      tf_mutex_unlock(&sr->lock);
      /* 35.6 resume: 16.2's pause, the next host of the order (not one that served bad bytes), Range lo-(end-1) */
      for (;;) {
        if (*resumes >= TF_DOWNLOAD_RESUMES) {
          tf__cause("download", "network", 0, NULL, NULL);
          return tf__fail(TF_ERR_DOWNLOAD_FAILED, "the download of %s failed after %d resumes", sr->rel, *resumes);
        }
        if (pause_before_resume(o, *resumes)) return tf__fail(TF_ERR_DOWNLOAD_FAILED, "the download was cancelled");
        (*resumes)++;
        const char *host = NULL;
        for (int t = 0; t < ord->n && !host; ++t) {
          ++*k;
          if (!mem_bad_host(ord->host[*k % ord->n])) host = ord->host[*k % ord->n];
        }
        if (!host) host = ord->host[*k % ord->n];
        tf_mutex_lock(&sr->lock);
        if (sr->nq >= SR_REQS) {
          tf_mutex_unlock(&sr->lock);
          return tf__fail(TF_ERR_DOWNLOAD_FAILED, "the download of %s failed", sr->rel);
        }
        SrReq *q = &sr->q[sr->nq++];
        memset(q, 0, sizeof *q);
        snprintf(q->id, sizeof q->id, "r%d", ++sr->nmain);
        snprintf(q->host, sizeof q->host, "%s", host);
        q->lo = q->pos = lo;
        q->end = q->stop = end;
        q->stopp = &q->stop;
        q->cancelp = &q->cancel;
        q->sr = sr;
        tf_mutex_unlock(&sr->lock);
        sr_range_request(sr, q);
        if (q->taken) break; /* it went, and told the decide how it ended */
      }
      continue;
    }
    const int running = sr_running(sr), covered = sr_covered(sr);
    tf_mutex_unlock(&sr->lock);
    if (running) continue;
    if (!covered) {
      tf__cause("download", "network", 0, NULL, NULL);
      return tf__fail(TF_ERR_DOWNLOAD_FAILED, "the download of %s stopped before its end", sr->rel);
    }
    /* 35.7 item 2: the hash over the bytes the file's request wrote in order, then the rest read back once (after a verify
     * the whole file, read back) */
    TfSha256 c = x->sha;
    long long from = x->hashed;
    if (verify || from < 0 || from > sr->size) {
      tf_sha256_init(&c);
      from = 0;
    }
    if (hash_range(sr->part, from, sr->size, &c)) return on_storage(tf__fail(TF_ERR_STORAGE_FAILED, "cannot read %s back", sr->rel));
    uint8_t got[32];
    tf_sha256_final(&c, got);
    const int ok = !memcmp(got, want, 32);
    tf_mutex_lock(&sr->lock);
    TfSplitEv ev = {TF_SE_HASH, split_now(), NULL, NULL, NULL, 0, 0, 0, ok};
    sr_event(sr, &ev);
    const int again = sr_running(sr) && !sr->restart;
    tf_mutex_unlock(&sr->lock);
    if (ok) return 0;
    if (!again) return SPLIT_RESTART;
    verify = 1; /* 35.7 item 3: the host that brought the most bytes is asked for the others' ranges */
  }
}
/* the host whose request wrote the file's last byte */
static const char *sr_last_host(const SplitRun *sr) {
  for (int i = 0; i < sr->nq; ++i)
    if (sr->q[i].lo < sr->size && sr->q[i].pos >= sr->size) return sr->q[i].host;
  return NULL;
}

/* 35.8: a partial file with its written ranges kept beside it (a process ended while ranges of section 35 were under
 * way). The ranges are read, merged and held to the file's size; the count of them, 0 for none or a file that is not one */
static int map_read(const char *path, long long size, long long have[][2], int max) {
  char *text = NULL;
  size_t n = 0;
  TfJson *j = !tf_read_file(path, &text, &n) ? tf_json_parse(text, n, NULL) : NULL;
  free(text);
  const TfJson *h = tf_json_get(j, "have"), *sz = tf_json_get(j, "size");
  int k = 0;
  if (sz && sz->type == TJ_NUM && (long long)sz->num == size)
    for (int i = 0; h && h->type == TJ_ARR && i < h->n && k < max; ++i) {
      const TfJson *e = &h->kids[i];
      if (e->type != TJ_ARR || e->n != 2 || !tf_json_is_int(&e->kids[0]) || !tf_json_is_int(&e->kids[1])) continue;
      const long long lo = (long long)e->kids[0].num, hi = (long long)e->kids[1].num;
      if (lo < 0 || hi > size || hi <= lo) continue;
      have[k][0] = lo;
      have[k++][1] = hi;
    }
  tf_json_free(j);
  /* sorted and merged */
  for (int a = 1; a < k; ++a)
    for (int b = a; b > 0 && have[b][0] < have[b - 1][0]; --b) {
      const long long t0 = have[b][0], t1 = have[b][1];
      have[b][0] = have[b - 1][0];
      have[b][1] = have[b - 1][1];
      have[b - 1][0] = t0;
      have[b - 1][1] = t1;
    }
  int m = 0;
  for (int a = 0; a < k; ++a) {
    if (m && have[a][0] <= have[m - 1][1]) {
      if (have[a][1] > have[m - 1][1]) have[m - 1][1] = have[a][1];
    } else {
      have[m][0] = have[a][0];
      have[m++][1] = have[a][1];
    }
  }
  return m;
}
static void map_save(const char *path, long long size, long long have[][2], int n) {
  TfBuf b;
  tf_buf_init(&b);
  tf_buf_printf(&b, "{\"v\":1,\"size\":%lld,\"have\":[", size);
  for (int i = 0; i < n; ++i) tf_buf_printf(&b, "%s[%lld,%lld]", i ? "," : "", have[i][0], have[i][1]);
  tf_buf_puts(&b, "]}\n");
  if (b.p) tf_write_file(path, b.p, b.n);
  tf_buf_free(&b);
}
static int hole_accept(void *user, const TfHttpResponse *r) {
  const Xfer *x = (const Xfer *)user;
  if (r->status < 200 || r->status >= 300) return 1;
  return r->status == 206 && r->range_start == x->from && r->range_end == x->hole_end - 1 && r->range_total == x->size;
}

/* download `rel` (stored bytes: size, sha) to `to` through `to`.part, resuming; 0 when `to` is verified.
 *
 * 3.1.3: a failure of the network does not end the call. Resumed, up to TF_DOWNLOAD_RESUMES times with a pause
 * that grows: no answer, a connection that ended, a stall, an answer that ended before its last byte, and a 5xx.
 * Never asked again in this call: an answer with a stop reason (SPEC 15.3), any 401, 403 or 429 (beyond the one
 * token renewal in get), a 503 network_blocked (the server names an hour), a redirect (never followed: SPEC
 * 15.4), any other status, a failed write.
 *
 * Only the answer that was asked for is taken: a 200 of the file's length, or a 206 whose Content-Range starts
 * at the request's first byte and names the file's size (accept_head, before a byte is written). Any other 2xx
 * (a 204, a 200 of another length, a 206 of another start or total, an answer that brings no byte) is a failed
 * attempt: it counts against the resumes and the pause applies, so nothing is asked for ever. A failed attempt
 * never takes a byte from the partial file: a whole file sent for a range is written beside it (.part.new) and
 * takes its place only when all of it has come. The partial file is removed in two cases only: a 416 (the
 * server has no such range: the bytes here are past its file), and a file of the full size whose SHA-256 is not
 * the manifest's (every byte of it came in an answer that was the one asked for, and it is still not the
 * file: no part of it can be told from another, and kept it would fail every later call the same way). */
static int fetch_raw(Run *run, const char *rel, long long size, const char *sha, const char *to) {
  run->counted = 0;
  run->touched = 0;
  if (file_ok(to, size, sha)) {
    set_counted(run, size);
    return 0;
  }
  uint8_t want[32];
  const int have_want = !tf_hex_decode(sha, want, 32);
  const size_t tn = strlen(to);
  char *part = (char *)malloc(tn + sizeof(".part")), *whole = (char *)malloc(tn + sizeof(".part.new"));
  if (!part || !whole) {
    free(part);
    free(whole);
    return tf__fail(TF_ERR_ENGINE_FAILED, "out of memory");
  }
  snprintf(part, tn + sizeof(".part"), "%s.part", to);
  snprintf(whole, tn + sizeof(".part.new"), "%s.part.new", to);
  int rc = 0, resumes = 0, mismatches = 0;
  /* 4.0.1 (28.4): the hosts this file asks, P first; each failure a resume is for moves to the next, cycling; the
   * first host's failure is what a failover reports */
  TfEpOrder ord;
  tf__ep_order(run->ep, TF_EP_MODELS, run->first[0] ? run->first : NULL, &ord);
  int k = 0, answered = 0, first_status = 0, installed = 0, first_asked = 0, last_asked = 0;
  unsigned asked_hosts = 0; /* 4.0.2 (24.2): bit i, this call asked ord.host[i] for the file (a held host it did not) */
  char first_reason[20] = "";
  const char *host = ord.host[0];
  int split_done = 0; /* 4.0.5: the file was finished by ranges of section 35 (P is the decide's) */
  int moved_file = 0, last_cls = -1; /* 34.9.7: the file left a host; the class of its last request */
  /* 4.0.5 (35.8): a partial file with holes an earlier process left: its missing ranges first */
  int tainted = 0; /* bytes of an answer that declared no length are in the partial file */
  const int holes = fill_holes(run, rel, size, sha, part, to, &ord, &k, &resumes, &host);
  if (holes != FILL_NONE) {
    rc = holes;
    installed = !rc;
    if (installed && run->o->client) tf__client_count_host(run->o->client, host, 0, -1.0, 0, 0, 2, -1, 0);
  } else
  for (;;) {
    /* a whole file beside the partial file, left by a call that ended between its two steps: it is the
     * partial file when it has the size and nothing else is there; else it goes */
    if (file_size(whole) == size && file_size(part) < 0) rename(whole, part);
    else remove(whole);
    long long from = file_size(part);
    if (from < 0 || from > size) {
      remove(part);
      from = 0;
    }
    if (from == 0) etag_write(part, NULL, NULL); /* no bytes, so nothing to validate */
    set_counted(run, from); /* what an earlier request already fetched */
    /* resumed, as the telemetry counts it: this call went on from a partial file an earlier call left. A resume
     * inside the call is not counted (it would make every download that rode out one break a resumed one) */
    if (from > 0 && from < size && resumes == 0 && run->sh->o->resumed) {
      tf_mutex_lock(&run->sh->lock);
      *run->sh->o->resumed = 1;
      tf_mutex_unlock(&run->sh->lock);
    }
    Xfer x;
    memset(&x, 0, sizeof x);
    x.run = run;
    host = ord.host[k % ord.n];
    x.host = host;
    /* 24.2: this file's requests are of the models role; fallback when more than one host was asked for it (4.0.2: hosts
     * really asked, the hosts cycle and a held one is not asked) */
    const unsigned bit = 1u << (k % ord.n);
    x.fallback = bits_n(asked_hosts | bit) > 1;
    x.fallback_held = bits_n(asked_hosts) > 1;
    x.part = part;
    x.whole = whole;
    x.from = from;
    x.size = size;
    /* 4.0.1: the hash of the partial file's bytes, read once; the rest goes into it as it is written. 4.0.5 (38.5): read
     * beside the request, not before it */
    tf_sha256_init(&x.sha);
    if (from > 0 && from < size) catch_start(&x, part, from);
    else if (from > 0) x.hashed = hash_prefix(part, from, &x.sha) ? -1 : from;
    if (from > 0 && resumes == 0 && mismatches == 0) {
      tf_mutex_lock(&run->sh->lock);
      run->sh->kept += from; /* 38.8 resumed_kb: kept bytes this download did not fetch again */
      tf_mutex_unlock(&run->sh->lock);
    }
    /* 4.0.5: 34.4's second request goes to the next host of the order; the download's split file gets a decide (35.6) */
    x.hedge_host = ord.n > 1 ? ord.host[(k + 1) % ord.n] : NULL;
    x.stop = -1;
    x.sr_ix = -1;
    SplitRun *sr = NULL;
    if (from < size && size - from >= tf__split_c.left_min && run->sh->split_f && run->cur_f == run->sh->split_f && have_want)
      sr = sr_new(run, rel, part, size, &ord);
    x.sr = sr;
    if (from >= size) catch_finish(&x);
    if (from < size) {
      char tag[80] = "", tag_host[TF_EP_HOST] = "";
      if (from > 0) etag_read(part, tag, tag_host);
      if (strcmp(tag_host, host)) tag[0] = 0; /* the validator goes only to the host that gave it */
      TfHttpResponse r;
      int again = 0; /* 1: a failed attempt of the kind a resume is for */
      int st = 0;
      run->touched = 1; /* this call asked for bytes of the file: what comes of it is this call's */
      x.t_sent = x.t_head = 0;
      x.asked = x.headed = 0;
      x.got = 0;
      rc = get(run, host, rel, &x, tag[0] ? tag : NULL, &r, &again);
      const double t_end = tf__dl_now();
      catch_finish(&x); /* 38.5: the kept bytes' hash, done beside the request */
      if (x.hedged_to || x.hedged_both) {
        /* 34.4: the second request went to the next host; its answer is this request's, or both were unreachable and
         * the order goes on after both */
        asked_hosts |= bit;
        k++;
        if (x.hedged_to) host = ord.host[k % ord.n];
      }
      if (sr && x.sr_ix >= 0) {
        /* 35.6: the split file's request ended: done (its end, or its cut), cancelled, or broken */
        const long long pos = x.from + x.got;
        const int stopped = run->o->cancel && *run->o->cancel;
        tf_mutex_lock(&sr->lock);
        const long long stop = x.stop;
        const int reached = (stop >= 0 && pos >= stop) || pos >= size || (!rc && r.cut);
        const char *how = reached ? "done" : stopped ? "cancelled" : "broken";
        sr->q[x.sr_ix].ended = 1;
        TfSplitEv ev = {TF_SE_END, split_now(), sr->q[x.sr_ix].id, NULL, how, 0, 0, 0, 0};
        sr_event(sr, &ev);
        const int ranged = sr->ranged;
        if (!rc && r.wasted > 0) sr_count(sr, host, "wasted", r.wasted);
        tf_mutex_unlock(&sr->lock);
        if (ranged) {
          /* ranges of the file are under way: the run finishes the file */
          if (run->o->client)
            tf__client_count_host(run->o->client, host, !reached && !stopped, x.headed ? (x.t_head - x.t_sent) * 1000.0 : -1.0, x.got,
                                  x.headed ? t_end - x.t_head : 0, 0, reached || stopped ? -1 : rc ? tf__http_class(rc, &r) : TF_CLS_CUT,
                                  x.headed ? tf__http_proto(&r) : 0);
          if (!rc) tf_http_response_free(&r);
          asked_hosts |= 1u << (k % ord.n);
          last_asked = 1;
          rc = split_rest(sr, &x, want, &resumes, &ord, &k);
          if (rc == 0) {
            char lh[TF_EP_HOST] = "";
            tf_mutex_lock(&sr->lock);
            const char *l = sr_last_host(sr);
            snprintf(lh, sizeof lh, "%s", l ? l : host);
            const long long rb = sr->range_bytes;
            tf_mutex_unlock(&sr->lock);
            sr_end(sr);
            run->counted += rb; /* the ranges' bytes are in the progress already */
            char mp[1200];
            snprintf(mp, sizeof mp, "%s.ranges", part);
            remove(to);
            rc = rename(part, to) ? on_storage(tf__fail(TF_ERR_STORAGE_FAILED, "cannot move %s into place", rel)) : 0;
            remove(mp);
            etag_write(part, NULL, NULL);
            set_counted(run, size);
            installed = !rc;
            split_done = 1;
            if (installed && run->o->client) {
              tf__client_count_host(run->o->client, lh, 0, -1.0, 0, 0, 2, -1, 0);
              tf__client_count_outcome(run->o->client, lh, "moved", -1); /* 34.9.7: the file came from two hosts */
            }
            break;
          }
          if (rc == SPLIT_RESTART) {
            /* 16.1, 35.7 item 3: the file starts again from byte 0, without the hosts that served bad bytes */
            sr_end(sr);
            char mp[1200];
            snprintf(mp, sizeof mp, "%s.ranges", part);
            remove(part);
            remove(mp);
            etag_write(part, NULL, NULL);
            tf__cause("download", "hash", 0, NULL, NULL);
            rc = tf__fail(TF_ERR_CHECKSUM_MISMATCH, "%s", rel);
            if (++mismatches == 2) break;
            for (int t = 0; t < ord.n && mem_bad_host(ord.host[k % ord.n]); ++t) k++;
            continue;
          }
          /* the call's error: the partial file and its written ranges stay for the next call (35.8) */
          tf_mutex_lock(&sr->lock);
          sr_map_write(sr);
          tf_mutex_unlock(&sr->lock);
          sr_end(sr);
          break;
        }
      }
      if (sr) { /* no range of the file was started: the request is read as any other */
        sr_end(sr);
        sr = NULL;
        x.sr = NULL;
      }
      /* a request for the file went to the host (a held host's answer is none, and the token's request is not this one) */
      const int asked = x.asked;
      first_asked |= asked && k == 0;
      last_asked = asked;
      if (asked) asked_hosts |= bit;
      const int status_came = asked && (!rc || tf__http_failure(NULL, NULL) == TF__FAIL_ANSWER || x.headed);
      /* 34.9.1: the request's class as it ended (a write that failed on the device is none) and its HTTP version */
      int req_cls = asked && tf__error_code() != TF__ERR_IO ? tf__http_class(rc, &r) : -1;
      const int req_proto = status_came ? tf__http_proto(&r) : 0;
      if (asked) {
        tf_mutex_lock(&run->sh->lock);
        snprintf(run->sh->last_host, sizeof run->sh->last_host, "%s", host);
        tf_mutex_unlock(&run->sh->lock);
      }
      if (rc) st = tf__http_failure(NULL, NULL) == TF__FAIL_ANSWER ? r.status : 0;
      if (!rc) {
        st = r.status;
        if (st == 200 && from > 0 && run->o->client) /* 38.6: the whole file for a range (If-Range: the file changed) */
          tf__client_count_continuity(run->o->client, run->o->want_version, run->o->revision, tag[0] ? "restarted.validator" : "restarted.other", 1);
        if (st == 200 && from > 0 && file_size(whole) >= 0) {
          /* the whole file came for a range, beside the partial file: all of it, and it takes the partial
           * file's place with its own validator; less, and the partial file stays as it was */
          if (file_size(whole) == size) {
            remove(part);
            if (rename(whole, part)) rc = on_storage(tf__fail(TF_ERR_STORAGE_FAILED, "cannot put %s in the place of its partial file", rel));
            else etag_write(part, x.etag, host);
          } else {
            again = 1;
            req_cls = TF_CLS_CUT;
            tf__cause("download", "network", 0, NULL, NULL); /* a connection that ended */
            rc = tf__fail(TF_ERR_DOWNLOAD_FAILED, "the answer for %s ended early", rel);
          }
        } else if (st == 200 || st == 206) {
          /* an answer that ended before the file's last byte, or brought none, without an error of the
           * transport, is a connection that ended */
          if (file_size(part) < size) {
            again = 1;
            /* 4.1.0: an answer whose own length is not the file's (a 200's Content-Length, a 206's total) is no cut
             * connection: it is a 2xx that is not what was asked (24.3 invalid_answer), on to the next host as before */
            /* and a body that declared no length: never resumed from (its bytes are cut off), the next host asked */
            const int wrong = x.nolen || (st == 200 && r.content_length >= 0 && r.content_length != size) || (st == 206 && r.range_total >= 0 && r.range_total != size);
            if (x.nolen) cut_to(part, from);
            req_cls = wrong ? TF_CLS_BAD_BODY : TF_CLS_CUT;
            if (wrong) tf__cause("download", "invalid_answer", st, NULL, NULL);
            else tf__cause("download", "network", 0, NULL, NULL);
            rc = tf__fail(TF_ERR_DOWNLOAD_FAILED, wrong ? "the answer for %s is not its length" : "the answer for %s ended early", rel);
          }
        } else if (st >= 200 && st < 300) {
          /* a 204 or any other 2xx is not an answer to a file request */
          again = 1;
          req_cls = TF_CLS_BAD_BODY;
          tf__cause("download", "invalid_answer", st, NULL, NULL);
          rc = tf__fail(TF_ERR_DOWNLOAD_FAILED, "HTTP %d is not an answer to the request for %s", st, rel);
        } else {
          /* 4.0.1 (28.3, 28.4): an answer that is the host unreachable (a 5xx, a redirect, a 4xx that is not the
           * API's) is resumed at the next host; a refusal and a 429 are asked once and on no other host. (4.0.0
           * resumed after a 5xx only, on its one host, and never after network_blocked.) */
          const int cls = tf__ep_class(NULL, 0, &r);
          /* 4.1.0: a public file's 404 is "not here", whatever its body: the next host is asked */
          again = cls == TF_EP_UNREACHABLE || (run->o->public_file && st == 404);
          answered = !again;
          /* no answer takes the bytes already here, but a 416: the server has no such range, so they are past
           * its file */
          if (st == 416) {
            remove(part);
            etag_write(part, NULL, NULL);
            if (run->o->client) tf__client_count_continuity(run->o->client, run->o->want_version, run->o->revision, "restarted.too_long", 1);
          }
          rc = http_error(run, rel, &r);
        }
        tf_http_response_free(&r);
      }
      if (!rc && (st == 200 || st == 206) && x.nolen && file_size(part) == size) tainted = 1;
      /* bytes of an answer that declared no length, however it ended (a timeout, a reset): never resumed from */
      if (rc && x.nolen && file_size(part) > from) cut_to(part, from);
      /* a body that ran past the file's size (or its range) wrote bytes that are no file's: cut back, never resumed from,
       * a 2xx that is not what was asked (24.3 invalid_answer) */
      if (rc && st >= 200 && st < 300 && file_size(part) > from) {
        cut_to(part, from);
        req_cls = TF_CLS_BAD_BODY;
        tf__cause("download", "invalid_answer", st, NULL, NULL);
        again = 1;
      }
      /* 34.6: this model request in the day's per-host counts; unreachable: what a resume goes to the
       * next host for (no answer, a cut or stalled body, a 5xx, a 2xx that is not the file), never a refusal, a 429, a
       * cancel or a write that failed on the device; a cut transfer of 256 KiB or more counts at its rate over what came */
      if (asked && run->o->client) {
        const double head = x.headed ? x.t_head : t_end;
        tf__client_count_host(run->o->client, host, rc && again, status_came ? (head - x.t_sent) * 1000.0 : -1.0, x.got, t_end - head, 0, req_cls,
                              req_proto);
      }
      last_cls = req_cls;
      if (rc) {
        remove(whole); /* part of a whole file that did not all come */
        if (again && k == 0) { /* the first host's failure (28.7) */
          snprintf(first_reason, sizeof first_reason, "%s", *tf__cause_reason() ? tf__cause_reason() : "network");
          first_status = st;
        }
        /* the failure after the last resume, and every failure a resume is not for, is the call's error */
        if (!again || resumes == TF_DOWNLOAD_RESUMES || pause_before_resume(run->o, resumes)) break;
        resumes++;
        k++; /* 28.4: the resume goes to the next host */
        moved_file = 1;
        if (run->o->client && strcmp(host, ord.host[k % ord.n])) /* 34.9.7: this request left its host */
          tf__client_count_move(run->o->client, host, ord.host[k % ord.n], req_cls >= 0 ? req_cls : TF_CLS_NO_ANSWER);
        continue;
      }
    }
    /* every byte of the file went into the hash as it was written (4.0.1): its size and digest decide, with no second
     * read; else (a test's transport that writes the file itself, a prefix that could not be read) the file is read */
    int good;
    if (x.hashed == size && have_want && file_size(part) == size) {
      uint8_t got[32];
      tf_sha256_final(&x.sha, got);
      good = !memcmp(got, want, 32);
    } else {
      good = file_ok(part, size, sha);
      tf_mutex_lock(&run->sh->lock);
      tf__download_rereads++;
      tf_mutex_unlock(&run->sh->lock);
    }
    if (good) {
      if (sr) { /* the file was here already: its decide had nothing to do */
        sr_end(sr);
        sr = NULL;
      }
      remove(to);
      rc = rename(part, to) ? on_storage(tf__fail(TF_ERR_STORAGE_FAILED, "cannot move %s into place", rel)) : 0;
      etag_write(part, NULL, NULL);
      set_counted(run, size);
      installed = !rc;
      /* 34.6: the file's last byte came from this host; 34.9.7: after the file moved at least once */
      if (installed && run->o->client) {
        tf__client_count_host(run->o->client, host, 0, -1.0, 0, 0, 2, -1, 0);
        if (moved_file || k > 0) tf__client_count_outcome(run->o->client, host, "moved", -1);
      }
      break;
    }
    if (sr) {
      sr_end(sr);
      sr = NULL;
    }
    remove(part); /* the full size and not the file: it goes with its validator, and the file is fetched once more */
    etag_write(part, NULL, NULL);
    if (run->o->client) tf__client_count_host(run->o->client, host, 0, -1.0, 0, 0, 3, TF_CLS_BAD_BODY, 0); /* 34.9.1: on its last byte's host */
    if (run->o->client) tf__client_count_continuity(run->o->client, run->o->want_version, run->o->revision, "restarted.hash", 1);
    last_cls = TF_CLS_BAD_BODY;
    if (tainted) {
      /* bytes of an answer that declared no length: a 2xx that was not the file, no security signal */
      tf__cause("download", "invalid_answer", 200, NULL, NULL);
      rc = tf__fail(TF_ERR_DOWNLOAD_FAILED, "an answer for %s declared no length and was not the file", rel);
      tainted = 0;
    } else {
      tf__cause("download", "hash", 0, NULL, NULL);
      rc = tf__fail(TF_ERR_CHECKSUM_MISMATCH, "%s", rel);
    }
    if (++mismatches == 2) break;
  }
  /* 28.3 item 5, 28.4: the host the file was installed from, or refused or slowed down on, is P (the next file starts
   * there); when every host asked failed, P stays. A file another host gave after the first was unreachable is the
   * silent failover report (28.7) */
  if ((installed || answered) && !split_done) {
    tf__ep_settle(run->ep, TF_EP_MODELS, host, ord.probe);
    /* 4.1.0: a public file makes no failover report (a host without the pack yet is no failure) */
    if (k > 0 && first_reason[0] && !run->o->public_file) {
      /* 28.7: lastFailover however the file ended, back on its first host too; the silent report only when another
       * host answered */
      tf__ep_failed_over(run->ep, TF_EP_MODELS, ord.host[0], host, first_reason, first_status);
      /* 4.0.2: only when this call asked the first host and the host the file ended on: a first host a Retry-After held
       * (28.11) is no failover, and a 429 hold on the next host is no answer of that host */
      if (strcmp(host, ord.host[0]) && first_asked && last_asked) {
        tf__ep_note(TF_EP_MODELS, bits_n(asked_hosts) > 1);
        tf__rep_silent("download", "failover", first_status, NULL, first_reason);
      }
    }
  } else if (first_reason[0] && !run->o->public_file) {
    /* 28.7: every file whose first host was unreachable, a role of one host and an offline device included */
    tf__ep_failed_over(run->ep, TF_EP_MODELS, ord.host[0], NULL, first_reason, first_status);
  }
  if (rc) tf__cause_retries(resumes + (mismatches > 1 ? 1 : 0)); /* 24.2 retries: the resumes of 16.2 */
  /* 34.9.7: a file that did not come: cancelled on the host of the request in flight, else failed by its last request's
   * class on the last host asked (C cannot tell paused: it never knows the device had no network) */
  if (rc && run->o->client && host) {
    if (run->o->cancel && *run->o->cancel) tf__client_count_outcome(run->o->client, host, "cancelled", -1);
    else if (!installed) tf__client_count_outcome(run->o->client, host, "failed", last_cls >= 0 ? last_cls : TF_CLS_NO_ANSWER);
  }
  if (installed && host) {
    tf_mutex_lock(&run->sh->lock);
    snprintf(run->sh->file_host, sizeof run->sh->file_host, "%s", split_done ? run->sh->file_host : host);
    tf_mutex_unlock(&run->sh->lock);
  }
  free(part);
  free(whole);
  return rc;
}

volatile int *tf__download_test_cancel;
int tf__download_file_test(TfEndpoints *ep, const char *path, const char *rel, long long size, const char *sha_hex, const char *to) {
  tf__clear_error();
  TfDownload o = tf__download_defaults();
  o.key = "qlk_v1_test_aaaaaaaaaaaaaaaaaaaaaa";
  o.cancel = tf__download_test_cancel;
  Shared sh;
  memset(&sh, 0, sizeof sh);
  tf_mutex_init(&sh.lock);
  tf_cond_init(&sh.cv);
  sh.o = &o;
  sh.total = size;
  Run run;
  memset(&run, 0, sizeof run);
  run.o = &o;
  run.sh = &sh;
  run.ep = ep;
  snprintf(run.path, sizeof run.path, "%s", path);
  /* 4.0.5: a test that sets the switch makes this file the download's split file */
  static const TfJson the_file;
  if (tf__split_test_switch) {
    sh.split_f = run.cur_f = &the_file;
    sh.sw = *tf__split_test_switch;
    sh.in_share = tf__split_test_in_share;
  }
  const int rc = fetch_raw(&run, rel, size, sha_hex, to);
  tf_cond_destroy(&sh.cv);
  tf_mutex_destroy(&sh.lock);
  return rc;
}

/* 4.1.0: a public file of the models hosts, the reference pack: folder (ending in '/') and name, on
 * the set's models hosts in their order with 16.2's resumes and 28.4's failover; no key, no token, no redirect, and a
 * 404 asks the next host. Its size and SHA-256 decide; it goes to `to`, its partial file beside it (kept for a resume). */
int tf__download_public(TfEndpoints *ep, const char *folder, const char *name, long long size, const char *sha_hex, const char *to,
                        volatile int *cancel) {
  TfDownload o = tf__download_defaults();
  o.public_file = 1;
  o.cancel = cancel;
  Shared sh;
  memset(&sh, 0, sizeof sh);
  tf_mutex_init(&sh.lock);
  tf_cond_init(&sh.cv);
  sh.o = &o;
  sh.total = size;
  Run run;
  memset(&run, 0, sizeof run);
  run.o = &o;
  run.sh = &sh;
  run.ep = ep;
  snprintf(run.path, sizeof run.path, "%s", folder);
  const int rc = fetch_raw(&run, name, size, sha_hex, to);
  tf_cond_destroy(&sh.cv);
  tf_mutex_destroy(&sh.lock);
  return rc;
}

static void mkparent(const char *full) {
  char *dir = (char *)malloc(strlen(full) + 1);
  if (!dir) return;
  strcpy(dir, full);
  char *sl = strrchr(dir, '/');
  if (sl) {
    *sl = 0;
    tf_mkdirs(dir);
  }
  free(dir);
}

/* One entry fetched and checked on a lane (4.0.1: an encrypted entry's CDN form is only downloaded here; the Core
 * installs it on the caller's thread, after the lease, install_entry) */
static int fetch_entry(Run *run, const TfJson *f) {
  const TfDownload *o = run->o;
  const char *p = tf_json_str(tf_json_get(f, "path"));
  const long long size = (long long)tf_json_get(f, "size")->num;
  const char *sha = tf_json_str(tf_json_get(f, "sha256"));
  const char *enc = tf_json_str(tf_json_get(f, "encoding"));
  if (!enc || !strcmp(enc, "identity")) {
    char *full = tf_path_join(o->dest, p);
    if (!full) return tf__fail(TF_ERR_ENGINE_FAILED, "out of memory");
    mkparent(full);
    const int rc = fetch_raw(run, p, size, sha, full);
    free(full);
    return rc;
  }
  if (!strcmp(enc, "qle1")) {
    const TfJson *d = tf_json_get(f, "decoded");
    const char *dp = tf_json_str(tf_json_get(d, "path"));
    char rel[1100];
    snprintf(rel, sizeof rel, "cdn/%s.qle", dp);
    char *cdn = tf_path_join(o->dest, rel);
    if (!cdn) return tf__fail(TF_ERR_ENGINE_FAILED, "out of memory");
    mkparent(cdn);
    const int rc = fetch_raw(run, p, size, sha, cdn);
    free(cdn);
    return rc;
  }
  if (strcmp(enc, "gzip")) return tf__fail(TF_ERR_MODEL_INVALID, "%s has the unknown encoding %s", p, enc);
  const TfJson *d = tf_json_get(f, "decoded");
  const char *dp = tf_json_str(tf_json_get(d, "path"));
  const long long dsize = (long long)tf_json_get(d, "size")->num;
  const char *dsha = tf_json_str(tf_json_get(d, "sha256"));
  char *dfull = tf_path_join(o->dest, dp), *gz = tf_path_join(o->dest, p);
  int rc = 0;
  if (!dfull || !gz) rc = tf__fail(TF_ERR_ENGINE_FAILED, "out of memory");
  else if (file_ok(dfull, dsize, dsha)) {
    run->counted = 0;
    set_counted(run, size);
  }
  else {
    mkparent(gz);
    mkparent(dfull);
    rc = fetch_raw(run, p, size, sha, gz);
    if (!rc) {
      /* sizeof counts the suffix and its NUL; "+ 8" was one byte short (heap corruption for about half of all
       * destination path lengths once gzip files were really fetched) */
      char *tmp = (char *)malloc(strlen(dfull) + sizeof(".inflate"));
      if (!tmp) {
        free(dfull);
        free(gz);
        return tf__fail(TF_ERR_ENGINE_FAILED, "out of memory");
      }
      snprintf(tmp, strlen(dfull) + sizeof(".inflate"), "%s.inflate", dfull);
      if (tf_gunzip_file(gz, tmp) || !file_ok(tmp, dsize, dsha)) {
        remove(tmp);
        remove(gz); /* any mismatch deletes both */
        tf__cause("download", "hash", 0, NULL, NULL);
        rc = tf__fail(TF_ERR_CHECKSUM_MISMATCH, "%s", dp);
      } else {
        remove(dfull);
        rc = rename(tmp, dfull) ? on_storage(tf__fail(TF_ERR_STORAGE_FAILED, "cannot move %s into place", dp)) : 0;
        remove(gz);
      }
      free(tmp);
    }
  }
  free(dfull);
  free(gz);
  return rc;
}

/* 4.0.5 (38.11 C item 3): the bytes of an entry already on the device from an earlier call or process (its partial file,
 * or the ranges kept beside it), which the free-space check does not ask room for again */
static long long kept_of(const TfDownload *o, const TfJson *f, long long size) {
  const char *p = tf_json_str(tf_json_get(f, "path")), *enc = tf_json_str(tf_json_get(f, "encoding"));
  char rel[1200];
  if (enc && !strcmp(enc, "qle1")) snprintf(rel, sizeof rel, "cdn/%s.qle.part", tf_json_str(tf_json_get(tf_json_get(f, "decoded"), "path")));
  else snprintf(rel, sizeof rel, "%s.part", p ? p : "");
  char *full = tf_path_join(o->dest, rel);
  long long have = full ? file_size(full) : -1;
  if (full) {
    char mp[1300];
    snprintf(mp, sizeof mp, "%s.ranges", full);
    long long r[64][2];
    const int n = tf_file_exists(mp) ? map_read(mp, size, r, 64) : 0;
    if (n > 0) {
      have = 0;
      for (int i = 0; i < n; ++i) have += r[i][1] - r[i][0];
    }
  }
  free(full);
  return have < 0 ? 0 : have > size ? size : have;
}
/* 1 when the entry's file is already in place and verified (a qle1 entry: its device form, which only the Core
 * writes, is there; the Core checks its tags at open) */
static int entry_done(const TfDownload *o, const TfJson *f) {
  const char *enc = tf_json_str(tf_json_get(f, "encoding"));
  if (enc && !strcmp(enc, "qle1")) {
    char rel[1100];
    snprintf(rel, sizeof rel, "dev/%s.qld", tf_json_str(tf_json_get(tf_json_get(f, "decoded"), "path")));
    char *dev = tf_path_join(o->dest, rel);
    const int here = dev && tf_file_exists(dev);
    free(dev);
    return here;
  }
  const TfJson *loc = enc && !strcmp(enc, "gzip") ? tf_json_get(f, "decoded") : f;
  char *full = tf_path_join(o->dest, tf_json_str(tf_json_get(loc, "path")));
  const int ok = full && file_ok(full, (long long)tf_json_get(loc, "size")->num, tf_json_str(tf_json_get(loc, "sha256")));
  free(full);
  return ok;
}

/* ------------------------------------------------------------------ 4.0.1: the lanes */
#define TF_MAX_LANES 8
enum { JOB_WAIT = 0, JOB_RUN = 1, JOB_DONE = 2, JOB_FAIL = 3 };
typedef struct {
  const TfJson *f;   /* the manifest entry */
  long long size;    /* as stored */
  int state;         /* JOB_WAIT, JOB_RUN, JOB_DONE (fetched and checked: the CDN form of an encrypted entry), JOB_FAIL */
  int touched;       /* this call wrote bytes of it */
  int rc;            /* its failure, and the error its lane had */
  TfErrState err;
} Job;
typedef struct {
  Shared sh;
  TfDownload lo;     /* the lanes' options: the caller's, with the call's stop as the cancel flag */
  Job *jobs;         /* the files to fetch, largest first */
  int n;
  long long done0;   /* the bytes of the files that were in place before any lane ran */
  char base[512];    /* where the lanes read the files: a folder (a lease's base, or a path) */
  TfEndpoints *ep;   /* 4.0.1: the models hosts every lane asks */
  int failed;        /* a job failed: no lane takes another, and the first failure is the call's */
  int first_fail;
  int live;          /* lanes running */
  TfThread th[TF_MAX_LANES];
  int nth;
} Pool;

static void lane_main(void *arg) {
  Pool *pl = (Pool *)arg;
  Run run;
  memset(&run, 0, sizeof run);
  run.o = &pl->lo;
  run.sh = &pl->sh;
  run.ep = pl->ep;
  run.conn = tf__http_conn_open();
  tf_mutex_lock(&pl->sh.lock);
  snprintf(run.base, sizeof run.base, "%s", pl->base);
  tf_mutex_unlock(&pl->sh.lock);
  folder_of(&run, run.base); /* 4.0.1 (28.4): its path, through the models hosts (the base's own host first) */
  for (;;) {
    Job *j = NULL;
    tf_mutex_lock(&pl->sh.lock);
    if (!pl->failed && !pl->sh.stop)
      for (int i = 0; i < pl->n && !j; ++i)
        if (pl->jobs[i].state == JOB_WAIT) {
          j = &pl->jobs[i];
          j->state = JOB_RUN;
        }
    tf_mutex_unlock(&pl->sh.lock);
    if (!j) break;
    tf__clear_error();
    run.cur_f = j->f;
    const int rc = fetch_entry(&run, j->f);
    int stop_others = 0;
    tf_mutex_lock(&pl->sh.lock);
    j->touched |= run.touched;
    if (rc) {
      j->state = JOB_FAIL;
      j->rc = rc;
      tf__err_save(&j->err);
      if (!pl->failed) {
        pl->failed = 1;
        pl->first_fail = (int)(j - pl->jobs);
        stop_others = 1;
      }
    } else {
      j->state = JOB_DONE;
    }
    tf_cond_signal(&pl->sh.cv);
    tf_mutex_unlock(&pl->sh.lock);
    /* the first failure ends the call: the other lanes' requests in flight end too, their partial files kept */
    if (stop_others) tf__http_cancel(&pl->sh.stop);
  }
  tf__http_conn_close(run.conn);
  tf_mutex_lock(&pl->sh.lock);
  pl->live--;
  tf_cond_signal(&pl->sh.cv);
  tf_mutex_unlock(&pl->sh.lock);
}

/* the lanes start on `base` (at most tf__download_lanes, one per job at most); the count started, 0 when no thread
 * could start (the caller then runs one lane itself) */
static int pool_start(Pool *pl, const char *base) {
  pl->sh.stop = 0;
  pl->failed = 0;
  pl->first_fail = -1;
  snprintf(pl->base, sizeof pl->base, "%s", base ? base : "");
  int want = tf__download_lanes < 1 ? 1 : tf__download_lanes > TF_MAX_LANES ? TF_MAX_LANES : tf__download_lanes;
  if (want > pl->n) want = pl->n;
  tf_mutex_lock(&pl->sh.lock);
  for (pl->nth = 0; pl->nth < want; ++pl->nth) {
    if (tf_thread_start(&pl->th[pl->nth], lane_main, pl)) break;
    pl->live++;
  }
  tf_mutex_unlock(&pl->sh.lock);
  return pl->nth;
}
static void pool_join(Pool *pl) {
  for (int i = 0; i < pl->nth; ++i) tf_thread_join(pl->th[i]);
  pl->nth = 0;
}

/* everything one entry's fetch may have left in dest: the file, its partial file, validator and whole file beside it
 * (an encrypted entry: its CDN form; a gzip entry: the stored file and the decoded one) */
static void remove_with_parts(const char *full) {
  if (!full) return;
  static const char *const sfx[] = {"", ".part", ".part.etag", ".part.new", ".inflate", ".part.ranges"};
  for (size_t i = 0; i < sizeof sfx / sizeof sfx[0]; ++i) {
    const size_t n = strlen(full) + strlen(sfx[i]) + 1;
    char *p = (char *)malloc(n);
    if (!p) continue;
    snprintf(p, n, "%s%s", full, sfx[i]);
    remove(p);
    free(p);
  }
}
static void remove_entry(const TfDownload *o, const TfJson *f) {
  const char *p = tf_json_str(tf_json_get(f, "path")), *enc = tf_json_str(tf_json_get(f, "encoding"));
  const char *dp = tf_json_str(tf_json_get(tf_json_get(f, "decoded"), "path"));
  if (enc && !strcmp(enc, "qle1") && dp) {
    char rel[1100];
    snprintf(rel, sizeof rel, "cdn/%s.qle", dp);
    char *cdn = tf_path_join(o->dest, rel);
    remove_with_parts(cdn);
    free(cdn);
    return;
  }
  char *full = tf_path_join(o->dest, p);
  remove_with_parts(full);
  free(full);
  if (enc && !strcmp(enc, "gzip") && dp) {
    char *d = tf_path_join(o->dest, dp);
    remove_with_parts(d);
    free(d);
  }
}
/* the lanes stopped, and every file this call fetched removed (a lease that did not come, or named another folder):
 * the jobs wait again from nothing */
static void pool_drop(Pool *pl, const TfDownload *o) {
  tf__http_cancel(&pl->sh.stop);
  pool_join(pl);
  for (int i = 0; i < pl->n; ++i) {
    if (pl->jobs[i].touched) remove_entry(o, pl->jobs[i].f);
    pl->jobs[i].state = JOB_WAIT;
    pl->jobs[i].touched = 0;
    pl->jobs[i].rc = 0;
  }
  tf_mutex_lock(&pl->sh.lock);
  pl->sh.done = pl->done0;
  pl->failed = 0;
  pl->first_fail = -1;
  pl->live = 0;
  pl->sh.stop = 0;
  tf_mutex_unlock(&pl->sh.lock);
}
/* the progress on the caller's thread: the bytes of the files asked for that are here */
static void report_progress(Pool *pl, long long *last) {
  const TfDownload *o = pl->sh.o;
  if (!o->progress) return;
  tf_mutex_lock(&pl->sh.lock);
  const long long d = pl->sh.done, t = pl->sh.total;
  tf_mutex_unlock(&pl->sh.lock);
  if (d == *last) return;
  *last = d;
  o->progress(o->user, d > t ? t : d < 0 ? 0 : d, t);
}
/* Waits until job j is fetched (0), the lanes failed (1: the first failure is the call's), or they all ended without
 * it (2: the call was cancelled). The progress is reported while waiting, and a cancel of the caller (its Client
 * going) ends the lanes. */
static int wait_job(Pool *pl, Job *j, long long *last) {
  const TfDownload *o = pl->sh.o;
  for (;;) {
    tf_mutex_lock(&pl->sh.lock);
    if (j->state != JOB_DONE && !pl->failed && pl->live > 0) tf_cond_wait_ms(&pl->sh.cv, &pl->sh.lock, 100);
    const int st = j->state, failed = pl->failed, live = pl->live;
    tf_mutex_unlock(&pl->sh.lock);
    report_progress(pl, last);
    if (st == JOB_DONE) return 0;
    if (failed) return 1;
    if (live <= 0) return 2;
    if (o->cancel && *o->cancel && !pl->sh.stop) tf__http_cancel(&pl->sh.stop);
  }
}
/* the Core installs an encrypted entry's CDN form (on the caller's thread, after the lease); 0 for a plain entry */
static int install_entry(const TfDownload *o, const TfJson *f, const char *mbytes, size_t mn) {
  const char *enc = tf_json_str(tf_json_get(f, "encoding"));
  if (!enc || strcmp(enc, "qle1") || !o->install) return 0;
  const char *dp = tf_json_str(tf_json_get(tf_json_get(f, "decoded"), "path"));
  const int rc = o->install(o->hook_user, dp, mbytes, mn);
  /* a container the Core refused is fetched again next time; one that waits for a lease stays */
  if (!rc || rc == TF_ERR_CHECKSUM_MISMATCH || rc == TF_ERR_MODEL_INVALID) {
    char rel[1100];
    snprintf(rel, sizeof rel, "cdn/%s.qle", dp);
    char *cdn = tf_path_join(o->dest, rel);
    if (cdn) remove(cdn);
    free(cdn);
  }
  return rc;
}

int tf__download_model(const TfDownload *opt) {
  tf__clear_error();
  TfDownload o = opt ? *opt : tf__download_defaults();
  if (!o.repo) o.repo = "Quran-Lab/tajweedformer-v4";
  if (!o.folder) o.folder = "sdk/v4.0";
  if (!o.revision || !o.dest || !o.key) return tf__fail(TF_ERR_INVALID_ARGUMENT, "a key, a build and a destination folder are required");
  if (tf_mkdirs(o.dest)) return on_storage(tf__fail(TF_ERR_STORAGE_FAILED, "cannot create %s", o.dest));
  Pool pl;
  memset(&pl, 0, sizeof pl);
  tf_mutex_init(&pl.sh.lock);
  tf_cond_init(&pl.sh.cv);
  pl.sh.o = &o;
  pl.lo = o;
  pl.lo.cancel = &pl.sh.stop;
  pl.lo.progress = NULL;
  pl.first_fail = -1;
  Run run;
  memset(&run, 0, sizeof run);
  run.o = &o;
  run.sh = &pl.sh;
  /* 4.0.1 (28.4): the Client's models hosts (the downloader's own tests: a set of their own, cdn_url their one host)
   * and the build's folder: the held lease's for the build, else the one the API names for it */
  TfEndpoints *own_ep = NULL;
  run.ep = pl.ep = o.client ? tf__client_endpoints(o.client) : (own_ep = tf__ep_new(NULL, o.cdn_url));
  char mfolder[600] = "";
  if (o.base_hint && folder_of(&run, o.base_hint)) snprintf(mfolder, sizeof mfolder, "%s", o.base_hint);
  else if (!tf__model_folder(mfolder, sizeof mfolder, tf__ep_prefix(run.ep), o.repo, o.revision, o.folder)) folder_of(&run, mfolder);
  else mfolder[0] = 0;
  if (!run.ep || !mfolder[0]) {
    tf__ep_free(own_ep);
    tf_cond_destroy(&pl.sh.cv);
    tf_mutex_destroy(&pl.sh.lock);
    return tf__fail(run.ep ? TF_ERR_INVALID_ARGUMENT : TF_ERR_ENGINE_FAILED, run.ep ? "the model folder of %s is too long" : "out of memory", o.revision);
  }
  /* 3.1.3: a kept connection for the manifest (each lane keeps its own for the files) */
  run.conn = tf__http_conn_open();
  TfHttpResponse r;
  /* The manifest is asked once (of the models hosts in their order): there is no partial file to go on from,
   * nothing is lost when the call ends here, and a start with a model on disk is not held up when no model host
   * answers. */
  Xfer mx;
  memset(&mx, 0, sizeof mx);
  mx.run = &run;
  int net = 0, rc = 0;
  if (o.manifest_text && o.manifest_n) {
    /* 4.0.5 (38.5): the owed record's manifest, already verified once: checked again below, never fetched again */
    memset(&r, 0, sizeof r);
    r.status = 200;
    r.body = (char *)malloc(o.manifest_n + 1);
    if (r.body) {
      memcpy(r.body, o.manifest_text, o.manifest_n);
      r.body[o.manifest_n] = 0;
      r.body_n = o.manifest_n;
    } else {
      rc = tf__fail(TF_ERR_ENGINE_FAILED, "out of memory");
    }
  } else {
    rc = get(&run, NULL, "manifest.json", &mx, NULL, &r, &net);
  }
  if (!rc && r.status != 200) {
    rc = http_error(&run, "manifest.json", &r);
    tf_http_response_free(&r);
  }
  tf__http_conn_close(run.conn);
  run.conn = NULL;
  if (rc) {
    tf__ep_free(own_ep);
    tf_cond_destroy(&pl.sh.cv);
    tf_mutex_destroy(&pl.sh.lock);
    return rc;
  }
  /* the same acceptance checks, in the same order, as an open from disk (tf__manifest_accept) */
  TfJson *m = NULL;
  rc = tf__manifest_accept(r.body, r.body_n, o.check_build ? o.revision : NULL, o.want_version,
                           o.trusted_key_hex ? o.trusted_key_hex : TF_QURANLAB_KEY_HEX, 0, &m, NULL, NULL, NULL);
  if (rc) /* 24.3 manifest: its signature, its form, a build this SDK cannot run, not the build the config named */
    tf__cause_now(rc, "manifest", rc == TF_ERR_SIGNATURE_INVALID ? "signature" : rc == TF_ERR_MODEL_INCOMPATIBLE ? "incompatible" : rc == TF_ERR_CHECKSUM_MISMATCH ? "hash" : "parse",
                  200, NULL, NULL);
  const int format = rc ? 0 : (int)tf_json_get(m, "format")->num;
  const TfJson *files = rc ? NULL : tf_json_get(m, "files");
  if (!rc && (!files || files->type != TJ_ARR)) rc = tf__fail(TF_ERR_MODEL_INVALID, "manifest.json lists no files");
  for (int i = 0; !rc && i < files->n; ++i) {
    const TfJson *f = &files->kids[i];
    const char *p = tf_json_str(tf_json_get(f, "path"));
    const TfJson *d = tf_json_get(f, "decoded");
    const char *dp = d ? tf_json_str(tf_json_get(d, "path")) : NULL;
    const char *enc = tf_json_str(tf_json_get(f, "encoding"));
    if (!p || strstr(p, "..") || p[0] == '/' || strchr(p, '\\') || (dp && (strstr(dp, "..") || dp[0] == '/' || strchr(dp, '\\'))) ||
        !tf_json_is_int(tf_json_get(f, "size")) || !tf_json_str(tf_json_get(f, "sha256")) ||
        (enc && (!strcmp(enc, "gzip") || !strcmp(enc, "qle1")) && (!dp || !tf_json_is_int(tf_json_get(d, "size")) || !tf_json_str(tf_json_get(d, "sha256")))))
      rc = tf__fail(TF_ERR_MODEL_INVALID, "manifest.json lists a path that is not inside the folder");
  }
  /* 4.0.1: the build's key id is the one the signed config names beside it (18.4.5), checked before any file is asked
   * for (the lease hook checks it too) */
  if (!rc && o.want_key_id) {
    const char *kid = tf_json_str(tf_json_get(tf_json_get(m, "encryption"), "key_id"));
    if (!kid || strcmp(kid, o.want_key_id))
      rc = tf__fail(TF_ERR_MODEL_INVALID, "the manifest names key id %s, the signed config named %s", kid ? kid : "none", o.want_key_id);
  }
  /* a context this build does not have (the config's inference.context is written for every build): the build's
   * default instead, the same choice the Model makes (inference.context in the shared vectors) */
  char fallback[32] = "";
  if (!rc && o.contexts && !o.only_role) {
    int any = 0;
    for (int i = 0; !any && i < files->n; ++i) {
      const TfJson *f = &files->kids[i];
      const char *p = tf_json_str(tf_json_get(f, "path")), *cx = tf_json_str(tf_json_get(f, "context")), *slash = strchr(p, '/');
      if (format == 3) any = cx && strcmp(cx, "*") && ctx_wanted(cx, strlen(cx), o.contexts);
      else any = slash && ctx_wanted(p, (size_t)(slash - p), o.contexts);
    }
    if (!any) {
      const char *dc = tf_json_str(tf_json_get(m, "default_context"));
      snprintf(fallback, sizeof fallback, "%s", dc ? dc : "c16_l64");
      o.contexts = fallback;
      pl.lo.contexts = fallback;
    }
  }
  /* what is asked for, and how many bytes of it (as stored); the files not in place yet are the jobs */
  char *want = !rc ? (char *)calloc((size_t)files->n + 1, 1) : NULL;
  int *jix = !rc ? (int *)malloc(((size_t)files->n + 1) * sizeof(int)) : NULL;
  pl.jobs = !rc ? (Job *)calloc((size_t)files->n + 1, sizeof(Job)) : NULL;
  if (!rc && (!want || !jix || !pl.jobs)) rc = tf__fail(TF_ERR_ENGINE_FAILED, "out of memory");
  long long missing = 0, room = 0;
  for (int i = 0; !rc && i < files->n; ++i) {
    const TfJson *f = &files->kids[i];
    const int w = format == 3 ? in_profile3(f, o.contexts, o.only_role, o.want_recited) : in_profile2(tf_json_str(tf_json_get(f, "path")), o.contexts, o.only_role);
    if (w < 0) {
      rc = tf__fail(TF_ERR_MODEL_INVALID, "manifest.json: files[%d].platforms is neither \"*\" nor a list of platform names", i);
      break;
    }
    want[i] = (char)w;
    if (!w) continue;
    const long long size = (long long)tf_json_get(f, "size")->num;
    pl.sh.total += size;
    if (entry_done(&o, f)) {
      pl.done0 += size;
      continue;
    }
    const TfJson *d = tf_json_get(f, "decoded");
    const long long dsize = d ? (long long)tf_json_get(d, "size")->num : 0;
    missing += size - kept_of(&o, f, size); /* 38.11: kept bytes need no room again */
    if (dsize > room) room = dsize; /* a gzip file and its decoded copy (a CDN form and its device form) are on disk together for a moment */
    pl.jobs[pl.n].f = f;
    pl.jobs[pl.n].size = size;
    pl.n++;
  }
  pl.sh.done = pl.done0;
  if (!rc && o.only_role && pl.sh.total == 0) rc = tf__fail(TF_ERR_MODEL_MISSING, "this build has no %s data", o.only_role);
  if (!rc && missing > 0) {
    /* SPEC 13.4: not enough space is its own error, before any byte is fetched */
    const long long avail = tf__free_bytes(o.dest);
    if (avail >= 0 && avail < missing + room) {
      rc = tf__fail_storage_full(missing + room, avail);
      tf__cause_now(rc, "download", "quota", 0, NULL, NULL);
    }
  }
  /* 4.0.1: the lanes take the largest file first (the weights start at once, the small files fill the other lanes): a
   * stable insertion sort, the manifest's order among equal sizes; jix maps a manifest entry to its job */
  if (!rc) {
    for (int a = 1; a < pl.n; ++a) {
      const Job t = pl.jobs[a];
      int b = a - 1;
      while (b >= 0 && pl.jobs[b].size < t.size) {
        pl.jobs[b + 1] = pl.jobs[b];
        b--;
      }
      pl.jobs[b + 1] = t;
    }
    for (int i = 0; i < files->n; ++i) jix[i] = -1;
    for (int k = 0; k < pl.n; ++k)
      for (int i = 0; i < files->n; ++i)
        if (&files->kids[i] == pl.jobs[k].f) jix[i] = k;
    /* 4.0.5 (SPLIT_40.md 35.1, 35.2): the largest file is the download's split file; the switch is read now from the config
     * in force (or a test's) */
    pl.sh.split_f = pl.n > 0 ? pl.jobs[0].f : NULL;
    if (o.client) {
      tf__client_split_switch(o.client, &pl.sh.sw, &pl.sh.in_share);
    } else if (tf__split_test_switch) {
      pl.sh.sw = *tf__split_test_switch;
      pl.sh.in_share = tf__split_test_in_share;
    }
  }
  /* 4.0.1: with a lease hook, the lanes start before it from the build's folder the manifest came from (through the
   * models hosts) while the hook makes the install key, attests and asks the lease on this thread */
  char prebase[600] = "";
  int started = 0, inline_lane = 0;
  /* 4.1.0 (44.2 item 1): a new build's download asks no lease; its owed record is written here, before every file */
  if (!rc && o.base_used) snprintf(o.base_used, o.base_used_cap, "%s", mfolder);
  if (!rc && !o.after_manifest && o.on_manifest) o.on_manifest(o.hook_user, r.body, r.body_n);
  if (!rc && pl.n > 0 && o.after_manifest && tf__download_early) snprintf(prebase, sizeof prebase, "%s", mfolder);
  if (!rc && pl.n > 0 && (!o.after_manifest || prebase[0])) {
    started = pool_start(&pl, o.after_manifest ? prebase : mfolder);
    if (!started && !o.after_manifest) inline_lane = 1; /* no thread: one lane on this thread */
  }
  /* SDK 4.0: the lease before any container is installed (the Core needs it), with the manifest just accepted */
  if (!rc && o.after_manifest) {
    rc = o.after_manifest(o.hook_user, r.body, r.body_n, m, run.base, sizeof run.base);
    const size_t bl = strlen(run.base);
    /* 4.0.1 (28.4): the files from the lease answer's folder, through the models hosts (its host first when it is
     * not one of them); a base that names no folder downloads nothing */
    if (bl && (run.base[bl - 1] != '/' || !folder_of(&run, run.base))) run.base[0] = 0;
    /* SDK 4.0: a file only from the lease answer's model folder (a build already here needs none) */
    if (!rc && pl.n > 0 && !run.base[0]) {
      rc = tf__fail(TF_ERR_SERVER_REJECTED, "invalid_response: the lease answer names no model folder on Quran Lab's hosts; nothing was downloaded");
      tf__cause_now(rc, "lease", "invalid_answer", 200, NULL, "invalid_response"); /* a 200 that is not what was asked for */
    }
    if (rc) {
      /* no lease. 4.0.5 (38.6, 18.4.1 step 4 amended): an answer that never came (no answer, a 5xx, a 429, a cancel) keeps
       * what the lanes fetched, unconfirmed: the CDN form, held to the signed manifest and installed only once an answer
       * names its folder. A refusal (the API's JSON 4xx) or an answer without a folder drops it, as before */
      int lst = 0, lapi = 0;
      tf__http_answer(&lst, &lapi);
      const char *ans = lst >= 400 && lst < 500 && lst != 429 && lapi ? "refused" : lst >= 200 && lst < 300 ? "no_folder" : "unreachable";
      if (started && (tf__cont_lease(0, ans) & TF_LEASE_DROP)) {
        pool_drop(&pl, &o);
      } else if (started) {
        tf__http_cancel(&pl.sh.stop);
        pool_join(&pl);
      }
      started = 0;
    } else if (started && !same_folder(run.base, prebase)) {
      /* the lease answer names another folder: what came from the host goes, and the files come from that folder */
      pool_drop(&pl, &o);
      started = 0;
    }
    if (!rc && pl.n > 0 && !started) {
      started = pool_start(&pl, run.base);
      if (!started) inline_lane = 1;
    }
  }
  if (!rc && inline_lane) {
    snprintf(pl.base, sizeof pl.base, "%s", o.after_manifest ? run.base : mfolder);
    pl.live = 1;
    lane_main(&pl);
  }
  long long last = -1;
  if (!rc) report_progress(&pl, &last);
  /* the installs, on this thread, each file once its lane has it: the build's layout first (the Core keys the install
   * mark of the weights with it, 18.7.4), then the manifest's order. 4.1.0: a file the Core will not install now because
   * the open model reads it (QLC_E_BUSY, a take of it running) keeps its CDN form, checked, and the download goes on: it
   * ends "not now" (TF__ERR_NOT_NOW), a download that came whole, never a failed one; the install is done once the take
   * ended (tf__model_installs_owed) */
  int lane_failed = 0, not_now = 0;
  for (int pass = 0; pass < 2 && !rc; ++pass)
    for (int i = 0; !rc && i < files->n; ++i) {
      const char *role = tf_json_str(tf_json_get(&files->kids[i], "role"));
      const int layout = role && !strcmp(role, "layout");
      if (!want[i] || layout != (pass == 0) || jix[i] < 0) continue;
      const int w = wait_job(&pl, &pl.jobs[jix[i]], &last);
      if (w == 1) {
        lane_failed = 1;
        rc = TF_ERR_DOWNLOAD_FAILED;
      } else if (w == 2) {
        rc = tf__fail(TF_ERR_DOWNLOAD_FAILED, "the download was cancelled");
      } else {
        rc = install_entry(&o, &files->kids[i], r.body, r.body_n);
        if (rc == TF_ERR_SESSION_OPEN) {
          not_now = 1;
          rc = 0;
          tf__clear_error();
        }
      }
    }
  if (rc && started) tf__http_cancel(&pl.sh.stop);
  pool_join(&pl);
  if (lane_failed) {
    /* the first file that failed is the call's error, as its lane had it */
    const Job *j = &pl.jobs[pl.first_fail >= 0 ? pl.first_fail : 0];
    tf__err_restore(&j->err);
    rc = j->rc ? j->rc : tf__fail(TF_ERR_DOWNLOAD_FAILED, "a file could not be downloaded");
  }
  if (!rc && not_now) rc = TF__ERR_NOT_NOW;
  const int failed = rc && rc != TF__ERR_NOT_NOW;
  /* 34.9.7: the download ended ready on the host of its last file, or not ready on the host of its last request; and
   * 34.9.2: its host counts are sealed alone and sent at once */
  const int quiet = o.quiet_unreached && failed && !pl.sh.first_byte;
  if (o.client && !quiet && (pl.sh.last_host[0] || pl.sh.file_host[0])) {
    const char *oh = !failed && pl.sh.file_host[0] ? pl.sh.file_host : pl.sh.last_host[0] ? pl.sh.last_host : pl.sh.file_host;
    tf__client_count_outcome(o.client, oh, failed ? "not_ready" : "ready", -1);
  }
  if (o.first_byte_at) *o.first_byte_at = pl.sh.first_byte;
  if (o.kept) *o.kept = pl.sh.kept;
  /* 35.9 arms: a download that fetched files ended on its P, outside or inside the switch's share */
  if (o.client && pl.n > 0) {
    char p_host[TF_EP_HOST];
    tf__ep_preferred(run.ep, TF_EP_MODELS, p_host);
    if (p_host[0]) tf__client_count_split(o.client, p_host, pl.sh.in_share ? "arms_acted" : "arms_count", failed ? 1 : 0);
  }
  free(want);
  free(jix);
  free(pl.jobs);
  if (o.client && !quiet && (pl.n > 0 || failed)) tf__client_download_end(o.client, !failed); /* a download that fetched or failed */
  if (!failed) {
    char *mp = tf_path_join(o.dest, "manifest.json");
    if (!mp || tf_write_file(mp, r.body, r.body_n)) rc = on_storage(tf__fail(TF_ERR_STORAGE_FAILED, "cannot write manifest.json in %s", o.dest));
    free(mp);
    if ((!rc || rc == TF__ERR_NOT_NOW) && o.progress) o.progress(o.user, pl.sh.total, pl.sh.total);
    if (rc == TF__ERR_NOT_NOW) tf__fail(TF__ERR_NOT_NOW, "the files are here; their install waits for the take that reads them to end");
  }
  tf_json_free(m);
  tf_http_response_free(&r);
  tf__ep_free(own_ep);
  tf_cond_destroy(&pl.sh.cv);
  tf_mutex_destroy(&pl.sh.lock);
  return rc;
}
