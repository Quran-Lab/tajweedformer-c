/* The model files of a Client: which build Quran Lab's signed config names for this app, where it lives on disk,
 * fetching it (resumable), and what is on disk when there is no network.
 *
 *   <storage>/models/<build>/        one folder per build (the build id: 40 hex), as the downloader fills it
 *   <storage>/models/current.<key tag>.json  4.1.1 (section 50): the build in use of one key, {"build","version","repo",
 *                                    "folder","id"}. A first install's build once fetched completely; from 4.1.0 a new
 *                                    build's only once its trial passed. One per key: a storage folder may serve two keys
 *                                    (a debug build's development key and a release build's production key), and a Client
 *                                    opens only its own key's. models/current.json, written before 4.1.1, is moved at the
 *                                    first read to the record of the key that owned the stored state (tf_client.c)
 *   <storage>/models/failed.json     4.1.0: the failed-build record (UPDATE_41.md 44.4): not fetched or tried again while
 *                                    the config names it
 *   <storage>/models/trial.json      4.1.0: the trial's sentinel, the build's deaths with it set, a trial that passed
 *   <storage>/models/trial_hold.json 4.1.0: {"build","until"}, 44.6 item 2's hold
 *
 * SPEC 2a: the server picks the build for this SDK (the config's "recommended": repo, folder, revision = the
 * build, version); the SDK downloads by the build and reports the version. A pin is a version sent with the config
 * request. SPEC 13.4: a first run without a network is TF_ERR_NEEDS_CONNECTION, not a timeout; with a model on
 * disk the SDK starts offline on it, while the Core holds a valid lease for it (18.4.7).
 *
 * SDK 4.0: between the manifest and the files, the lease (tf_lease.c); each container goes from its CDN form to its
 * device form through the Core (qlc_install). The 4.0 config (the API server's, PROTECTED_MODEL.md 18.4.5)
 * names each build's key id (recommended.key_id: the build's encryption.key_id) and no base URL: a recommended
 * build without a key id is not one for 4.0, the signed manifest must name the config's key id before a lease is
 * asked for it, and the files come from the model folder the lease answer names (a `base` in the config, which only
 * a config for SDK 2.x and 3.x carries, is never read). The recited index (17.5) is fetched with the model while the
 * analytics are on and flags.recited is not false: the Core refuses to install, beside an open model, a file of that
 * model's own build that it reads (qlcore.h qlc_install), so it cannot come later, after a session, as 17.1
 * describes. Another build installs beside an open model: every Core call that reads a build's files sets the
 * platform's folder to that build first.
 *
 * 4.1.0, section 44 (UPDATE_41.md): an update never stops a working install. A new build downloads beside the build in use
 * with no lease and no Core call (an owed download of kind update, asked by sdk); its trial (its lease, its install or its
 * open from the device forms, one warm chunk, the close) runs in a window between takes in the background, or as the first
 * step of the app's next open when its lease is held or kept valid (no request there); the switch is current.json written
 * and confirmed at the app's next open, and only then is the old build pruned. The build in use's kept lease goes back with
 * no request after every window that had another build's lease accepted. A trial fails only for the build's own files after
 * a fresh install, or its second death with the sentinel set (tf_update.c); everything else is not now. */
#ifndef _CRT_SECURE_NO_WARNINGS
#define _CRT_SECURE_NO_WARNINGS
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "tf_internal.h"

typedef struct {
  char build[41], version[24], repo[128], folder[64], id[40], key_id[33];
} Pick;

static char *models_dir(TfClient *c) { return tf_path_join(tf__client_dir(c), "models"); }

/* 4.1.1, section 50.2 item 3: this key's current-build record. A record from before 4.1.1 (current.json, naming no key) is
 * the record of the key that owned the stored state (tf__client_legacy_owner): it becomes that key's at the first read, by
 * whichever key reads first (a later read moves nothing: that key's own record is there, and the old one goes) */
static void cur_name(const char *tag, char out[80]) { snprintf(out, 80, "current.%s.json", tag); }
static char *cur_path(TfClient *c) {
  char *dir = models_dir(c), name[80];
  if (!dir) return NULL;
  char *legacy = tf_path_join(dir, "current.json");
  if (legacy && tf_file_exists(legacy)) {
    cur_name(tf__client_legacy_owner(c), name);
    char *to = tf_path_join(dir, name);
    if (to && tf_file_exists(to)) remove(legacy);
    else if (to) rename(legacy, to);
    free(to);
  }
  free(legacy);
  cur_name(tf__client_key_tag(c), name);
  char *p = tf_path_join(dir, name);
  free(dir);
  return p;
}
/* section 50.2 item 4: whether a name in models/ is a key's current-build record (or one from before 4.1.1) */
static int is_cur_record(const char *n) {
  const size_t ln = strlen(n);
  return !strcmp(n, "current.json") || (ln > 13 && !strncmp(n, "current.", 8) && !strcmp(n + ln - 5, ".json"));
}

static int is_build(const char *s) {
  if (!s || strlen(s) != 40) return 0;
  for (const char *p = s; *p; ++p)
    if (!((*p >= '0' && *p <= '9') || (*p >= 'a' && *p <= 'f'))) return 0;
  return 1;
}
/* a repo or folder as it goes into a URL: letters, digits, '.', '_', '-', '/' ; no "..", no leading '/' */
static int url_part(const char *s, size_t max) {
  if (!s || !*s || strlen(s) >= max || s[0] == '/' || strstr(s, "..")) return 0;
  for (const char *p = s; *p; ++p)
    if (!((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') || (*p >= '0' && *p <= '9') || strchr("._-/", *p))) return 0;
  return 1;
}

/* a key id as the config and the manifest name it: 32 lowercase hex */
static int is_key_id(const char *s) { return s && strlen(s) == 32 && strspn(s, "0123456789abcdef") == 32; }

/* the config's choice: "recommended": {"model": repo, "model_id", "folder", "revision": build, "version", "key_id"}.
 * 0, or -1 when the config in force names no build this SDK can run (none, or one without a key id: SDK 4.0 runs
 * encrypted builds only, and the server offers it no other). */
static int pick_from_config(TfClient *c, Pick *p) {
  memset(p, 0, sizeof *p);
  const char *cfg = tf__client_config_json(c);
  TfJson *j = cfg ? tf_json_parse(cfg, strlen(cfg), NULL) : NULL;
  const TfJson *r = tf_json_get(j, "recommended");
  const char *repo = tf_json_str(tf_json_get(r, "model")), *folder = tf_json_str(tf_json_get(r, "folder"));
  const char *build = tf_json_str(tf_json_get(r, "revision")), *version = tf_json_str(tf_json_get(r, "version"));
  const char *id = tf_json_str(tf_json_get(r, "model_id")), *kid = tf_json_str(tf_json_get(r, "key_id"));
  int ok = r && is_build(build) && tf__is_model_version(version) && url_part(repo, sizeof p->repo) && url_part(folder, sizeof p->folder) &&
           is_key_id(kid);
  if (ok) {
    snprintf(p->build, sizeof p->build, "%s", build);
    snprintf(p->version, sizeof p->version, "%s", version);
    snprintf(p->repo, sizeof p->repo, "%s", repo);
    snprintf(p->folder, sizeof p->folder, "%s", folder);
    snprintf(p->id, sizeof p->id, "%s", id ? id : "");
    snprintf(p->key_id, sizeof p->key_id, "%s", kid);
  }
  tf_json_free(j);
  return ok ? 0 : -1;
}

/* the build last fetched completely (current.json), when its folder still holds a manifest */
static int pick_from_disk(TfClient *c, Pick *p) {
  memset(p, 0, sizeof *p);
  char *dir = models_dir(c), *cur = dir ? cur_path(c) : NULL, *text = NULL;
  size_t n = 0;
  TfJson *j = cur && !tf_read_file(cur, &text, &n) ? tf_json_parse(text, n, NULL) : NULL;
  free(text);
  free(cur);
  const char *build = tf_json_str(tf_json_get(j, "build")), *version = tf_json_str(tf_json_get(j, "version"));
  const char *repo = tf_json_str(tf_json_get(j, "repo")), *folder = tf_json_str(tf_json_get(j, "folder"));
  int ok = is_build(build) && tf__is_model_version(version) && url_part(repo, sizeof p->repo) && url_part(folder, sizeof p->folder);
  if (ok) {
    snprintf(p->build, sizeof p->build, "%s", build);
    snprintf(p->version, sizeof p->version, "%s", version);
    snprintf(p->repo, sizeof p->repo, "%s", repo);
    snprintf(p->folder, sizeof p->folder, "%s", folder);
    snprintf(p->id, sizeof p->id, "%s", tf_json_str(tf_json_get(j, "id")) ? tf_json_str(tf_json_get(j, "id")) : "");
    char *bd = tf_path_join(dir, p->build), *mf = bd ? tf_path_join(bd, "manifest.json") : NULL;
    ok = mf && tf_file_exists(mf);
    free(mf);
    free(bd);
  }
  tf_json_free(j);
  free(dir);
  return ok ? 0 : -1;
}

/* 24.1 storage evicted: current.json names an installed build whose folder lost its manifest (the system or a cleaner
 * removed the files); it is downloaded again. Reported as a silent failure. */
static void check_evicted(TfClient *c) {
  char *dir = models_dir(c), *cur = dir ? cur_path(c) : NULL, *text = NULL;
  size_t n = 0;
  TfJson *j = cur && !tf_read_file(cur, &text, &n) ? tf_json_parse(text, n, NULL) : NULL;
  const char *build = tf_json_str(tf_json_get(j, "build"));
  if (is_build(build)) {
    char *bd = tf_path_join(dir, build), *mf = bd ? tf_path_join(bd, "manifest.json") : NULL;
    if (mf && !tf_file_exists(mf)) tf__rep_silent("storage", "evicted", 0, NULL, NULL);
    free(mf);
    free(bd);
  }
  tf_json_free(j);
  free(text);
  free(cur);
  free(dir);
}
/* 24.4: part of a build is in its folder (bytes an earlier download left), beside the folder's version marker */
static int partly_here(const char *build_dir) {
  char *mk = tf_path_join(build_dir, "version");
  long long marker = 0;
  char *text = NULL;
  size_t n = 0;
  if (mk && !tf_read_file(mk, &text, &n)) marker = (long long)n;
  free(text);
  free(mk);
  return tf__dir_bytes(build_dir) > marker;
}

/* 4.1.0: 0 once current.json names the build on disk (written whole and synced, then read back), -1 when not: a store
 * that cannot write it keeps the build it named, and nothing is pruned for the new one */
int tf__store_current_cut_test;
static int write_current(TfClient *c, const Pick *p) {
  TfBuf b;
  tf_buf_init(&b);
  tf_buf_puts(&b, "{\"build\":");
  tf_buf_json_str(&b, p->build);
  tf_buf_puts(&b, ",\"version\":");
  tf_buf_json_str(&b, p->version);
  tf_buf_puts(&b, ",\"repo\":");
  tf_buf_json_str(&b, p->repo);
  tf_buf_puts(&b, ",\"folder\":");
  tf_buf_json_str(&b, p->folder);
  tf_buf_puts(&b, ",\"id\":");
  tf_buf_json_str(&b, p->id);
  tf_buf_puts(&b, "}");
  char *dir = models_dir(c), *cur = dir ? cur_path(c) : NULL, *back = NULL;
  size_t bn = 0;
  /* tests: tf__store_current_cut_test, as a process killed between the temporary file and the rename */
  const int ok = cur && b.p && !b.oom && !tf__store_current_cut_test && !tf_write_file_sync(cur, b.p, b.n) && !tf_read_file(cur, &back, &bn) &&
                 bn == b.n && !memcmp(back, b.p, bn);
  free(back);
  free(cur);
  free(dir);
  tf_buf_free(&b);
  return ok ? 0 : -1;
}

/* ------------------------------------------------------------------ 4.1.0, section 44 (UPDATE_41.md): the update's records
 *   models/failed.json      the failed-build record (44.4 Failed item 3): {"build","model","stage","code","day","reported"}
 *                           (reported: when its issue was queued, 0 never). The build is neither downloaded nor tried again
 *                           until the config names another; it never blocks a first install
 *   models/trial.json       {"build","stage","deaths","passed"}: the sentinel (stage open or warm from just before the
 *                           trial's native open to after its close, "" else), the build's deaths with it set, and a trial
 *                           that passed (the switch is the app's next open's). Written whole and synced
 *   models/trial_hold.json  {"build","until"}: 44.6 item 2's hold, read back as 28.11 item 3 reads one */
static char *mfile(TfClient *c, const char *name) {
  char *dir = models_dir(c), *p = dir ? tf_path_join(dir, name) : NULL;
  free(dir);
  return p;
}
static TfJson *mread(TfClient *c, const char *name) {
  char *p = mfile(c, name), *text = NULL;
  size_t n = 0;
  TfJson *j = p && !tf_read_file(p, &text, &n) ? tf_json_parse(text, n, NULL) : NULL;
  free(text);
  free(p);
  return j;
}
static int mwrite(TfClient *c, const char *name, const char *text, size_t n, int sync) {
  char *dir = models_dir(c), *p = mfile(c, name);
  const int rc = dir && p && text && !tf_mkdirs(dir) ? (sync ? tf_write_file_sync(p, text, n) : tf_write_file(p, text, n)) : -1;
  free(p);
  free(dir);
  return rc;
}
static void mremove(TfClient *c, const char *name) {
  char *p = mfile(c, name);
  if (p) remove(p);
  free(p);
}
static long long now_unix(void) { return tf__now_override ? tf__now_override : (long long)time(NULL); }

int tf__store_failed(TfClient *c, char build[41]) {
  build[0] = 0;
  TfJson *j = mread(c, "failed.json");
  const char *b = tf_json_str(tf_json_get(j, "build"));
  const int ok = is_build(b);
  if (ok) snprintf(build, 41, "%s", b);
  tf_json_free(j);
  return ok;
}
/* when the failed build's issue was queued (0: not yet, or the record names another build) */
static long long failed_reported(TfClient *c, const char *build) {
  TfJson *j = mread(c, "failed.json");
  const char *b = tf_json_str(tf_json_get(j, "build"));
  const TfJson *r = tf_json_get(j, "reported");
  const long long at = b && !strcmp(b, build) && r && r->type == TJ_NUM ? (long long)r->num : 0;
  tf_json_free(j);
  return at;
}
static void failed_write(TfClient *c, const char *build, const char *model, const char *stage, const char *code, long long reported) {
  char day[11];
  time_t t = (time_t)now_unix();
  struct tm g;
#ifdef _WIN32
  gmtime_s(&g, &t);
#else
  gmtime_r(&t, &g);
#endif
  strftime(day, sizeof day, "%Y-%m-%d", &g);
  TfBuf b;
  tf_buf_init(&b);
  tf_buf_puts(&b, "{\"build\":");
  tf_buf_json_str(&b, build);
  tf_buf_puts(&b, ",\"model\":");
  tf_buf_json_str(&b, model ? model : "");
  tf_buf_puts(&b, ",\"stage\":");
  tf_buf_json_str(&b, stage);
  tf_buf_puts(&b, ",\"code\":");
  tf_buf_json_str(&b, code);
  tf_buf_printf(&b, ",\"day\":\"%s\",\"reported\":%lld}\n", day, reported);
  if (b.p && !b.oom) mwrite(c, "failed.json", b.p, b.n, 1);
  tf_buf_free(&b);
}

typedef struct {
  char build[41], stage[8];
  int deaths, passed;
} TrialRec;
static int trial_read(TfClient *c, TrialRec *t) {
  memset(t, 0, sizeof *t);
  TfJson *j = mread(c, "trial.json");
  const char *b = tf_json_str(tf_json_get(j, "build")), *s = tf_json_str(tf_json_get(j, "stage"));
  const TfJson *d = tf_json_get(j, "deaths"), *p = tf_json_get(j, "passed");
  const int ok = is_build(b);
  if (ok) {
    snprintf(t->build, sizeof t->build, "%s", b);
    if (s && (!strcmp(s, "open") || !strcmp(s, "warm"))) snprintf(t->stage, sizeof t->stage, "%s", s);
    t->deaths = d && d->type == TJ_NUM && d->num > 0 && d->num < 100 ? (int)d->num : 0;
    t->passed = p && p->type == TJ_BOOL && p->boolean;
  }
  tf_json_free(j);
  return ok ? 0 : -1;
}
static int trial_write(TfClient *c, const TrialRec *t) {
  char text[160];
  const int n = snprintf(text, sizeof text, "{\"build\":\"%s\",\"stage\":\"%s\",\"deaths\":%d,\"passed\":%s}\n", t->build, t->stage, t->deaths,
                         t->passed ? "true" : "false");
  return mwrite(c, "trial.json", text, (size_t)n, 1);
}
static void trial_forget(TfClient *c) { mremove(c, "trial.json"); }

static int trial_held(TfClient *c, const char *build) {
  TfJson *j = mread(c, "trial_hold.json");
  const char *b = tf_json_str(tf_json_get(j, "build"));
  const TfJson *u = tf_json_get(j, "until");
  const long long now = now_unix();
  /* 28.11 item 3: a hold whose end is more than TF_TRIAL_HOLD_S ahead (a clock that moved back) ends now */
  const int held = b && build && !strcmp(b, build) && u && u->type == TJ_NUM && now < (long long)u->num && (long long)u->num - now <= TF_TRIAL_HOLD_S;
  tf_json_free(j);
  return held;
}
static void trial_hold(TfClient *c, const char *build, long long s) {
  char text[120];
  const int n = snprintf(text, sizeof text, "{\"build\":\"%.40s\",\"until\":%lld}\n", build, now_unix() + s);
  mwrite(c, "trial_hold.json", text, (size_t)n, 1);
}
static void hold_clear(TfClient *c) { mremove(c, "trial_hold.json"); }

/* 44.1: a fresh install, device forms the trial's own install step made: in this process (the folder's host), until the
 * trial ends (a trial's install and its open may fall in two windows) */
static void fresh_set(TfClient *c, const char *build, int on) { tf__pm_fresh(tf__pm_if_made(c), build, on); }
static int fresh_is(TfClient *c, const char *build) { return tf__pm_fresh_is(tf__pm_if_made(c), build); }
/* 4.1.0: a Model of a build other than `build` is open on the folder's Core (an owed download of the build in use waits) */
static int other_build_open(TfClient *c, const char *build) {
  TfPm *hp = tf__pm_existing(c);
  return hp && tf__pm_live_other(hp, build);
}

/* ------------------------------------------------------------------ the install record (SPEC 15.2)
 * models/<build>.install: "<state> <mac>\n", state `downloading` or `installed`, mac = HMAC-SHA256(device key,
 * "quranlab-model-install 1\n" + build + "\n" + state + "\n") in hex. Written before the first byte of a build
 * is asked for and again when every file is verified. A build folder without a valid record is not this
 * Client's: it is never opened, nothing of it is reused, it is deleted and the build is downloaded. */
static void hmac_sha256(const uint8_t key[32], const void *msg, size_t n, uint8_t out[32]) {
  uint8_t pad[64], inner[32];
  TfSha256 s;
  for (int i = 0; i < 64; ++i) pad[i] = (uint8_t)((i < 32 ? key[i] : 0) ^ 0x36);
  tf_sha256_init(&s);
  tf_sha256_update(&s, pad, 64);
  tf_sha256_update(&s, msg, n);
  tf_sha256_final(&s, inner);
  for (int i = 0; i < 64; ++i) pad[i] = (uint8_t)((i < 32 ? key[i] : 0) ^ 0x5c);
  tf_sha256_init(&s);
  tf_sha256_update(&s, pad, 64);
  tf_sha256_update(&s, inner, 32);
  tf_sha256_final(&s, out);
}
static char *rec_path(TfClient *c, const char *build) {
  char name[64], *dir = models_dir(c);
  snprintf(name, sizeof name, "%s.install", build);
  char *p = dir ? tf_path_join(dir, name) : NULL;
  free(dir);
  return p;
}
/* the record's mac for this build and state: 0 with hex; 1 no device key (and create is 0); -1 the key store failed */
static int rec_mac(TfClient *c, int create, const char *build, const char *state, char hex[65]) {
  uint8_t key[32], mac[32];
  const int rc = tf__install_key(tf__client_dir(c), create, key);
  if (rc) return rc;
  char msg[160];
  const int n = snprintf(msg, sizeof msg, "quranlab-model-install 1\n%s\n%s\n", build, state);
  hmac_sha256(key, msg, (size_t)n, mac);
  memset(key, 0, sizeof key);
  tf_hex_encode(mac, 32, hex);
  return 0;
}
enum { REC_NONE = 0, REC_DOWNLOADING = 1, REC_INSTALLED = 2 };
/* REC_INSTALLED, REC_DOWNLOADING, REC_NONE (no record, or not a valid one), or -1 when the key store failed */
static int rec_state(TfClient *c, const char *build) {
  char *p = rec_path(c, build), *text = NULL;
  size_t n = 0;
  const int have = p && tf_file_exists(p) && !tf_read_file(p, &text, &n);
  free(p);
  if (!have) return REC_NONE;
  char state[16] = "", mac[80] = "", want[65];
  int st = REC_NONE;
  if (n < 120 && sscanf(text, "%15s %79s", state, mac) == 2 && (!strcmp(state, "installed") || !strcmp(state, "downloading"))) {
    const int rc = rec_mac(c, 0, build, state, want);
    if (rc < 0) st = -1;
    else if (rc == 0 && !strcmp(mac, want)) st = !strcmp(state, "installed") ? REC_INSTALLED : REC_DOWNLOADING;
  }
  free(text);
  return st;
}
static int rec_write(TfClient *c, const char *build, const char *state) {
  char hex[65], line[120];
  if (rec_mac(c, 1, build, state, hex)) return -1;
  const int n = snprintf(line, sizeof line, "%s %s\n", state, hex);
  char *dir = models_dir(c), *p = rec_path(c, build);
  int rc = dir && p && !tf_mkdirs(dir) ? tf_write_file(p, line, (size_t)n) : -1;
  free(p);
  free(dir);
  return rc;
}
/* ------------------------------------------------------------------ 4.0.5 (CONTINUITY_40.md 38.3): the owed record
 * models/<build>.owed, beside the build's install record (which says downloading): what an owed download needs to go on
 * without asking the server first. The repo, the folder, the version, the context, the kind (first_install for C's
 * downloads of the CPU set), who asked (app), and the signed manifest's text, already verified (it is verified again,
 * never fetched again). No identifier, no URL with a key, no token. Written when the manifest is accepted (before the
 * lease and every file); removed only when the download ends ready, when the app removes the model files, or when a
 * refusal stops the model (those remove the whole models folder). Everything else keeps it. */
/* the owed record of a download: <build>.owed for the CPU set (first_install), <build>.context.<context>.owed for another
 * context's files, <build>.reference.owed for the reference data, <build>.update.owed for a new build's download (4.1.0,
 * 44.2 item 1: asked by sdk, with the folder its files come from; never resumed as an app's download: section 44's rules) */
static int owed_name_ok(const char *s) {
  if (!s || !*s || strlen(s) > 32) return 0;
  for (const char *q = s; *q; ++q)
    if (!((*q >= 'a' && *q <= 'z') || (*q >= 'A' && *q <= 'Z') || (*q >= '0' && *q <= '9') || *q == '_' || *q == '-')) return 0;
  return 1;
}
static char *owed_path_k(TfClient *c, const char *build, const char *kind, const char *name) {
  char file[128], *dir = models_dir(c);
  if (!kind || !strcmp(kind, "first_install")) snprintf(file, sizeof file, "%s.owed", build);
  else if (!strcmp(kind, "context") && owed_name_ok(name)) snprintf(file, sizeof file, "%s.context.%s.owed", build, name);
  else if (!strcmp(kind, "reference")) snprintf(file, sizeof file, "%s.reference.owed", build);
  else if (!strcmp(kind, "update")) snprintf(file, sizeof file, "%s.update.owed", build);
  else file[0] = 0;
  char *p = dir && file[0] ? tf_path_join(dir, file) : NULL;
  free(dir);
  return p;
}
static void owed_write(TfClient *c, const char *build, const char *kind, const char *repo, const char *folder, const char *version,
                       const char *context, const char *role, const char *manifest, size_t n) {
  TfBuf b;
  tf_buf_init(&b);
  const int upd = kind && !strcmp(kind, "update");
  tf_buf_printf(&b, "{\"v\":1,\"kind\":\"%s\",\"by\":\"%s\",\"build\":", kind ? kind : "first_install", upd ? "sdk" : "app");
  tf_buf_json_str(&b, build);
  tf_buf_puts(&b, ",\"repo\":");
  tf_buf_json_str(&b, repo ? repo : "");
  tf_buf_puts(&b, ",\"folder\":");
  tf_buf_json_str(&b, folder ? folder : "");
  tf_buf_puts(&b, ",\"version\":");
  tf_buf_json_str(&b, version ? version : "");
  tf_buf_puts(&b, ",\"context\":");
  tf_buf_json_str(&b, context ? context : "");
  tf_buf_puts(&b, ",\"role\":");
  tf_buf_json_str(&b, role && !upd ? role : "");
  if (upd) {
    tf_buf_puts(&b, ",\"base\":"); /* 44.2 item 1, 38.6: the folder the files come from, until a lease names it */
    tf_buf_json_str(&b, role ? role : "");
  }
  tf_buf_puts(&b, ",\"manifest\":");
  char *mt = (char *)malloc(n + 1);
  if (mt) {
    memcpy(mt, manifest, n);
    mt[n] = 0;
    tf_buf_json_str(&b, mt);
    free(mt);
  } else {
    tf_buf_puts(&b, "\"\"");
  }
  tf_buf_puts(&b, "}\n");
  char *p = owed_path_k(c, build, kind, kind && !strcmp(kind, "context") ? context : upd ? NULL : role);
  if (p && b.p && !b.oom) tf_write_file(p, b.p, b.n);
  free(p);
  tf_buf_free(&b);
}
static void owed_remove_k(TfClient *c, const char *build, const char *kind, const char *name) {
  char *p = owed_path_k(c, build, kind, name);
  if (p) remove(p);
  free(p);
}
static void owed_remove(TfClient *c, const char *build) { owed_remove_k(c, build, NULL, NULL); }
/* every owed record of a build (its folder goes) */
static void owed_remove_all(TfClient *c, const char *build) {
  char *dir = models_dir(c);
  char (*names)[256] = (char (*)[256])malloc(64 * 256);
  const int n = dir && names ? tf__list_dir(dir, names, 64) : 0;
  for (int i = 0; i < n; ++i) {
    const size_t ln = strlen(names[i]);
    if (ln > 45 && !strncmp(names[i], build, 40) && names[i][40] == '.' && !strcmp(names[i] + ln - 5, ".owed")) {
      char *p = tf_path_join(dir, names[i]);
      if (p) remove(p);
      free(p);
    }
  }
  owed_remove(c, build);
  free(names);
  free(dir);
}
/* a build folder that is not this Client's download: the folder and whatever record it has go */
static void rec_discard(TfClient *c, const char *build) {
  char *dir = models_dir(c), *bd = dir ? tf_path_join(dir, build) : NULL, *p = rec_path(c, build);
  owed_remove_all(c, build);
  if (bd) tf__remove_tree(bd);
  if (p) remove(p);
  free(p);
  free(bd);
  free(dir);
}
static int rec_failed(void) {
  return tf__fail(TF_ERR_STORAGE_FAILED, "the device key of the model's install record cannot be read; nothing was opened, deleted or downloaded");
}

/* why the server would not talk to this app, as a catalogue error (0 when it did not refuse) */
static int stop_error(TfClient *c) {
  const char *code = tf__client_stop_code(c);
  if (!tf__client_stopped(c) || !*code) return 0;
  if (!strcmp(code, "invalid_key") || !strcmp(code, "unauthorized")) return tf__fail(TF_ERR_INVALID_KEY, NULL);
  if (!strcmp(code, "sdk_too_old")) return tf__fail_sdk_too_old(tf__client_stop_detail(c));
  return tf__fail_rejected(code, tf__client_app(c));
}

/* the folder of a build, and the open options that go with it */
static void fill_open(TfClient *c, const Pick *p, char *out_dir, size_t n, TfModelOpen *open, char keep[4][256]) {
  char *dir = models_dir(c), *bd = dir ? tf_path_join(dir, p->build) : NULL;
  snprintf(out_dir, n, "%s", bd ? bd : "");
  free(bd);
  free(dir);
  if (!open) return;
  snprintf(keep[0], 256, "%s", p->version);
  snprintf(keep[1], 256, "%s", p->build);
  snprintf(keep[2], 256, "%s", p->repo);
  snprintf(keep[3], 256, "%s", p->folder);
  open->client = c;
  open->trusted_key_hex = tf__client_model_key(c);
  open->want_version = keep[0];
  open->want_build = keep[1];
  open->repo = keep[2];
  open->folder_path = keep[3];
}

static _Thread_local char g_keep[4][256]; /* the strings a TfModelOpen filled here points at, until the next call */

/* SDK 4.0: the hooks of a download (tf_download.c): the lease after the manifest, the Core's install per container */
typedef struct {
  TfClient *c;
  const char *dest, *build;
  const char *key_id; /* the config's key id for the build (NULL: a build already on the device, checked then) */
  /* 4.0.5 (38.3): what the owed record keeps (NULL repo: none is written); kind NULL is first_install (the CPU set),
   * else context or reference, with the role of an only_role download */
  const char *repo, *folder, *version, *context, *kind, *role;
} Hook;
static int hook_lease(void *user, const char *manifest, size_t n, const TfJson *m, char *base, size_t base_cap) {
  Hook *h = (Hook *)user;
  /* 38.3: the owed record, with the manifest just accepted, before the lease and every file */
  if (h->repo) owed_write(h->c, h->build, h->kind, h->repo, h->folder, h->version, h->context, h->role, manifest, n);
  /* the build's key id is the one the signed config names beside it (18.4.5): the manifest's hash proves the build,
   * and this keeps a config and a manifest of different key ids from reaching the lease route */
  const char *kid = tf_json_str(tf_json_get(tf_json_get(m, "encryption"), "key_id"));
  if (h->key_id && (!kid || strcmp(kid, h->key_id)))
    return tf__fail(TF_ERR_MODEL_INVALID, "the manifest names key id %s, the signed config named %s", kid ? kid : "none", h->key_id);
  TfPm *p = tf__pm(h->c);
  if (!p) return tf__error_code();
  tf__plat_set_build(tf__pm_plat(p), h->dest);
  const int rc = tf__pm_lease(h->c, p, manifest, n, m, h->build);
  if (!rc) tf__pm_base(p, h->build, base, base_cap); /* where the files are; none: no file is downloaded */
  return rc;
}
/* 4.1.0 (44.2 item 1): a new build's download asks no lease and installs nothing; its owed record (kind update, asked by
 * sdk) is written with the manifest just accepted and the folder its files come from, before every file */
typedef struct {
  TfClient *c;
  const char *build, *repo, *folder, *version, *context;
  char base[600];
} UpdHook;
static void hook_owed(void *user, const char *manifest, size_t n) {
  UpdHook *h = (UpdHook *)user;
  owed_write(h->c, h->build, "update", h->repo, h->folder, h->version, h->context, h->base, manifest, n);
}
static int hook_install(void *user, const char *decoded_path, const char *manifest, size_t n) {
  Hook *h = (Hook *)user;
  TfPm *p = tf__pm(h->c);
  return p ? tf__pm_install(p, h->dest, manifest, n, decoded_path) : tf__error_code();
}
static int want_recited(TfClient *c) { return tf__client_telemetry_on(c) && tf__client_flag(c, "recited", 1); }

/* 4.1.0 (44.2): the build in use opens while a new build is named (its download, its trial and the switch are the update's
 * own work: tf__store_update, tf__store_update_open). When the Core does not hold its valid lease, its kept lease goes back
 * with no request (44.5 item 4: when the Core holds it, nothing is put back) */
static int use_disk(TfClient *c, const Pick *disk, char *out_dir, size_t n, TfModelOpen *open) {
  TfPm *hp = tf__pm_if_made(c);
  /* 44.3: never under a trial's open, warm chunk and close (local work, the slot goes at its close): its lease stays the
   * Core's until then. A trial still in them past the open's wait: nothing is restored and this open fails (not now), as
   * the open's own wait for the slot does (tf_model.c slot_take) */
  if (tf__pm_trial_wait(hp, tf__trial_wait_s)) return tf__fail(TF_ERR_SESSION_OPEN, "a new build's trial of this storage folder is still running");
  tf__pm_lease_restore(hp, disk->build);
  tf__clear_error();
  fill_open(c, disk, out_dir, n, open, g_keep);
  tf__rep_model(disk->version, disk->build);
  return 0;
}
static void update_start(TfClient *c);

int tf__store_fetch(TfClient *c, const TfFetch *f, char *out_dir, size_t n, TfModelOpen *open) {
  tf__clear_error();
  TfFetch none;
  memset(&none, 0, sizeof none);
  if (!f) f = &none;
  if (f->version && !tf__is_model_version(f->version)) return tf__fail(TF_ERR_INVALID_ARGUMENT, "%s is not a model version (x.y.z)", f->version);
  /* the signed config, asked with the pin: a conditional request when this client holds one for that pin */
  tf__client_set_pin(c, f->version);
  const int net = tf__client_refresh_config(c);
  const int offline = net == TF__ERR_NETWORK;
  /* SPEC 15.3: the server has refused the key or the app (now, or in an earlier launch with no accepting answer
   * since): no model runs, also not one a real download left on this device */
  if (net == 0) tf__client_gate_retry(c);
  /* a refusal removes the models: here for a refusal an earlier launch remembered, and for a
   * removal that is still owed after the key was accepted again (a Model was open, or the removal failed) */
  tf__client_purge_models(c);
  if (*tf__client_gate(c)) {
    tf__cause("config", "refused", 0, NULL, tf__client_gate(c)); /* the refusal remembered on the device */
    return tf__fail_gate(c);
  }
  update_start(c); /* 44.4 Failed item 1, 44.5 item 2: a start's work, before any other of the update and any open */
  Pick p, disk;
  const int have_cfg = pick_from_config(c, &p) == 0;
  int have_disk = pick_from_disk(c, &disk) == 0;
  if (!have_disk) check_evicted(c);
  /* SPEC 15.2: the build current.json names counts only with this Client's own record that it was installed */
  if (have_disk) {
    const int st = rec_state(c, disk.build);
    if (st < 0) return rec_failed();
    if (st == REC_NONE) {
      rec_discard(c, disk.build);
      char *cur = cur_path(c);
      if (cur) remove(cur);
      free(cur);
    }
    if (st != REC_INSTALLED) have_disk = 0;
  }
  if (!have_cfg) {
    /* no config in force (no network, or the server refused): what is on disk still runs */
    const int refused = stop_error(c);
    if (have_disk) {
      tf__clear_error();
      fill_open(c, &disk, out_dir, n, open, g_keep);
      tf__rep_model(disk.version, disk.build);
      return 0;
    }
    if (refused) return refused;
    if (offline) return tf__fail(TF_ERR_NEEDS_CONNECTION, NULL);
    /* a config is in force and recommends nothing: Quran Lab has no build for this SDK version yet (the config
     * is asked again at every call and every minute of use; nothing is retried in a loop here) */
    if (tf__client_config_json(c)) return tf__fail(TF_ERR_MODEL_UNAVAILABLE, NULL);
    return tf__fail(TF_ERR_DOWNLOAD_FAILED, "the signed config could not be fetched");
  }
  /* 4.1.0 (44.2 item 4): a failed-build record never blocks a first install, and a config that names another build ends it */
  {
    char failed[41];
    if (tf__store_failed(c, failed) && (strcmp(failed, p.build) || !have_disk)) mremove(c, "failed.json");
  }
  /* 4.1.0 (44.2 item 1, 44.3): a new build beside a build in use is never fetched, leased or installed here: the build in
   * use opens (a prefetch then runs the update's work, tf__store_update) */
  if (have_disk && strcmp(disk.build, p.build)) return use_disk(c, &disk, out_dir, n, open);
  tf__clear_error();
  fill_open(c, &p, out_dir, n, open, g_keep);
  tf__rep_model(p.version, p.build); /* the model a report names (24.2 revision and build) */
  /* the build the config names: a folder of it without a record of this Client is deleted before anything is
   * asked of the server, so no file of it is reused or resumed */
  const int pst = rec_state(c, p.build);
  if (pst < 0) return rec_failed();
  if (pst == REC_NONE) rec_discard(c, p.build);
  char *mf = tf_path_join(out_dir, "manifest.json");
  const int on_disk = mf && tf_file_exists(mf);
  free(mf);
  /* here = fetched completely once (current.json is written after a whole download): a folder with a manifest
   * and half the weights is not a model */
  const int complete = on_disk && have_disk && !strcmp(disk.build, p.build);
  /* without a network: the build the config names when it is here, else the build that is; a first run is
   * TF_ERR_NEEDS_CONNECTION, not a timeout (SPEC 13.4) */
  if (offline) {
    if (complete) return 0;
    if (have_disk) {
      fill_open(c, &disk, out_dir, n, open, g_keep);
      tf__rep_model(disk.version, disk.build);
      return 0;
    }
    /* 24.4: needs_connection only when nothing of the build is here; part of it is a download that stopped. The
     * cause is the config's request that got no answer (the last request of this thread) */
    tf__cause_transport("config", 0);
    if (partly_here(out_dir)) return tf__fail(TF_ERR_DOWNLOAD_FAILED, "no connection, and the download of this build is not complete");
    return tf__fail(TF_ERR_NEEDS_CONNECTION, NULL);
  }
  /* 4.0.2 (NO_WAIT_40.md 33.1): the download goes out on whatever network there is; nothing waits for Wi-Fi */
  /* which context's files: the caller's, else the config's inference.context, else c16_l64 (the default of every
   * build so far; a build with another default gets it on first use, as any other context) */
  char cfg_ctx[32] = "";
  const char *ctx = f->context ? f->context : tf__client_inference_context(c, cfg_ctx, sizeof cfg_ctx);
  TfDownload d = tf__download_defaults();
  char hint[512] = ""; /* 4.0.1 (28.4): the manifest from the folder of the lease held for this build, if any */
  d.base_hint = tf__pm_base(tf__pm_existing(c), p.build, hint, sizeof hint) ? hint : NULL;
  d.key = tf__client_key(c);
  d.repo = p.repo;
  d.revision = p.build;
  d.folder = p.folder;
  d.dest = out_dir;
  d.contexts = ctx ? ctx : "c16_l64";
  d.trusted_key_hex = tf__client_model_key(c);
  d.want_version = p.version;
  d.check_build = 1;
  d.progress = f->on_progress;
  d.user = f->user;
  /* the folder says which version it is being filled with, for the storage report while the manifest is not here */
  if (!on_disk && !tf_mkdirs(out_dir)) {
    char *mk = tf_path_join(out_dir, "version");
    if (mk) tf_write_file(mk, p.version, strlen(p.version));
    free(mk);
  }
  long long fetched = 0;
  int resumed = 0;
  d.fetched = &fetched;
  d.resumed = &resumed;
  d.client = c;
  d.cancel = tf__client_cancel_flag(c); /* destroying the Client ends the download */
  Hook hk = {c, out_dir, p.build, p.key_id, p.repo, p.folder, p.version, ctx ? ctx : "c16_l64"};
  long long kept_call = 0;
  d.kept = &kept_call;
  d.want_key_id = p.key_id[0] ? p.key_id : NULL; /* 4.0.1: checked before any file is asked for */
  d.after_manifest = hook_lease;
  d.install = hook_install;
  d.hook_user = &hk;
  d.want_recited = want_recited(c);
  /* the record is written before the first byte of the build is asked for */
  if (pst == REC_NONE && rec_write(c, p.build, "downloading")) return rec_failed();
  /* 24.13 item 3: with the whole build here, a lease that cannot be had during the check needs the lease */
  const int here = tf__cause_files_here(complete);
  int rc = tf__download_model(&d);
  tf__cause_files_here(here);
  /* 4.1.0: an optional file of the build in use (the recited index) that an open Model of it reads waits for its take
   * (TF__ERR_NOT_NOW): the download came whole, and the build opens without it */
  if (rc == TF__ERR_NOT_NOW) {
    tf__clear_error();
    rc = 0;
  }
  /* the day's telemetry: one attempt for this build (none when nothing was fetched and nothing failed) */
  if (rc || fetched > 0) tf__client_count_download(c, p.version, p.build, fetched, rc == 0, resumed);
  /* refused while this download ran (by the model host, or by the API on another thread): nothing of it stays,
   * and the refusal is the error */
  if (*tf__client_gate(c)) {
    tf__client_purge_models(c);
    return tf__fail_gate(c);
  }
  if (!rc && open) open->skip_file_checks = 1; /* every engine file of the context was hashed just now */
  if (rc == TF_ERR_DOWNLOAD_FAILED && open && (complete || have_disk)) {
    /* the CDN did not answer and a model is here: it runs (the folder is verified again at open); a prefetch
     * has nothing to open and reports the failure */
    tf__clear_error();
    if (!complete) fill_open(c, &disk, out_dir, n, open, g_keep);
    return 0;
  }
  if (resumed && kept_call > 0) { /* 38.8: an app's call went on from kept bytes an earlier call or process left */
    tf__client_count_continuity(c, p.version, p.build, "continued.call", 1);
    tf__client_count_continuity(c, p.version, p.build, "resumed_kb", kept_call / 1000);
  }
  if (rc) return rc;
  if (pst != REC_INSTALLED && rec_write(c, p.build, "installed")) return rec_failed();
  owed_remove(c, p.build); /* 38.3: the download ended ready */
  write_current(c, &p);
  return 0;
}

/* ------------------------------------------------------------------ 4.1.0, section 44 (UPDATE_41.md): the update's work */
int (*tf__trial_test_open)(int stage);
void (*tf__trial_test_hook)(int stage);
int tf__trial_runs;
double tf__trial_wait_s = TF_TRIAL_WAIT_S;
/* the update's timer: after a run that failed (a download that failed, no network, a lease not had, a refusal), the next
 * waits 2 minutes, doubling to an hour; a run that passed or failed the build starts again from none. A run that met a take
 * or an open model (44.7 item 1: no backoff) leaves the timer as it was: the timer's own checks wait for them to end */
#define TF_UPDATE_WAIT_S 120
#define TF_UPDATE_WAIT_MAX_S 3600
static long long g_upd_next; /* the timer's thread reads it, the update's work writes it: atomic */
static int g_upd_misses;     /* the update's work alone (upd_lock) */
static void upd_waits(int nothing) {
  if (!nothing) {
    g_upd_misses = 0;
    __atomic_store_n(&g_upd_next, 0, __ATOMIC_SEQ_CST);
    return;
  }
  if (g_upd_misses < 16) g_upd_misses++;
  long long wait = TF_UPDATE_WAIT_S;
  for (int i = 1; i < g_upd_misses && wait < TF_UPDATE_WAIT_MAX_S; ++i) wait *= 2;
  __atomic_store_n(&g_upd_next, now_unix() + (wait > TF_UPDATE_WAIT_MAX_S ? TF_UPDATE_WAIT_MAX_S : wait), __ATOMIC_SEQ_CST);
}
/* the timer still waits at `now`. A wait whose end is more than its longest ahead (a clock that moved back) ends now, as
 * 28.11 item 3 ends a hold */
static int upd_waiting(long long now) {
  const long long next = __atomic_load_n(&g_upd_next, __ATOMIC_SEQ_CST);
  if (next - now > TF_UPDATE_WAIT_MAX_S) {
    __atomic_store_n(&g_upd_next, 0, __ATOMIC_SEQ_CST);
    return 0;
  }
  return next > now;
}
/* the update's work ends: the Client's destroy (its cancel) or tf_client_remove_models (the update's stop) */
static int upd_stopped(TfClient *c) {
  volatile int *s = tf__client_update_stop(c), *k = tf__client_cancel_flag(c);
  return (s && __atomic_load_n(s, __ATOMIC_SEQ_CST)) || (k && __atomic_load_n(k, __ATOMIC_SEQ_CST));
}

/* a build's signed manifest on the device (models/<build>/manifest.json, written once its download ended ready) */
static TfJson *manifest_of(TfClient *c, const char *build, char **text, size_t *n) {
  *text = NULL;
  *n = 0;
  char *dir = models_dir(c), *bd = dir ? tf_path_join(dir, build) : NULL, *mp = bd ? tf_path_join(bd, "manifest.json") : NULL;
  TfJson *m = mp && !tf_read_file(mp, text, n) ? tf_json_parse(*text, *n, NULL) : NULL;
  if (!m) {
    free(*text);
    *text = NULL;
  }
  free(mp);
  free(bd);
  free(dir);
  return m;
}
int tf__store_build_tokens(TfClient *c, unsigned char (*out)[32], int max) {
  char *dir = c ? models_dir(c) : NULL;
  char (*names)[256] = dir ? (char (*)[256])malloc(64 * 256) : NULL;
  const int n = names ? tf__list_dir(dir, names, 64) : -1;
  int k = n < 0 ? -1 : 0;
  for (int i = 0; i < n && k >= 0; ++i) {
    if (strlen(names[i]) != 40 || strspn(names[i], "0123456789abcdef") != 40) continue; /* a build's folder */
    char *mt = NULL;
    size_t mn = 0;
    TfJson *m = manifest_of(c, names[i], &mt, &mn);
    const char *t = tf_json_str(tf_json_get(m, "tokens_sha256"));
    char low[65];
    if (t && strlen(t) == 64 && k < max) {
      for (int j = 0; j < 65; ++j) low[j] = (char)(t[j] >= 'A' && t[j] <= 'F' ? t[j] - 'A' + 'a' : t[j]);
      if (!tf_hex_decode(low, out[k], 32)) k++;
      else k = -1;
    } else {
      k = -1; /* a build whose tokens are not known (a manifest not here yet, or not readable): nothing is known */
    }
    tf_json_free(m);
    free(mt);
  }
  free(names);
  free(dir);
  return k;
}
/* the build to report and record: the config's when it names it, else what its manifest says */
static int pick_of(TfClient *c, const char *build, Pick *y) {
  if (!pick_from_config(c, y) && !strcmp(y->build, build)) return 0;
  memset(y, 0, sizeof *y);
  char *mt = NULL;
  size_t mn = 0;
  TfJson *m = manifest_of(c, build, &mt, &mn);
  snprintf(y->build, sizeof y->build, "%s", build);
  const char *v = tf_json_str(tf_json_get(m, "version")), *id = tf_json_str(tf_json_get(m, "model_id"));
  if (v && tf__is_model_version(v)) snprintf(y->version, sizeof y->version, "%s", v);
  if (id) snprintf(y->id, sizeof y->id, "%s", id);
  tf_json_free(m);
  free(mt);
  return 0;
}

/* 44.1: the new build, y: the config in force names it, it is not the build in use (x, installed by this Client), and no
 * failed-build record names it. Records of other builds go first (a config that names another build clears the failed
 * build, the death count and the hold: 44.4, 44.6 item 2). 0 with both, -1 for none (a first install has no trial) */
static int new_build(TfClient *c, Pick *y, Pick *x) {
  if (pick_from_disk(c, x) || rec_state(c, x->build) != REC_INSTALLED || pick_from_config(c, y)) return -1;
  char f[41];
  if (tf__store_failed(c, f) && strcmp(f, y->build)) mremove(c, "failed.json");
  TrialRec t;
  if (!trial_read(c, &t) && strcmp(t.build, y->build) && !t.stage[0]) trial_forget(c);
  if (!trial_held(c, y->build)) hold_clear(c);
  if (!strcmp(y->build, x->build)) return -1;
  return tf__store_failed(c, f) && !strcmp(f, y->build) ? -1 : 0;
}

static int here(const char *dir, const char *rel) {
  char *p = tf_path_join(dir, rel);
  const int ok = p && tf_file_exists(p);
  free(p);
  return ok;
}
/* 44.6 item 1: every file of the new build's download profile (the CPU set of ctx, the recited index) is here: an encrypted
 * one as its device form or as its CDN form (checked against the signed manifest when it came, 16.1), a plain one in place.
 * *todo: the CDN forms to install, *bytes: what their installs write, *devs (may be NULL): the device forms already here */
static int files_here(const char *ydir, const TfJson *m, const char *ctx, int recited, int *todo, long long *bytes, int *devs) {
  *todo = 0;
  *bytes = 0;
  if (devs) *devs = 0;
  const TfJson *files = tf_json_get(m, "files");
  if (!files || files->type != TJ_ARR) return 0;
  for (int i = 0; i < files->n; ++i) {
    const TfJson *f = &files->kids[i];
    const int w = tf__download_wants(m, f, ctx, recited);
    if (w < 0) return 0;
    if (!w) continue;
    const char *enc = tf_json_str(tf_json_get(f, "encoding"));
    const TfJson *d = tf_json_get(f, "decoded");
    char rel[1200];
    if (enc && !strcmp(enc, "qle1")) {
      const char *dp = tf_json_str(tf_json_get(d, "path"));
      if (!dp) return 0;
      snprintf(rel, sizeof rel, "dev/%s.qld", dp);
      if (here(ydir, rel)) {
        if (devs) ++*devs;
        continue;
      }
      snprintf(rel, sizeof rel, "cdn/%s.qle", dp);
      if (!here(ydir, rel)) return 0;
      const TfJson *ds = tf_json_get(d, "size");
      ++*todo;
      *bytes += ds && ds->type == TJ_NUM ? (long long)ds->num : 0;
    } else {
      const char *pp = tf_json_str(tf_json_get(enc && !strcmp(enc, "gzip") ? d : f, "path"));
      if (!pp || !here(ydir, pp)) return 0;
    }
  }
  return 1;
}

static void end_none(TfTrialEnd *e, int stage, const char *code) {
  e->stage = stage;
  e->kind = TF_END_NONE;
  snprintf(e->code, sizeof e->code, "%s", code);
}
static void end_core(TfTrialEnd *e, int stage, int st, int d) {
  e->stage = stage;
  e->kind = TF_END_CORE;
  e->core_status = st;
  e->core_detail = d;
}
static void end_platform(TfTrialEnd *e, int stage, const char *what) {
  e->stage = stage;
  e->kind = TF_END_PLATFORM;
  snprintf(e->platform, sizeof e->platform, "%s", what);
}

/* 44.4 Not now: device forms that were not fresh and that the Core refused go (the next trial installs fresh ones from a new
 * download); the CDN forms' owed record comes back */
static void forms_drop(TfClient *c, const Pick *y) {
  char *dir = models_dir(c), *bd = dir ? tf_path_join(dir, y->build) : NULL, *dev = bd ? tf_path_join(bd, "dev") : NULL;
  char *mt = NULL;
  size_t mn = 0;
  TfJson *m = manifest_of(c, y->build, &mt, &mn);
  if (dev) tf__remove_tree(dev);
  rec_write(c, y->build, "downloading");
  if (mt) owed_write(c, y->build, "update", y->repo, y->folder, y->version, "", "", mt, mn);
  tf_json_free(m);
  free(mt);
  free(dev);
  free(bd);
  free(dir);
}

/* 44.4: a trial's outcome, applied. Failed: reported once per build and install (the issue update_failed, trial:<stage>:<code>,
 * revision the new build's version; none with flags.issues false), the failed-build record, and every file, record and kept
 * lease of the new build gone. Passed: the record says so, the death count and the hold go (the switch is the next open's).
 * Not now: no report; the hold when the classifier gives one; refused device forms that were not fresh go */
static int trial_apply(TfClient *c, const Pick *y, const TfTrialEnd *e) {
  TfTrialOutcome o;
  tf__trial_classify(e, &o);
  if (o.outcome == TF_TRIAL_PASSED) {
    TrialRec t;
    memset(&t, 0, sizeof t);
    snprintf(t.build, sizeof t.build, "%s", y->build);
    t.passed = 1;
    trial_write(c, &t);
    hold_clear(c);
  } else if (o.outcome == TF_TRIAL_FAILED) {
    long long reported = failed_reported(c, y->build);
    if (!reported && o.report && !upd_stopped(c) && tf__client_flag(c, "issues", 1) && !tf__client_report_issue_rev(c, "update_failed", o.code, y->version))
      reported = now_unix();
    const char *code = o.code + strlen("trial:") + strlen(tf__trial_stage_name(e->stage)) + 1;
    failed_write(c, y->build, y->id, tf__trial_stage_name(e->stage), code, reported);
    rec_discard(c, y->build);
    tf__pm_kept_drop(tf__pm_if_made(c), y->build);
    trial_forget(c);
    hold_clear(c);
  } else {
    if (e->kind == TF_END_CORE && (e->core_status == QLC_E_FILE || e->core_status == QLC_E_MANIFEST) && !e->fresh &&
        (e->stage == TF_TRIAL_OPEN || e->stage == TF_TRIAL_WARM))
      forms_drop(c, y);
    if (o.hold_s) trial_hold(c, y->build, o.hold_s);
  }
  fresh_set(c, y->build, 0); /* the trial ended: its forms are fresh no more */
  return o.outcome;
}

/* 44.5 items 2 and 3: the build in use's kept lease back, no request; refused at the Core's clock (expired, QLC_E_LEASE), a
 * lease attempt for it as an open past exp makes one: here in the background, at the app's own open otherwise */
static void put_back(TfClient *c, TfPm *p, const Pick *x, int net) {
  if (!tf__pm_put_back(p, x->build) || !net || upd_stopped(c)) return;
  /* 18.4.7.3: the build in use's row and its wait apply to this request as to every other of its own; and none goes while
   * the last request got no answer (44.6 item 1) */
  if ((tf__pm_fails(p) > 0 && tf__pm_next_try(p) > now_unix()) || tf__client_offline(c)) return;
  char *xt = NULL;
  size_t xn = 0;
  TfJson *xm = manifest_of(c, x->build, &xt, &xn);
  char *dir = models_dir(c), *bd = dir ? tf_path_join(dir, x->build) : NULL;
  tf__plat_set_build(tf__pm_plat(p), bd);
  if (xm) tf__pm_lease(c, p, xt, xn, xm, x->build);
  tf__clear_error();
  free(bd);
  free(dir);
  tf_json_free(xm);
  free(xt);
}

/* 44.3 item 4: each encrypted file of the profile whose CDN form is here, CDN form to device form (the layout first: the
 * Core keys the weights' install mark with it). A take that started ends it between files (44.7 item 2). 0 when every one
 * went, else how it ended in e */
static int trial_install(TfClient *c, TfPm *p, const char *ydir, const char *mt, size_t mn, const TfJson *m, TfTrialEnd *e) {
  const TfJson *files = tf_json_get(m, "files");
  for (int pass = 0; pass < 2; ++pass)
    for (int i = 0; files && i < files->n; ++i) {
      const TfJson *f = &files->kids[i];
      const char *role = tf_json_str(tf_json_get(f, "role")), *enc = tf_json_str(tf_json_get(f, "encoding"));
      const char *dp = tf_json_str(tf_json_get(tf_json_get(f, "decoded"), "path"));
      if (!enc || strcmp(enc, "qle1") || !dp || ((role && !strcmp(role, "layout")) != (pass == 0))) continue;
      char rel[1200];
      snprintf(rel, sizeof rel, "cdn/%s.qle", dp);
      if (!here(ydir, rel)) continue;
      if (tf__trial_test_hook) tf__trial_test_hook(TF_TRIAL_INSTALL);
      if (tf__pm_window_aborted(p) || tf__model_folder_take(p)) {
        end_none(e, TF_TRIAL_INSTALL, "take_started");
        return -1;
      }
      if (upd_stopped(c)) {
        end_platform(e, TF_TRIAL_INSTALL, "cancelled");
        return -1;
      }
      tf__pm_install(p, ydir, mt, mn, dp);
      int d = 0;
      const int st = tf__pm_install_status(&d);
      tf__clear_error();
      if (st && st != QLC_E_FILE && st != QLC_E_MANIFEST) {
        end_core(e, TF_TRIAL_INSTALL, st, d);
        return -1;
      }
      char *cdn = tf_path_join(ydir, rel); /* installed, or refused for what it holds: the CDN form goes */
      if (cdn) remove(cdn);
      free(cdn);
      if (st) {
        end_core(e, TF_TRIAL_INSTALL, st, d);
        return -1;
      }
    }
  return 0;
}

/* 44.3 item 6: one chunk of silence of the context (its advance, zero samples) through one stream on the CPU engine, never as
 * capture audio, and its heads read: no take id, no session, no recording, no ayah search, nothing counted. 0 or the Core's
 * status (*nomem: the platform's memory) */
static int warm_chunk(qlc_model *zm, int *nomem) {
  int st = 0;
  qlc_stream *zs = qlc_stream_create(zm, &st);
  if (!zs) return st ? st : QLC_E_ENGINE;
  const int ms = qlc_model_chunk_ms(zm), n = (ms > 0 ? ms : 320) * 16;
  float *z = (float *)calloc((size_t)n, sizeof(float));
  if (!z) {
    qlc_stream_destroy(zs);
    *nomem = 1;
    return QLC_E_NOMEM;
  }
  st = qlc_stream_push(zs, z, n);
  if (tf__trial_test_hook) tf__trial_test_hook(TF_TRIAL_WARM);
  if (st >= 0) {
    qlc_heads h;
    memset(&h, 0, sizeof h);
    const int hs = qlc_stream_heads(zs, &h);
    st = hs < 0 ? hs : 0;
  }
  free(z);
  qlc_stream_destroy(zs);
  return st < 0 ? st : 0;
}
int tf__trial_warm(qlc_model *zm) {
  int nomem = 0;
  return warm_chunk(zm, &nomem);
}

/* 44.3 items 5 to 7: the sentinel, the native open with the app's context, one warm chunk, the close, the sentinel cleared.
 * 1 when the process "died" there (tests' hook: nothing after it runs), else 0 with how it ended in e */
static int trial_open_warm(TfClient *c, TfPm *p, const Pick *y, const char *ydir, const char *mt, size_t mn, const char *ctx, int threads,
                           int pin, TfTrialEnd *e) {
  TrialRec t;
  if (trial_read(c, &t) || strcmp(t.build, y->build)) {
    memset(&t, 0, sizeof t);
    snprintf(t.build, sizeof t.build, "%s", y->build);
  }
  t.passed = 0;
  snprintf(t.stage, sizeof t.stage, "%s", "open");
  if (trial_write(c, &t)) { /* the sentinel must be on the disk before the open */
    end_platform(e, TF_TRIAL_OPEN, "io");
    return 0;
  }
  e->stage = TF_TRIAL_OPEN;
  qlc_model *zm = NULL;
  int st = 0, d = 0, fake = 0;
  for (int k = 0; k < 2; ++k) {
    if (tf__trial_test_open && !tf__pm_open_fail_status) {
      st = tf__trial_test_open(TF_TRIAL_OPEN);
      if (st == 1) return 1;
      fake = st == 0;
      d = 0;
    } else {
      zm = tf__pm_open(p, ydir, mt, mn, ctx, threads, 16000, pin);
      st = zm ? 0 : tf__pm_open_status();
      d = zm ? 0 : tf__pm_open_detail();
    }
    tf__clear_error();
    if (zm || fake) break;
    /* 44.6 item 4: another build's lease in the Core (detail 5, 6 or 7): the new build's own, kept, again, and the open once
     * more, once per open; a trial asks the server nothing for it */
    if (k == 0 && st == QLC_E_LEASE && (d == QLC_D_LEASE_BUILD || d == QLC_D_LEASE_KEY_ID || d == QLC_D_LEASE_MODEL)) {
      if (!tf__pm_kept_again(p, y->build)) {
        e->re_leased = 1;
        continue;
      }
    }
    break;
  }
  if (!zm && !fake) {
    end_core(e, TF_TRIAL_OPEN, st, d);
    t.stage[0] = 0;
    trial_write(c, &t);
    return 0;
  }
  snprintf(t.stage, sizeof t.stage, "%s", "warm");
  const int wrote = trial_write(c, &t);
  int nomem = 0;
  if (fake) {
    st = tf__trial_test_open(TF_TRIAL_WARM);
    if (st == 1) return 1;
  } else {
    st = wrote ? 0 : warm_chunk(zm, &nomem);
    tf__pm_close(p, zm);
  }
  t.stage[0] = 0; /* after the close */
  trial_write(c, &t);
  if (wrote) end_platform(e, TF_TRIAL_WARM, "io");
  else if (nomem) end_platform(e, TF_TRIAL_WARM, "nomem");
  else if (st) end_core(e, TF_TRIAL_WARM, st, 0);
  else end_none(e, TF_TRIAL_WARM, "");
  return 0;
}

static int update_download(TfClient *c, const Pick *y);
enum { RUN_OPEN = 0, RUN_BG = 1 };
enum { RUN_PENDING = -1, RUN_DIED = -2 };
/* One trial (44.3), its outcome applied (44.4), its window closed (44.5). RUN_OPEN: the first step of the app's open, with
 * no request (the new build's lease is held or kept valid). RUN_BG: the background, a lease attempt allowed, the open, warm
 * chunk and close only while no model of the folder is open; else the trial stays pending after its install (its window
 * ends; the app's next open, with the kept lease, or a later background run opens it). The outcome, or RUN_PENDING */
static int trial_run(TfClient *c, const Pick *y, const Pick *x, int mode, int threads, int pin, int *local) {
  TfPm *p = tf__pm(c);
  int waits = 0; /* the run met a take, an open model or another window: no backoff (44.7 item 1) */
  if (!p) {
    tf__clear_error();
    return RUN_PENDING;
  }
  char ydir[1024], cfg_ctx[32] = "";
  fill_open(c, y, ydir, sizeof ydir, NULL, g_keep);
  const char *ctx0 = tf__client_inference_context(c, cfg_ctx, sizeof cfg_ctx);
  const char *ctx = ctx0 && *ctx0 ? ctx0 : "c16_l64";
  char *mt = NULL;
  size_t mn = 0;
  TfJson *m = manifest_of(c, y->build, &mt, &mn);
  TfTrialEnd e;
  memset(&e, 0, sizeof e);
  const int st = rec_state(c, y->build);
  int todo = 0, out = RUN_PENDING, died = 0, pre = 0;
  long long bytes = 0;
  /* 44.6 item 1: the free checks, before any lease */
  const long long room = tf__free_bytes(ydir);
  if (!m || st < REC_DOWNLOADING || (st == REC_DOWNLOADING && !files_here(ydir, m, ctx, want_recited(c), &todo, &bytes, &pre)))
    end_none(&e, TF_TRIAL_LEASE, "files_incomplete");
  else if (tf__model_folder_take(p))
    end_none(&e, TF_TRIAL_WAIT, "take_running");
  else if (todo && room >= 0 && room < bytes)
    end_none(&e, TF_TRIAL_LEASE, "no_space");
  if (e.code[0]) {
    out = trial_apply(c, y, &e);
    goto done;
  }
  /* installed, its kept lease valid, a model of the folder open: nothing to do before the app's next open (no window, no
   * lease swapped in and out) */
  if (mode == RUN_BG && st == REC_INSTALLED && !tf__pm_trial_free(p) && tf__pm_kept_valid(p, y->build)) {
    waits = 1;
    goto done;
  }
  /* 44.6 item 1: no network (the last request got no answer), no lease attempt of the background */
  if (mode == RUN_BG && tf__client_offline(c)) {
    end_none(&e, TF_TRIAL_LEASE, "offline");
    out = trial_apply(c, y, &e);
    goto done;
  }
  /* 44.5 item 1: no window unless the build in use's lease is kept, valid at the Core's clock: it is what goes back with no
   * request. Without it (an install an earlier SDK made, a write that failed, a kept lease that expired) the background asks
   * for it first, within its row and the floor; the app's open asks nothing. No window until it is kept, unless the build
   * in use cannot be leased: then the
   * window runs anyway with no model open, nothing kept and nothing put back, and a passed trial is the install's way back
   * to a working model */
  int keep_x = 1;
  if (!tf__pm_kept_valid(p, x->build)) {
    if (mode == RUN_BG) {
      char *xt = NULL, *dir = models_dir(c), *bd = dir ? tf_path_join(dir, x->build) : NULL;
      size_t xn = 0;
      TfJson *xm = manifest_of(c, x->build, &xt, &xn);
      tf__plat_set_build(tf__pm_plat(p), bd);
      if (xm && !upd_stopped(c)) tf__pm_lease_keep(c, p, xt, xn, xm, x->build);
      tf_json_free(xm);
      free(xt);
      free(bd);
      free(dir);
    }
    if (!tf__pm_kept_valid(p, x->build)) {
      if (!tf__pm_unleasable(p, x->build)) goto done;
      if (!tf__pm_trial_free(p)) { /* a model open: the window waits for its close */
        waits = 1;
        goto done;
      }
      keep_x = 0;
    }
  }
  /* 44.5 item 1: the build in use's lease is kept (install/leases/<build>.json, written at its accept) before the window */
  if (tf__pm_window_begin(p, keep_x ? x->build : NULL)) { /* another window runs: it has the trial */
    waits = 1;
    goto done;
  }
  tf__trial_runs++;
  {
    int accepted = 0;
    TfLeaseEnd le;
    const int lrc = tf__pm_lease_new(c, p, mt, mn, m, y->build, mode == RUN_BG && !upd_stopped(c), &accepted, &le);
    e.after_lease = accepted;
    if (lrc) {
      tf__clear_error();
      if (le.stopped) end_core(&e, TF_TRIAL_LEASE, QLC_E_STOPPED, 0), e.http_status = le.http_status;
      else if (le.core_status) end_core(&e, TF_TRIAL_LEASE, le.core_status, le.core_detail), e.http_status = le.http_status;
      else if (lrc == TF__ERR_NOT_NOW && tf__pm_window_aborted(p)) end_none(&e, TF_TRIAL_INSTALL, "take_started");
      else if (lrc == TF__ERR_NOT_NOW) {
        tf__pm_window_end(p);
        goto done; /* no lease to be had with no request now: the trial waits, nothing ended it */
      } else {
        e.stage = TF_TRIAL_LEASE;
        e.kind = TF_END_HTTP;
        e.http_status = le.http_status;
        snprintf(e.code, sizeof e.code, "%s", le.code[0] ? le.code : "network");
      }
      goto window;
    }
  }
  /* 44.3 item 3, 38.6: the answer names the folder the files came from; one that names another makes them come from there,
   * and the trial is not now until they have */
  if (st == REC_DOWNLOADING) {
    char kb[512] = "", rel[64];
    snprintf(rel, sizeof rel, "%s.update.owed", y->build);
    char *op = mfile(c, rel), *otext = NULL;
    size_t on = 0;
    TfJson *oj = op && !tf_read_file(op, &otext, &on) ? tf_json_parse(otext, on, NULL) : NULL;
    const char *ub = tf_json_str(tf_json_get(oj, "base"));
    const int moved = ub && *ub && tf__pm_kept_base(p, y->build, kb, sizeof kb) && !tf__download_same_folder(kb, ub);
    tf_json_free(oj);
    free(otext);
    free(op);
    if (moved) {
      char *dir = models_dir(c), *bd = dir ? tf_path_join(dir, y->build) : NULL, *cdn = bd ? tf_path_join(bd, "cdn") : NULL;
      if (cdn) tf__remove_tree(cdn);
      char *mp = bd ? tf_path_join(bd, "manifest.json") : NULL;
      if (mp) remove(mp); /* downloaded again, from the answer's folder (the kept lease's base) */
      free(mp);
      free(cdn);
      free(bd);
      free(dir);
      /* the background fetches them now, from the folder the lease names (its kept base); the app's open asks nothing */
      if (mode != RUN_BG) {
        end_none(&e, TF_TRIAL_FETCH, "files_incomplete");
        goto window;
      }
      const int frc = update_download(c, y);
      tf_json_free(m);
      free(mt);
      m = manifest_of(c, y->build, &mt, &mn);
      if (frc || !m || !files_here(ydir, m, ctx, want_recited(c), &todo, &bytes, &pre)) {
        e.stage = TF_TRIAL_FETCH;
        e.kind = TF_END_HTTP;
        tf__http_answer(&e.http_status, NULL);
        snprintf(e.code, sizeof e.code, "%s", *tf__cause_reason() ? tf__cause_reason() : "network");
        tf__clear_error();
        goto window;
      }
    }
  }
  /* 44.3 item 4: the install, unless the device forms of an earlier install of this build are here (not fresh). Freshness is a
   * file's (44.1): the file an install refuses is this trial's own; at the open and the warm chunk, which name no file, the
   * forms are fresh only when this trial installed every one of them (none was here from an earlier trial or process) */
  if (st == REC_DOWNLOADING) {
    e.fresh = 1;
    if (trial_install(c, p, ydir, mt, mn, m, &e)) goto window;
    e.fresh = pre == 0;
    fresh_set(c, y->build, pre == 0);
    if (rec_write(c, y->build, "installed")) {
      end_platform(&e, TF_TRIAL_INSTALL, "keystore");
      goto window;
    }
    owed_remove_all(c, y->build);
  } else {
    e.fresh = fresh_is(c, y->build);
  }
  /* 44.3 "When it runs": the open, the warm chunk and the close only while no model of the folder is open or opening, and
   * not in a window an app's open or a take ended (that is not now, with no hold) */
  if (tf__trial_test_hook) tf__trial_test_hook(TF_TRIAL_OPEN);
  {
    const int slot = tf__pm_trial_take(p);
    if (slot == -2) {
      end_none(&e, TF_TRIAL_INSTALL, "take_started");
      goto window;
    }
    if (slot) {
      tf__pm_window_end(p);
      if (keep_x) put_back(c, p, x, mode == RUN_BG);
      waits = 1;
      goto done; /* pending: the window ends after the install */
    }
  }
  if (upd_stopped(c)) {
    /* 44.7 item 0: the SDK's own cancellation (tf_client_remove_models, the Client's close) at the
     * trial's open keeps its hold (vector open_cancelled); the window ends as on every way out, the put-back asks nothing */
    tf__pm_trial_give(p);
    end_platform(&e, TF_TRIAL_OPEN, "cancelled");
    goto window;
  }
  died = trial_open_warm(c, p, y, ydir, mt, mn, ctx, threads, pin, &e);
  /* the slot goes at the local close, before anything that can ask the network or take the Api's lock (the outcome, the
   * put-back): an open that waits for it (slot_take, use_disk) waits for local work only */
  tf__pm_trial_give(p);
window:
  if (died) {
    tf__pm_window_end(p); /* tests: the process "died": nothing more happens in it */
    out = RUN_DIED;
    goto done;
  }
  out = trial_apply(c, y, &e);
  {
    /* 44.5: the window ends. The build in use's kept lease goes back after every way out, when the Core accepted another
     * build's lease (never after a stop, never when none was accepted), unless a passed trial at the app's open switches now */
    tf__pm_window_end(p);
    char held[41];
    tf__pm_lease_build(p, held);
    const int switching = out == TF_TRIAL_PASSED && mode == RUN_OPEN;
    if (keep_x && !switching && held[0] && strcmp(held, x->build) && !(e.kind == TF_END_CORE && e.core_status == QLC_E_STOPPED))
      put_back(c, p, x, mode == RUN_BG);
  }
done:
  if (local) *local = waits || tf__trial_met_take(&e);
  tf_json_free(m);
  free(mt);
  tf__clear_error();
  return out;
}

/* 44.2 item 3, 44.5 item 6: the switch, made only with the new build's lease usable (the caller checks it). current.json
 * written whole, synced and read back naming the new build; then the new build's kept lease into the Core when it holds
 * another (no request). -1 (not now) when the record could not be written or confirmed: the build in use stays, nothing is
 * pruned */
static int switch_to(TfClient *c, const Pick *y) {
  if (write_current(c, y)) return -1;
  trial_forget(c);
  hold_clear(c);
  fresh_set(c, y->build, 0);
  tf__pm_lease_restore(tf__pm_if_made(c), y->build);
  tf__clear_error();
  return 0;
}

/* 44.4 Failed item 1, 44.5 item 2: the work of a start, once per host in the process, before any other work of the update
 * and any open. A sentinel found set adds one to its build's death count and is cleared (the second death fails the build;
 * the first is not now, with the hold). Only the sentinel is a death: a process that ended in a window without it (a slow
 * lease, a download, an install) counts nothing, and the lease the Core holds says nothing of a death (after a window with
 * nothing kept, the build in use cannot be leased, the new build's lease stays in the Core and the next open's trial uses
 * it). The build in use's kept lease goes back when the Core holds another and that kept lease is valid */
static void update_start(TfClient *c) {
  TfErrState keep; /* the caller's error and cause (a config request's) stay as they were */
  tf__err_save(&keep);
  TfPm *p = tf__pm(c);
  if (!p || !tf__pm_update_start(p)) {
    tf__err_restore(&keep);
    return;
  }
  upd_waits(0);
  TrialRec t;
  char counted[41] = "";
  if (!trial_read(c, &t) && t.stage[0]) {
    TfTrialEnd e;
    memset(&e, 0, sizeof e);
    end_platform(&e, tf__trial_stage_of(t.stage) == TF_TRIAL_WARM ? TF_TRIAL_WARM : TF_TRIAL_OPEN, "crash");
    e.after_lease = 1;
    e.deaths = ++t.deaths;
    t.stage[0] = 0;
    t.passed = 0;
    trial_write(c, &t);
    Pick yb;
    pick_of(c, t.build, &yb);
    trial_apply(c, &yb, &e);
    snprintf(counted, sizeof counted, "%s", t.build);
  }
  (void)counted;
  Pick x;
  if (!pick_from_disk(c, &x) && rec_state(c, x.build) == REC_INSTALLED) {
    char held[41];
    tf__pm_lease_build(p, held);
    if (held[0] && strcmp(held, x.build) && tf__pm_kept_valid(p, x.build)) tf__pm_put_back(p, x.build);
  }
  tf__err_restore(&keep);
}

/* 44.2 item 1: the new build's download, beside the build in use: no lease, no Core call, its owed record of kind update
 * (asked by sdk). Counted as any download (24.8: a failure is a failed download). 0 when its files are here */
static int update_download(TfClient *c, const Pick *y) {
  char ydir[1024], cfg_ctx[32] = "", hint[512] = "";
  fill_open(c, y, ydir, sizeof ydir, NULL, g_keep);
  int pst = rec_state(c, y->build);
  if (pst < 0) return rec_failed();
  if (pst == REC_NONE) rec_discard(c, y->build);
  if (pst == REC_INSTALLED) return 0;
  const char *ctx0 = tf__client_inference_context(c, cfg_ctx, sizeof cfg_ctx);
  const char *ctx = ctx0 && *ctx0 ? ctx0 : "c16_l64";
  TfDownload d = tf__download_defaults();
  d.base_hint = tf__pm_kept_base(tf__pm_existing(c), y->build, hint, sizeof hint) ? hint : NULL; /* 38.6: a lease named the folder */
  d.key = tf__client_key(c);
  d.repo = y->repo;
  d.revision = y->build;
  d.folder = y->folder;
  d.dest = ydir;
  d.contexts = ctx;
  d.trusted_key_hex = tf__client_model_key(c);
  d.want_version = y->version;
  d.check_build = 1;
  d.want_key_id = y->key_id[0] ? y->key_id : NULL;
  d.want_recited = want_recited(c);
  d.client = c;
  volatile int *ustop = tf__client_update_stop(c); /* the update's stop: tf_client_remove_models, the destroy */
  d.cancel = ustop ? ustop : tf__client_cancel_flag(c);
  UpdHook hk;
  memset(&hk, 0, sizeof hk);
  hk.c = c;
  hk.build = y->build;
  hk.repo = y->repo;
  hk.folder = y->folder;
  hk.version = y->version;
  hk.context = ctx;
  d.on_manifest = hook_owed;
  d.base_used = hk.base;
  d.base_used_cap = sizeof hk.base;
  d.hook_user = &hk;
  long long fetched = 0;
  int resumed = 0;
  d.fetched = &fetched;
  d.resumed = &resumed;
  if (!tf_mkdirs(ydir)) {
    char *mk = tf_path_join(ydir, "version");
    if (mk && !tf_file_exists(mk)) tf_write_file(mk, y->version, strlen(y->version));
    free(mk);
  }
  if (pst == REC_NONE && rec_write(c, y->build, "downloading")) return rec_failed();
  const int rc = tf__download_model(&d);
  if (rc || fetched > 0) tf__client_count_download(c, y->version, y->build, fetched, rc == 0, resumed);
  if (*tf__client_gate(c)) {
    tf__client_purge_models(c);
    return tf__fail_gate(c);
  }
  return rc;
}

void tf__store_update_open(TfClient *c, int threads, int pin) {
  if (!c || *tf__client_gate(c)) return;
  update_start(c);
  Pick y, x;
  TfPm *p = tf__pm_if_made(c);
  if (!p || new_build(c, &y, &x)) {
    tf__clear_error();
    return;
  }
  /* an update window of the background in its lease or install ends now (not now); its open, warm chunk and close are
   * waited for by this open's own (tf_model.c slot_take) */
  tf__pm_window_stop(p);
  TrialRec t;
  if (!trial_read(c, &t) && t.passed && !strcmp(t.build, y.build) && rec_state(c, y.build) == REC_INSTALLED) {
    /* 44.3, 44.5 item 6: the switch only with the new build's lease usable at this open, held or kept and
     * valid at the Core's clock; else the build in use opens, and the switch waits for a later open */
    if (tf__pm_holds(p, y.build) || tf__pm_kept_valid(p, y.build)) switch_to(c, &y);
    tf__clear_error();
    return;
  }
  /* at the app's open a trial makes no request: it runs only with the new build's lease held, or kept and valid */
  if (trial_held(c, y.build) || (!tf__pm_holds(p, y.build) && !tf__pm_kept_valid(p, y.build))) return;
  if (trial_run(c, &y, &x, RUN_OPEN, threads, pin, NULL) == TF_TRIAL_PASSED) switch_to(c, &y);
  tf__clear_error();
}

/* 44.5 item 6: the new build's lease is usable at an open: the Core holds it, or its kept lease is valid at the Core's clock */
static int lease_usable(TfPm *p, const char *build) { return tf__pm_holds(p, build) || tf__pm_kept_valid(p, build); }
/* 44.5 item 6: a window between takes that leases a passed build again (its kept lease past its time, gone, or never
 * written), so the next open switches. The build in use's kept lease first (44.5 item 1), then the new build's lease, then
 * the put-back. 0 when the new build's lease is usable after it; 1 when a take or another window was there (no backoff,
 * 44.7 item 1); else -1 (no network, a lease not had: the timer waits) */
static int lease_again_window(TfClient *c, const Pick *y, const Pick *x) {
  TfPm *p = tf__pm(c);
  if (p && tf__model_folder_take(p)) {
    tf__clear_error();
    return 1;
  }
  if (!p || tf__client_offline(c)) {
    tf__clear_error();
    return -1;
  }
  char *xt = NULL, *mt = NULL;
  size_t xn = 0, mn = 0;
  if (!tf__pm_kept_valid(p, x->build)) {
    char *dir = models_dir(c), *bd = dir ? tf_path_join(dir, x->build) : NULL;
    TfJson *xm = manifest_of(c, x->build, &xt, &xn);
    tf__plat_set_build(tf__pm_plat(p), bd);
    if (xm && !upd_stopped(c)) tf__pm_lease_keep(c, p, xt, xn, xm, x->build);
    tf_json_free(xm);
    free(xt);
    free(bd);
    free(dir);
  }
  int rc = -1;
  TfJson *m = manifest_of(c, y->build, &mt, &mn);
  /* contract 660664d: the build in use cannot be leased: the window runs with no model open, nothing kept or put back */
  const int keep_x = tf__pm_kept_valid(p, x->build);
  const int go = keep_x || (tf__pm_unleasable(p, x->build) && tf__pm_trial_free(p));
  if (m && go && tf__pm_window_on(p)) rc = 1; /* another window runs */
  else if (m && go && !tf__pm_window_begin(p, keep_x ? x->build : NULL)) {
    char *dir = models_dir(c), *bd = dir ? tf_path_join(dir, y->build) : NULL;
    tf__plat_set_build(tf__pm_plat(p), bd);
    int accepted = 0;
    TfLeaseEnd le;
    tf__pm_lease_new(c, p, mt, mn, m, y->build, !upd_stopped(c), &accepted, &le);
    tf__pm_window_end(p);
    char held[41];
    tf__pm_lease_build(p, held);
    if (keep_x && held[0] && strcmp(held, x->build) && !le.stopped) put_back(c, p, x, 1);
    /* usable once the window is over (the build in use's lease back): a lease the Core took but whose kept copy could not
     * be written is gone with the put-back, a failure the timer backs off from */
    rc = lease_usable(p, y->build) ? 0 : -1;
    free(bd);
    free(dir);
  }
  tf_json_free(m);
  free(mt);
  tf__clear_error();
  return rc;
}
static int store_update(TfClient *c, int fetch);
/* the update's work; its requests (the lease, the attest, the token) end at the update's own stop, which
 * tf_client_remove_models and the destroy set */
int tf__store_update(TfClient *c, int fetch) {
  if (!c) return 0;
  tf__client_thread_cancel(tf__client_update_stop(c));
  const int rc = store_update(c, fetch);
  tf__client_thread_cancel(NULL);
  return rc;
}
static int store_update(TfClient *c, int fetch) {
  if (!c || *tf__client_gate(c) || upd_stopped(c)) return 0;
  /* the config in force (C asks for it at the launch and at the app's calls, ENDPOINTS_40.md 28.11 item 5): the update's
   * work asks for none of its own */
  update_start(c);
  Pick y, x;
  if (*tf__client_gate(c) || new_build(c, &y, &x)) return 0;
  TrialRec t;
  if (!trial_read(c, &t) && t.passed && !strcmp(t.build, y.build)) {
    /* the switch is the app's next open's, with the new build's lease usable; when it is not, a window leases it again */
    if (!lease_usable(tf__pm_if_made(c), y.build)) {
      const int r = lease_again_window(c, &y, &x);
      if (r <= 0) upd_waits(r != 0);
    }
    return 0;
  }
  char ydir[1024], cfg_ctx[32] = "";
  fill_open(c, &y, ydir, sizeof ydir, NULL, g_keep);
  const char *ctx0 = tf__client_inference_context(c, cfg_ctx, sizeof cfg_ctx);
  char *mt = NULL;
  size_t mn = 0;
  TfJson *m = manifest_of(c, y.build, &mt, &mn);
  int todo = 0;
  long long bytes = 0;
  const int st = rec_state(c, y.build);
  const int ready = st == REC_INSTALLED || (st == REC_DOWNLOADING && m && files_here(ydir, m, ctx0 && *ctx0 ? ctx0 : "c16_l64", want_recited(c), &todo, &bytes, NULL));
  tf_json_free(m);
  free(mt);
  if (!ready) {
    if (!fetch) return 0;
    const int rc = update_download(c, &y);
    if (rc) {
      upd_waits(1); /* a download that failed (no network included): the timer waits */
      tf__clear_error();
      return 0;
    }
  }
  if (trial_held(c, y.build) || upd_stopped(c)) return 0;
  int local = 0;
  const int out = trial_run(c, &y, &x, RUN_BG, 0, 0, &local);
  if (!local) upd_waits(out != TF_TRIAL_PASSED && out != TF_TRIAL_FAILED);
  tf__clear_error();
  return 0;
}

/* the timer: the update has work now (the download, or the window), within the background's own waits */
int tf__store_update_due(TfClient *c) {
  Pick y, x;
  if (!c || *tf__client_gate(c) || new_build(c, &y, &x) || trial_held(c, y.build)) return 0;
  TrialRec t;
  const int passed = !trial_read(c, &t) && t.passed && !strcmp(t.build, y.build);
  if (passed && lease_usable(tf__pm_existing(c), y.build)) return 0; /* the next open switches */
  const long long now = now_unix();
  const int installed = rec_state(c, y.build) == REC_INSTALLED;
  if (upd_waiting(now)) return 0;
  /* the build in use cannot be leased and a model of the folder is open: the run waits for its close (no backoff, 44.7
   * item 1), and so does the timer */
  {
    TfPm *pe = tf__pm_existing(c);
    if (pe && !tf__pm_kept_valid(pe, x.build) && !tf__pm_trial_free(pe) && tf__pm_unleasable(pe, x.build)) return 0;
  }
  if (passed) return tf__pm_new_next_try(tf__pm_existing(c), y.build) <= now && !tf__model_folder_take(tf__pm_existing(c));
  if (installed && !tf__pm_trial_free(tf__pm_existing(c)) && tf__pm_kept_valid(tf__pm_existing(c), y.build)) return 0;
  if (tf__pm_new_next_try(tf__pm_existing(c), y.build) > now) return 0;
  return !tf__model_folder_take(tf__pm_existing(c));
}

/* removes every build folder but `keep` (a newer build replaced them); call it only while no Model is open */
void tf__store_prune(TfClient *c, const char *keep) {
  char *dir = models_dir(c);
  char (*names)[256] = (char (*)[256])malloc(64 * 256);
  const int n = dir && names ? tf__list_dir(dir, names, 64) : 0;
  /* 4.0.5 (38.6): the build the config in force names, while it is owed (downloading), is newer than the one kept: its
   * folder, its kept bytes and its records stay. Before 4.0.5 opening the older build threw them away */
  Pick cp;
  char owed[41] = "", failed[41];
  /* 4.1.0 (44.2 item 2, 44.4): and the new build downloading or installed but not yet current (its trial is to come, or
   * comes again), unless it is the failed build */
  const int cst = pick_from_config(c, &cp) ? REC_NONE : rec_state(c, cp.build);
  if (cst != REC_NONE && (!keep || strcmp(cp.build, keep)) && !(tf__store_failed(c, failed) && !strcmp(failed, cp.build)))
    snprintf(owed, sizeof owed, "%s", cp.build);
  /* 4.1.0: and the build current.json names, whatever `keep` says (a current.json that could not be written still names
   * the build in use, which must stay) */
  Pick in_use;
  char cur[41] = "";
  if (!pick_from_disk(c, &in_use)) snprintf(cur, sizeof cur, "%s", in_use.build);
  /* 4.1.1 (section 50.2 item 4): and every other key's build in use, and a record's from before 4.1.1 */
  char others[16][41];
  int no = 0;
  for (int i = 0; i < n && no < 16; ++i) {
    if (!is_cur_record(names[i])) continue;
    char *rp = tf_path_join(dir, names[i]), *text = NULL;
    size_t tn = 0;
    TfJson *j = rp && !tf_read_file(rp, &text, &tn) ? tf_json_parse(text, tn, NULL) : NULL;
    const char *bb = tf_json_str(tf_json_get(j, "build"));
    if (is_build(bb)) snprintf(others[no++], 41, "%s", bb);
    tf_json_free(j);
    free(text);
    free(rp);
  }
  for (int i = 0; i < n; ++i) {
    if (owed[0] && !strncmp(names[i], owed, 40)) continue;
    if (cur[0] && !strncmp(names[i], cur, 40)) continue;
    int other = 0;
    for (int k = 0; k < no && !other; ++k) other = !strncmp(names[i], others[k], 40);
    if (other) continue;
    /* a record whose build is not kept goes with it (<build>.install, <build>.owed) */
    const size_t ln = strlen(names[i]);
    if (((ln == 48 && !strcmp(names[i] + 40, ".install")) || (ln >= 45 && names[i][40] == '.' && !strcmp(names[i] + ln - 5, ".owed"))) &&
        !(keep && !strncmp(names[i], keep, 40))) {
      char *rp = tf_path_join(dir, names[i]);
      if (rp) remove(rp);
      free(rp);
      continue;
    }
    if (!is_build(names[i]) || (keep && !strcmp(names[i], keep))) continue;
    char *bd = tf_path_join(dir, names[i]);
    if (bd) tf__remove_tree(bd);
    free(bd);
  }
  free(names);
  free(dir);
  tf__pm_leases_tidy(tf__pm_if_made(c)); /* 4.1.0: the kept leases of the builds that went */
}

/* ------------------------------------------------------------------ 4.0.5 (CONTINUITY_40.md 38.5): the resume at the start */
int tf__client_resume_on = 1;
/* the owed download to resume next: 38.5 item 3's order (the app's: the CPU set, then another context, then the reference
 * data). A CPU set's record counts while its build's install record says downloading; another context's or the reference
 * data's while the build is on the device. A build an earlier SDK left downloading with no owed record (38.3 item 4) is
 * read as the owed CPU set of the build the config in force names. */
static const char *const kOwedKinds[3] = {"first_install", "context", "reference"};
static int owed_find(TfClient *c, char build[41], TfJson **rec) {
  *rec = NULL;
  build[0] = 0;
  char *dir = models_dir(c);
  char (*names)[256] = (char (*)[256])malloc(64 * 256);
  const int n = dir && names ? tf__list_dir(dir, names, 64) : 0;
  int best = 9;
  for (int i = 0; i < n; ++i) {
    const size_t ln = strlen(names[i]);
    if (ln < 45 || names[i][40] != '.' || strcmp(names[i] + ln - 5, ".owed")) continue;
    char b[41];
    snprintf(b, sizeof b, "%.40s", names[i]);
    if (!is_build(b)) continue;
    char *p = tf_path_join(dir, names[i]), *text = NULL;
    size_t tn = 0;
    TfJson *j = p && !tf_read_file(p, &text, &tn) ? tf_json_parse(text, tn, NULL) : NULL;
    free(p);
    free(text);
    const char *kind = tf_json_str(tf_json_get(j, "kind"));
    int rank = -1;
    for (int k = 0; kind && k < 3; ++k)
      if (!strcmp(kind, kOwedKinds[k])) rank = k;
    const int st = rank >= 0 ? rec_state(c, b) : REC_NONE;
    const int live = rank == 0 ? st == REC_DOWNLOADING : st == REC_DOWNLOADING || st == REC_INSTALLED;
    if (rank < 0 || rank >= best || !live || !tf_json_str(tf_json_get(j, "manifest")) || !tf_json_str(tf_json_get(j, "repo")) ||
        !tf_json_str(tf_json_get(j, "folder"))) {
      tf_json_free(j);
      continue;
    }
    tf_json_free(*rec);
    *rec = j;
    snprintf(build, 41, "%s", b);
    best = rank;
  }
  int found = best < 9;
  if (!found) {
    Pick p, in_use;
    /* 4.1.0: never a new build beside a build in use (section 44: the update's own work fetches it, with no lease) */
    const int update = !pick_from_disk(c, &in_use) && rec_state(c, in_use.build) == REC_INSTALLED;
    if (!update && !pick_from_config(c, &p) && rec_state(c, p.build) == REC_DOWNLOADING) {
      snprintf(build, 41, "%s", p.build);
      found = 1; /* 38.3 item 4: no owed record, no manifest kept */
    }
  }
  free(names);
  free(dir);
  return found;
}
int tf__store_owed(TfClient *c) {
  char b[41];
  TfJson *j = NULL;
  const int owed = c && !*tf__client_gate(c) && !tf__client_purge_owed(c) && owed_find(c, b, &j);
  tf_json_free(j);
  return owed;
}
static int resume_one(TfClient *c, volatile int *cancel, void (*progress)(void *, long long, long long), void *user);
int tf__store_resume(TfClient *c, volatile int *cancel, void (*progress)(void *, long long, long long), void *user) {
  tf__clear_error();
  /* 38.5: every owed download, one after another in 38.5 item 3's order; the first that fails ends the start's resume
   * (its record stays for the next) */
  for (int round = 0; round < 8; ++round) {
    if (!c || *tf__client_gate(c) || tf__client_purge_owed(c) || (cancel && *cancel)) return 0; /* 38.5 item 1 */
    const int rc = resume_one(c, cancel, progress, user);
    if (rc != 1) return rc < 0 ? 0 : rc;
  }
  return 0;
}
/* one owed download: 1 when it ended ready (look for the next), -1 when none is owed, else its error */
static int resume_one(TfClient *c, volatile int *cancel, void (*progress)(void *, long long, long long), void *user) {
  char build[41];
  TfJson *rec = NULL;
  if (!owed_find(c, build, &rec)) return -1;
  /* a copy: the record is freed once its download ends, and its kind names the record removed then */
  char kind[16];
  snprintf(kind, sizeof kind, "%s", rec && tf_json_str(tf_json_get(rec, "kind")) ? tf_json_str(tf_json_get(rec, "kind")) : "first_install");
  const int cpu_set = !strcmp(kind, "first_install");
  char role[33] = "", rctx[33] = "";
  if (rec && tf_json_str(tf_json_get(rec, "role"))) snprintf(role, sizeof role, "%s", tf_json_str(tf_json_get(rec, "role")));
  if (rec && tf_json_str(tf_json_get(rec, "context"))) snprintf(rctx, sizeof rctx, "%s", tf_json_str(tf_json_get(rec, "context")));
  Pick cfg;
  const int have_cfg = !pick_from_config(c, &cfg);
  /* 38.5 item 6: the config in force names another build: the owed download of the old one ends (its files go once the
   * new build is in place: the prune), and the app's download of the CPU set moves to the new build, as a first download
   * of it; another context's or the reference data's comes again when the new build is first used */
  if (have_cfg && strcmp(cfg.build, build)) {
    owed_remove_k(c, build, kind, !strcmp(kind, "context") ? rctx : role);
    tf_json_free(rec);
    if (!cpu_set) return 1;
    TfFetch f;
    memset(&f, 0, sizeof f);
    char dir[1024];
    const int rc = tf__store_fetch(c, &f, dir, sizeof dir, NULL);
    return rc ? rc : 1;
  }
  Pick p;
  memset(&p, 0, sizeof p);
  if (rec) {
    snprintf(p.build, sizeof p.build, "%s", build);
    snprintf(p.repo, sizeof p.repo, "%s", tf_json_str(tf_json_get(rec, "repo")));
    snprintf(p.folder, sizeof p.folder, "%s", tf_json_str(tf_json_get(rec, "folder")));
    snprintf(p.version, sizeof p.version, "%s", tf_json_str(tf_json_get(rec, "version")) ? tf_json_str(tf_json_get(rec, "version")) : "");
    if (have_cfg) snprintf(p.key_id, sizeof p.key_id, "%s", cfg.key_id);
  } else if (have_cfg) {
    p = cfg;
  } else {
    return 0;
  }
  /* 4.1.0 (44.2 item 1, 38.5 item 6): the CPU set of a build that is not the build in use while one is installed is a new
   * build: section 44's rules fetch it (tf__store_update), with no lease and no install; an earlier SDK's record of it stays
   * for them. Another build's lease would also take the Core's lease from an open Model: such a download waits */
  {
    Pick in_use;
    if ((cpu_set && !pick_from_disk(c, &in_use) && rec_state(c, in_use.build) == REC_INSTALLED && strcmp(in_use.build, p.build)) ||
        other_build_open(c, p.build)) {
      tf_json_free(rec);
      return 0;
    }
  }
  const char *ctx = rctx[0] ? rctx : cpu_set ? "c16_l64" : NULL;
  char out_dir[1024];
  fill_open(c, &p, out_dir, sizeof out_dir, NULL, g_keep);
  TfDownload d = tf__download_defaults();
  char hint[512] = "";
  d.base_hint = tf__pm_base(tf__pm_existing(c), p.build, hint, sizeof hint) ? hint : NULL;
  d.key = tf__client_key(c);
  d.repo = p.repo;
  d.revision = p.build;
  d.folder = p.folder;
  d.dest = out_dir;
  d.contexts = ctx;
  d.only_role = !strcmp(kind, "reference") && role[0] ? role : NULL;
  d.trusted_key_hex = tf__client_model_key(c);
  d.want_version = p.version[0] ? p.version : NULL;
  d.check_build = 1;
  d.progress = progress; /* 38.5 item 7: a call that joins the resume reports its progress */
  d.user = user;
  const char *mt = rec ? tf_json_str(tf_json_get(rec, "manifest")) : NULL;
  d.manifest_text = mt;
  d.manifest_n = mt ? strlen(mt) : 0;
  long long fetched = 0, kept = 0;
  int resumed = 0;
  double first = 0;
  d.fetched = &fetched;
  d.resumed = &resumed;
  d.first_byte_at = &first;
  d.kept = &kept;
  d.client = c;
  d.cancel = cancel ? cancel : tf__client_cancel_flag(c);
  d.quiet_unreached = 1; /* a start with no network counts nothing: the resume waits for the next start */
  Hook hk = {c, out_dir, p.build, p.key_id[0] ? p.key_id : NULL, p.repo, p.folder, p.version, ctx ? ctx : "", cpu_set ? NULL : kind,
             d.only_role};
  d.want_key_id = p.key_id[0] ? p.key_id : NULL;
  d.after_manifest = hook_lease; /* 38.5: the lease beside the resume (18.4.1 step 4), never before it */
  d.install = hook_install;
  d.hook_user = &hk;
  d.want_recited = !d.only_role && want_recited(c);
  int rc = tf__download_model(&d);
  tf_json_free(rec);
  /* 4.1.0: a download whose install waits for a take (TF__ERR_NOT_NOW) came whole: counted as ended ready when bytes came,
   * never failed; its record stays, so the next start or the app's fetch installs it */
  const int not_now = rc == TF__ERR_NOT_NOW;
  if (not_now) {
    tf__clear_error();
    if (fetched > 0) tf__client_count_download(c, p.version, p.build, fetched, 1, resumed);
    return 0;
  }
  /* no byte came (no network at this start, or the call ended at once): nothing is counted; the owed download waits */
  if (rc && fetched == 0 && first <= 0) return rc;
  if (rc || fetched > 0) tf__client_count_download(c, p.version, p.build, fetched, rc == 0, resumed);
  /* 38.8: continued at the Client's start, the kept bytes it used, and the time from the Client's creation to the first
   * byte of the first resumed request */
  if (kept > 0 || fetched > 0) {
    tf__client_count_continuity(c, p.version, p.build, "continued.start", 1);
    if (kept > 0) tf__client_count_continuity(c, p.version, p.build, "resumed_kb", kept / 1000);
    if (first > 0) tf__client_count_continuity(c, p.version, p.build, "resume_ms", (long long)((first - tf__client_created_at(c)) * 1000.0));
  }
  if (*tf__client_gate(c)) {
    tf__client_purge_models(c);
    return tf__fail_gate(c);
  }
  if (rc) return rc;
  if (!cpu_set) { /* another context's files or the reference data: in place beside the installed build */
    owed_remove_k(c, p.build, kind, !strcmp(kind, "context") ? rctx : role);
    return 1;
  }
  if (rec_write(c, p.build, "installed")) return rec_failed();
  owed_remove(c, p.build);
  write_current(c, &p); /* a first install (a new build beside a build in use never comes here) */
  return 1;
}

int tf__store_fetch_role(TfClient *c, const TfModel *m, const char *context, const char *role) {
  if (!c || !m) return tf__fail(TF_ERR_INVALID_ARGUMENT, "no client");
  /* the Model came from this store: its folder is models/<build> and current.json (or the config) names its repo */
  Pick p;
  if (pick_from_disk(c, &p) || strcmp(p.build, tf_model_build(m))) {
    if (pick_from_config(c, &p) || strcmp(p.build, tf_model_build(m)))
      return tf__fail(role ? TF_ERR_REFERENCE_MISSING : TF_ERR_MODEL_MISSING, "the files of %s are not on this device",
                      context ? context : role ? role : "the model");
  }
  TfDownload d = tf__download_defaults();
  char hint[512] = "";
  d.base_hint = tf__pm_base(tf__pm_existing(c), p.build, hint, sizeof hint) ? hint : NULL;
  d.key = tf__client_key(c);
  d.repo = p.repo;
  d.revision = p.build;
  d.folder = p.folder;
  d.dest = tf__model_dir(m);
  d.contexts = context;
  d.only_role = role;
  d.trusted_key_hex = tf__client_model_key(c);
  d.client = c;
  d.cancel = tf__client_cancel_flag(c);
  d.want_version = p.version;
  d.check_build = 1;
  /* 4.0.5 (38.3): another context's files and the reference data are owed downloads too */
  const char *kind = role ? "reference" : "context";
  Hook hk = {c, tf__model_dir(m), p.build, p.key_id[0] ? p.key_id : NULL, p.repo, p.folder, p.version, context ? context : "", kind, role};
  d.want_key_id = hk.key_id;
  d.after_manifest = hook_lease;
  d.install = hook_install;
  d.hook_user = &hk;
  d.want_recited = !role && want_recited(c);
  const int rc = tf__download_model(&d);
  if (!rc) owed_remove_k(c, p.build, kind, role ? role : context);
  return rc; /* 4.1.0: TF__ERR_NOT_NOW, its install waits for a take: the owed record stays until it is done */
}
void tf__store_owed_done(TfClient *c, const char *build, const char *role) { owed_remove_k(c, build, "reference", role); }

/* On the Client's timer: the Core's tick and the lease's refresh. 4.1.0: the refresh renews the lease the Core holds, never
 * another build's: the build of an open Model, else the build in use when the Core holds its lease; with neither nothing
 * is renewed (4.0 renewed the build in use whatever the Core held, and took the lease from a prefetched update) */
void tf__store_tick(TfClient *c) {
  Pick p;
  TfPm *hp = tf__pm_if_made(c);
  char held[41] = "";
  tf__pm_lease_build(hp, held);
  const int in_use = !pick_from_disk(c, &p) && rec_state(c, p.build) == REC_INSTALLED;
  /* 44.5 items 2 and 3: another build's lease left in the Core outside any window (a put-back the Core or the server
   * refused) while no Model of that build is open: the build in use's goes back, its kept lease or, within its row, a
   * request */
  if (hp && in_use && held[0] && strcmp(held, p.build) && !tf__pm_live_has(hp, held) && !tf__pm_window_on(hp)) {
    put_back(c, hp, &p, 1);
    tf__pm_lease_build(hp, held);
  }
  char target[41] = "";
  if (held[0] && tf__pm_live_has(hp, held)) snprintf(target, sizeof target, "%s", held);
  else if (!tf__pm_live_first(hp, target) && in_use && !strcmp(held, p.build)) snprintf(target, sizeof target, "%s", held);
  if (!target[0]) {
    tf__pm_tick(c, NULL, NULL);
    tf__clear_error();
    return;
  }
  char *dir = models_dir(c), *bd = dir ? tf_path_join(dir, target) : NULL;
  tf__pm_tick(c, bd, target);
  free(bd);
  free(dir);
  tf__clear_error();
}

typedef struct {
  char version[24], build[41];
  long long bytes;
} Entry;
static int cmp_entry(const void *a, const void *b) {
  const Entry *x = (const Entry *)a, *y = (const Entry *)b;
  const int v = tf__version_cmp(x->version, y->version);
  return v ? v : strcmp(x->build, y->build);
}
/* What the SDK holds on disk (the vectors README section 11): {"models":[{"version","build","bytes"}],
 * "sharingQueueBytes":n}: one entry per model build on disk with the bytes of its files, ordered by version then
 * build; the bytes of the sharing queue. The version of a build is its manifest's, or while it is still being
 * fetched the one the config named (the folder's marker). */
char *tf__store_json(TfClient *c, long long *models_out, long long *sharing_out) {
  char *dir = models_dir(c);
  char (*names)[256] = (char (*)[256])malloc(64 * 256);
  const int n = dir && names ? tf__list_dir(dir, names, 64) : 0;
  Entry *v = (Entry *)calloc(65, sizeof(Entry));
  int nv = 0;
  long long models = 0;
  for (int i = 0; v && i < n; ++i) {
    if (!is_build(names[i])) continue;
    char *bd = tf_path_join(dir, names[i]), *mf = bd ? tf_path_join(bd, "manifest.json") : NULL, *mk = bd ? tf_path_join(bd, "version") : NULL;
    char *text = NULL, *mark = NULL;
    size_t tn = 0, mn = 0;
    TfJson *j = mf && !tf_read_file(mf, &text, &tn) ? tf_json_parse(text, tn, NULL) : NULL;
    const char *ver = tf_json_str(tf_json_get(j, "version"));
    if (!ver && mk && !tf_read_file(mk, &mark, &mn)) ver = mark;
    if (tf__is_model_version(ver)) {
      snprintf(v[nv].version, sizeof v[nv].version, "%s", ver);
      snprintf(v[nv].build, sizeof v[nv].build, "%s", names[i]);
      v[nv].bytes = tf__dir_bytes(bd);
      models += v[nv].bytes;
      nv++;
    }
    tf_json_free(j);
    free(text);
    free(mark);
    free(mk);
    free(mf);
    free(bd);
  }
  if (v) qsort(v, (size_t)nv, sizeof *v, cmp_entry);
  free(names);
  free(dir);
  const long long sharing = tf__share_bytes(c);
  TfBuf b;
  tf_buf_init(&b);
  tf_buf_puts(&b, "{\"models\":[");
  for (int k = 0; k < nv; ++k)
    tf_buf_printf(&b, "%s{\"version\":\"%s\",\"build\":\"%s\",\"bytes\":%lld}", k ? "," : "", v[k].version, v[k].build, v[k].bytes);
  tf_buf_printf(&b, "],\"sharingQueueBytes\":%lld}", sharing);
  free(v);
  if (models_out) *models_out = models;
  if (sharing_out) *sharing_out = sharing;
  return tf_buf_take(&b);
}

/* SPEC 15.3: the removal a refusal brings. Everything under models/: the build folders with
 * their partial downloads, the install records, current.json. Nothing else of the storage folder. Called with
 * no Model open (tf__client_purge_models sees to that); when the folder is gone nothing is owed any more, and a
 * removal that fails stays owed: it is tried again at the next start and the next refusal. Sets no error. */
int tf__store_purge_fail_test;
void tf__store_purge(TfClient *c) {
  if (!*tf__client_gate(c) && !tf__client_purge_owed(c)) return;
  char *dir = models_dir(c);
  const int gone = dir && !tf__store_purge_fail_test && tf__remove_tree(dir) == 0;
  free(dir);
  if (gone) tf__pm_leases_drop(tf__pm_if_made(c)); /* 4.1.0: no lease of a removed build is kept */
  tf__client_purge_set(c, !gone);
}

/* removes the model files: every build folder and current.json. Never the consent state or the sharing queue. */
int tf__store_remove(TfClient *c) {
  char *dir = models_dir(c);
  if (!dir) return tf__fail(TF_ERR_ENGINE_FAILED, "out of memory");
  const int rc = tf__remove_tree(dir);
  free(dir);
  if (!rc) tf__pm_leases_drop(tf__pm_if_made(c)); /* 4.1.0: no lease of a removed build is kept */
  return rc ? tf__fail(TF_ERR_STORAGE_FAILED, "the model files cannot be removed (close the Model first)") : 0;
}

/* tests (section 50 vectors): the install record of a build, as a whole download writes it */
int tf__store_test_installed(TfClient *c, const char *build) { return rec_write(c, build, "installed"); }

/* the build on disk, for the diagnosis: version and build copied out, 1 when there is one */
int tf__store_current(TfClient *c, char version[24], char build[41]) {
  Pick p;
  if (pick_from_disk(c, &p) || rec_state(c, p.build) != REC_INSTALLED) return 0;
  snprintf(version, 24, "%s", p.version);
  snprintf(build, 41, "%s", p.build);
  return 1;
}
