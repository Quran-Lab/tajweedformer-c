/* The protected model on the Client's side (PROTECTED_MODEL.md 18.4): one closed Core per Client (qlc_core), the
 * install's keys (tf_ikey.c), the platform table (tf_platform.c), and the lease's network half.
 *
 *   attest   POST /v1/attest with the developer key: {platform, bundle_id, install_key, install_sign_key,
 *            install_sig, install_hw} (18.4.3). Desktop sends no challenge (the server refuses one without an
 *            attestation), so install_sig is the Core's qlc_attest_sig over "quranlab-attest 1\n-\n<install hash>\n".
 *            A NEW agreement key at every attest: the Core is made again for the pending key, signs, and on a 200
 *            the key is committed with the certificate; on any failure the new key is deleted and the old kept.
 *            The answer's token becomes the Client's app token.
 *   lease    GET /v1/attest/challenge with the app token, qlc_lease_ask, POST /v1/model-key (18.4.4), and the
 *            answer's binary lease into qlc_lease_accept with the signed manifest and the build (18.4.5). The answer's
 *            certificate is kept; its `base` is where the build's containers are (the 4.0 config names none), kept
 *            with the build in <storage>/install/lease.json so a later launch reads the files from there too.
 *   piece    The answer's data piece (18.6.7, R9) goes to qlc_lease_piece AFTER qlc_lease_accept, as the Core's
 *            interface says (quranlab-core cd24aa3: "Hand it over after qlc_lease_accept: it is in force from the
 *            next qlc_lease_ask"). The Core marks the piece in force at an accept as the last good one; a piece
 *            handed before the accept would be marked good before any proof under it was checked, and a refused
 *            proof under it could then never go back (the contract's 18.4.5 says "before": reported).
 *   refusals 18.4.10: every refusal body of this route goes to the Core (qlc_refusal_accept). A stop counts only when
 *            the Core verifies its signature (QLC_E_STOPPED); then the Client's refusal is remembered and the models
 *            removed, as 15.3. An unsigned stop here is a failed request, nothing more. Any other refusal while a new
 *            data piece is in force sends the Core back to its last good piece (18.6.7); a proof refused under a
 *            piece (403 lease_integrity_failed, why core) is asked once more, under that last good piece.
 *            install_cert_invalid: attest again, repeat once. challenge_invalid: a new challenge, repeat once.
 *            invalid_token without a reason: the Client renews the token and repeats once (tf_client.c). 429, 5xx
 *            and a redirect are never refusals: try later. The rest as the table says.
 *   refresh  qlc_tick on the Client's timer; when the Core says the refresh is due, a new lease in the background,
 *            retried after 1, 5 and 30 minutes, then 2 and 4 hours, then every 6 hours (18.4.7). A valid lease never
 *            waits for a refresh; a model already open keeps running when its lease ends (15.3).
 *   grace    18.4.7.1: every attempt that brings no lease is told to the Core (qlc_lease_attempt) by how it ended, read
 *            from the answer the attempt's last request got (tf__http_answer): refused for a 4xx other than 429 whose
 *            body is JSON with an `error` string, after 18.4.10's retries inside the attempt; unreachable for anything
 *            else (no answer, a stall, a 5xx, a 429, a redirect, a 4xx that is not the API's, a 2xx that is not a
 *            lease the Core accepts). An attempt that asked nothing of the server is not told, nor a verified stop (the
 *            Core cleared the lease). Past exp the Core opens the lease it holds for 24 hours more while an attempt
 *            ended unreachable and none refused; a model open past exp makes an attempt first and waits at most 10 s
 *            for it (a request still out then is cut: unreachable, and the Client's timer asks again at its next
 *            tick), and an unreachable outcome of this process less than a minute old serves it without a new one.
 *            Each open in grace is a silent report (lease, grace) with the status and reason that ended the attempt.
 *
 * Desktop installs are the unattested class: the server gives them `att none` certificates and 24-hour leases, and
 * never accelerator programs (18.4.7, 18.10 question 13). A TPM key changes only `hw` in the certificate. */
#ifndef _CRT_SECURE_NO_WARNINGS
#define _CRT_SECURE_NO_WARNINGS
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "tf_internal.h"
#include "tf_thread.h"

void tf_b64url(const uint8_t *in, size_t n, char *out);

struct TfPm {
  TfMutex lock;
  TfIkey *ik;
  TfPlat *plat;
  qlc_core *core;
  int refs;           /* the Client, and each open Core model */
  int open_models;
  int client_gone;
  char build[41];     /* the build of the lease this install last had accepted (lease.json) */
  char base[512];     /* where that build's containers are (the lease answer's base; lease.json) */
  char *rec;          /* <storage>/install/lease.json */
  char *row;          /* 4.0.2 (18.4.7.3 item 5): <storage>/install/lease_row.json, the row of failures kept */
  long long next_try; /* the background refresh's next attempt (unix s) */
  int fails;          /* 18.4.7.3: the failed attempts in a row, kept across restarts; a lease accepted or a stop ends it */
  int route_off;      /* the lease route answered 404 not_found in this launch */
  char *dir;          /* 4.0.2: the storage folder; one host per folder in the process (the registry below) */
  long long lease_iat; /* 4.0.2: the server's issue time of the lease in lease.json (0: not known) */
  int open_err;       /* why the key store or the Core could not be made (0 when they were) */
  TfModel *holder;    /* 4.0.3: the Model of the folder that has the Core's one open model, or is opening it (tf_model.c) */
  /* 4.1.0: the builds of the folder's Models that are open (from tf__model_open to their close), and how many of each:
   * a new build's trial opens its model only while none is open (tf__pm_trial_take, UPDATE_41.md 44.3) */
  struct {
    char build[41];
    int n;
  } live[TF_PM_LIVE];
  /* 4.1.0 (UPDATE_41.md): the update's state of this host in the process */
  int upd_started;     /* the work of a start (44.4 Failed item 1, 44.5 item 2) is done */
  int trial;           /* a trial's open, warm chunk and close run: no other open of the folder starts (slot_take waits) */
  int win_active;      /* a window (44.1) runs: the update leased, or is leasing, a build other than the build in use */
  int win_abort;       /* a take started (44.7 item 2) or an app's open came (44.3): the window ends at once */
  int win_other;       /* the Core accepted another build's lease in it, and the build in use's is not back yet */
  char win_keep[41];   /* the build in use, whose kept lease goes back */
  char fresh[41];      /* 44.1: the build whose device forms this process's trial install made, until that trial ends */
  char kept_bad[41];   /* 44.5 item 1: the build whose last kept lease could not be written: kept for no window */
  struct {
    char build[41];
    long long at;
  } good[4];           /* 44.6 item 5: when each build last had a good lease (in memory; install/lease_good.json on disk) */
  /* 18.4.7.1, this process's lease attempts */
  TfCond cv;           /* an attempt ended */
  int attempting;      /* attempts running now */
  double att_end;      /* when the last attempt that brought no lease ended (tf__now_s), 0 for none */
  int att_unreachable; /* it ended unreachable */
  int att_code;        /* the code a call failed with for it */
  int att_status;      /* the status of the answer that ended it, 0 for none */
  char att_reason[33]; /* its 24.3 reason (a token of up to 32: lease_unavailable is 17) */
};
double tf__lease_wait_s = 10, tf__lease_reuse_s = 60;

static long long now_s(void) { return tf__now_override ? tf__now_override : (long long)time(NULL); }

/* A model folder named by a lease answer is used only on Quran Lab's own hosts, over https (as the Apple SDK): from
 * 4.0.1 a host of the allow-list of ENDPOINTS_40.md 28.1 (quranlab.ai, tajweedformer.com, quran-lab.com; 4.0.0 took
 * *.quranlab.ai only), a path that starts and ends with '/', printable ASCII, at most 511 characters, no port, user,
 * query, fragment, backslash, space or ".." (28.4). Its path is the folder every model request of the build asks the
 * models hosts for. */
static int base_ok(const char *b) { return tf__ep_base_parts(b, NULL, NULL, 0) || (b && strlen(b) < 512 && tf__lease_test_base && !strncmp(b, tf__lease_test_base, strlen(tf__lease_test_base))); }

/* lease.json: {"build":"<40 hex>","base":"<the answer's base>"}, the lease the Core holds. Data only: the Core checks
 * its own lease's build at install and open, so a changed record can only cost a refused install or a new lease. */
static void rec_load(TfPm *p) {
  char *text = NULL;
  size_t n = 0;
  TfJson *j = p->rec && !tf_read_file(p->rec, &text, &n) ? tf_json_parse(text, n, NULL) : NULL;
  const char *b = tf_json_str(tf_json_get(j, "build")), *u = tf_json_str(tf_json_get(j, "base"));
  const TfJson *iat = tf_json_get(j, "iat");
  if (b && strlen(b) == 40 && strspn(b, "0123456789abcdef") == 40) {
    snprintf(p->build, sizeof p->build, "%s", b);
    if (u && (base_ok(u) || tf__lease_test_base) && strlen(u) < sizeof p->base) snprintf(p->base, sizeof p->base, "%s", u);
    p->lease_iat = iat && iat->type == TJ_NUM && iat->num > 0 ? (long long)iat->num : 0;
  }
  tf_json_free(j);
  free(text);
}
/* the issue time of the lease lease.json holds now (0: none, or not known) */
static long long rec_iat_now(const TfPm *p) {
  char *text = NULL;
  size_t n = 0;
  TfJson *j = p->rec && !tf_read_file(p->rec, &text, &n) ? tf_json_parse(text, n, NULL) : NULL;
  const TfJson *iat = tf_json_get(j, "iat");
  const long long v = tf_json_str(tf_json_get(j, "build")) && iat && iat->type == TJ_NUM && iat->num > 0 ? (long long)iat->num : 0;
  tf_json_free(j);
  free(text);
  return v;
}
/* 18.4.7.3 item 5 (4.0.2): the row of failures and its next attempt, kept across restarts; a next attempt more than
 * 21600 s ahead of the clock at start (a clock that moved back) is read as now */
static long long now_s(void);
static void row_load(TfPm *p) {
  char *text = NULL;
  size_t n = 0;
  TfJson *j = p->row && !tf_read_file(p->row, &text, &n) ? tf_json_parse(text, n, NULL) : NULL;
  const TfJson *f = tf_json_get(j, "fails"), *t = tf_json_get(j, "next_try");
  if (f && f->type == TJ_NUM && f->num >= 1 && f->num <= 100 && t && t->type == TJ_NUM && t->num > 0) {
    p->fails = (int)f->num;
    p->next_try = (long long)t->num > now_s() + 21600 ? now_s() : (long long)t->num;
  }
  tf_json_free(j);
  free(text);
}
static void row_save(TfPm *p) {
  if (!p->row) return;
  if (!p->fails) {
    remove(p->row);
    return;
  }
  char t[96];
  const int n = snprintf(t, sizeof t, "{\"fails\":%d,\"next_try\":%lld}\n", p->fails, p->next_try);
  tf_write_file(p->row, t, (size_t)n);
}
/* Under the host's lock (one host per folder in the process: the folder's lock). A clear (a verified stop, a refusal,
 * the models removed: no build) always goes; a lease is never replaced by one the server issued earlier (4.0.2) */
static void rec_write(TfPm *p, int force) {
  if (!p->rec) return;
  if (!p->build[0]) {
    remove(p->rec);
    return;
  }
  const long long kept = rec_iat_now(p);
  if (!force && kept > 0 && p->lease_iat > 0 && p->lease_iat < kept) return;
  TfBuf b;
  tf_buf_init(&b);
  tf_buf_printf(&b, "{\"build\":\"%s\",\"base\":", p->build);
  tf_buf_json_str(&b, p->base);
  if (p->lease_iat > 0) tf_buf_printf(&b, ",\"iat\":%lld", p->lease_iat);
  tf_buf_puts(&b, "}\n");
  if (b.p) tf_write_file(p->rec, b.p, b.n);
  tf_buf_free(&b);
}
static void rec_save(TfPm *p) { rec_write(p, 0); }

/* ------------------------------------------------------------------ 4.1.0: each build's last accepted lease
 * <storage>/install/leases/<build>.json: {"build","base","iat","lease"} (the lease as its answer gave it, base64: it opens
 * only with this install's key, as the Core's saved state holds it). The Core holds one lease and accepts any lease that
 * is valid at its clock for its build's signed manifest (quranlab-core core.c qlc_lease_accept has no replay check), so
 * a build whose lease another build took (an update's download, its trial) gets its own back with no request: swapping
 * the Core between builds needs the network only once a kept lease is past its time. A verified stop removes every kept
 * lease (accepting one would take the Core out of its stop), and so does the models' removal (tf__pm_leases_drop). */
static char *kept_dir(const TfPm *p) {
  char *inst = p->dir ? tf_path_join(p->dir, "install") : NULL, *d = inst ? tf_path_join(inst, "leases") : NULL;
  free(inst);
  return d;
}
static char *kept_path(const TfPm *p, const char *build) {
  char name[64], *d = kept_dir(p);
  snprintf(name, sizeof name, "%.40s.json", build);
  char *f = d ? tf_path_join(d, name) : NULL;
  free(d);
  return f;
}
/* 0 when the record is on the disk, -1 when it could not be written (44.5 item 1: then that build's lease counts as not
 * kept, and no window may take it out of the Core) */
static int kept_save(TfPm *p, const char *build, const char *base, long long iat, long long exp, const char *lease64) {
  char *d = kept_dir(p), *f = kept_path(p, build);
  TfBuf b;
  tf_buf_init(&b);
  tf_buf_printf(&b, "{\"build\":\"%.40s\",\"base\":", build);
  tf_buf_json_str(&b, base ? base : "");
  tf_buf_printf(&b, ",\"iat\":%lld,\"exp\":%lld,\"lease\":", iat, exp);
  tf_buf_json_str(&b, lease64);
  tf_buf_puts(&b, "}\n");
  const int rc = d && f && b.p && !b.oom && !tf_mkdirs(d) && !tf_write_file_sync(f, b.p, b.n) ? 0 : -1;
  if (rc) snprintf(p->kept_bad, sizeof p->kept_bad, "%.40s", build);
  else if (!strcmp(p->kept_bad, build)) p->kept_bad[0] = 0;
  tf_buf_free(&b);
  free(f);
  free(d);
  return rc;
}
void tf__pm_leases_drop(TfPm *p) {
  char *d = p ? kept_dir(p) : NULL;
  if (d) tf__remove_tree(d);
  free(d);
}
/* the kept leases of builds whose folder is gone (pruned, or never installed) go too */
void tf__pm_leases_tidy(TfPm *p) {
  char *d = p ? kept_dir(p) : NULL, *models = p && p->dir ? tf_path_join(p->dir, "models") : NULL;
  char (*names)[256] = (char (*)[256])malloc(64 * 256);
  const int n = d && models && names ? tf__list_dir(d, names, 64) : 0;
  for (int i = 0; i < n; ++i) {
    char build[41];
    snprintf(build, sizeof build, "%.40s", names[i]);
    char *bd = tf_path_join(models, build), *mf = bd ? tf_path_join(bd, "manifest.json") : NULL;
    if (mf && !tf_file_exists(mf)) {
      char *f = tf_path_join(d, names[i]);
      if (f) remove(f);
      free(f);
    }
    free(mf);
    free(bd);
  }
  free(names);
  free(models);
  free(d);
}
int tf__pm_restores; /* tests: kept leases the Core accepted again */
/* the build's kept lease into the Core again (no request), under the host's lock: 0 when the Core took it, -1 when there
 * is none or the Core refuses it (past its time, another install's) */
static int kept_restore(TfPm *p, const char *build) {
  char *f = kept_path(p, build), *text = NULL, *models = p->dir ? tf_path_join(p->dir, "models") : NULL;
  char *bd = models ? tf_path_join(models, build) : NULL, *mp = bd ? tf_path_join(bd, "manifest.json") : NULL, *mt = NULL;
  size_t n = 0, mn = 0;
  TfJson *j = f && !tf_read_file(f, &text, &n) ? tf_json_parse(text, n, NULL) : NULL;
  const char *b = tf_json_str(tf_json_get(j, "build")), *l64 = tf_json_str(tf_json_get(j, "lease")), *base = tf_json_str(tf_json_get(j, "base"));
  const TfJson *iat = tf_json_get(j, "iat");
  int rc = -1;
  uint8_t lease[4096];
  const int ln = b && !strcmp(b, build) && l64 && strlen(l64) < 5400 ? tf_base64_decode(l64, lease, sizeof lease) : -1;
  if (ln > 0 && mp && !tf_read_file(mp, &mt, &mn)) {
    int64_t exp = 0, ra = 0;
    tf__plat_set_build(p->plat, bd);
    if (qlc_lease_accept(p->core, lease, (size_t)ln, mt, mn, build, &exp, &ra) == QLC_OK) {
      snprintf(p->build, sizeof p->build, "%s", build);
      p->base[0] = 0;
      if (base && strlen(base) < sizeof p->base) snprintf(p->base, sizeof p->base, "%s", base);
      p->lease_iat = iat && iat->type == TJ_NUM && iat->num > 0 ? (long long)iat->num : 0;
      rec_write(p, 1); /* lease.json names the lease the Core holds, an older one too */
      tf__pm_restores++;
      rc = 0;
    }
  }
  memset(lease, 0, sizeof lease);
  free(mt);
  free(mp);
  free(bd);
  free(models);
  tf_json_free(j);
  free(text);
  free(f);
  return rc;
}
/* the same under the host's lock, taken here, and the Core's status after it into *s */
static int kept_restore_locked(TfPm *p, const char *build, qlc_lease_status *s) {
  tf_mutex_lock(&p->lock);
  const int rc = kept_restore(p, build);
  qlc_tick(p->core, s);
  tf_mutex_unlock(&p->lock);
  return rc;
}
/* 4.1.0: the Core holds `build`'s lease again when it does not: its kept lease, never a request. 0 when the Core holds a
 * valid lease of it now, -1 when not (none kept, past its time, a stop) */
int tf__pm_lease_restore(TfPm *p, const char *build) {
  if (!p || !build || !*build) return -1;
  qlc_lease_status s;
  tf_mutex_lock(&p->lock);
  qlc_tick(p->core, &s);
  const int rc = s.valid && !strcmp(p->build, build) ? 0 : s.stopped ? -1 : kept_restore(p, build);
  tf_mutex_unlock(&p->lock);
  return rc;
}
/* 4.1.0 (44.1, 44.3): the kept lease of `build` is valid at the Core's clock (max(now, iat) < exp, as the Core's accept
 * checks it): 1, else 0 (none kept, no exp kept with it, past it) */
static int kept_valid_locked(TfPm *p, const char *build) {
  char *f = kept_path(p, build), *text = NULL;
  size_t n = 0;
  TfJson *j = f && !tf_read_file(f, &text, &n) ? tf_json_parse(text, n, NULL) : NULL;
  const char *b = tf_json_str(tf_json_get(j, "build"));
  const TfJson *iat = tf_json_get(j, "iat"), *exp = tf_json_get(j, "exp");
  qlc_lease_status s;
  qlc_tick(p->core, &s);
  const long long now = (long long)s.now, i = iat && iat->type == TJ_NUM ? (long long)iat->num : 0;
  const int ok = b && !strcmp(b, build) && strcmp(p->kept_bad, build) && tf_json_str(tf_json_get(j, "lease")) && exp && exp->type == TJ_NUM &&
                 !s.stopped && (now > i ? now : i) < (long long)exp->num;
  tf_json_free(j);
  free(text);
  free(f);
  return ok;
}
int tf__pm_kept_valid(TfPm *p, const char *build) {
  if (!p || !build || !*build) return 0;
  tf_mutex_lock(&p->lock);
  const int ok = kept_valid_locked(p, build);
  tf_mutex_unlock(&p->lock);
  return ok;
}
/* the Core holds a valid lease of `build` */
int tf__pm_holds(TfPm *p, const char *build) {
  if (!p || !build || !*build) return 0;
  qlc_lease_status s;
  tf_mutex_lock(&p->lock);
  qlc_tick(p->core, &s);
  const int held = s.valid && !s.stopped && !strcmp(p->build, build);
  tf_mutex_unlock(&p->lock);
  return held;
}
/* 44.5 item 2, the put-back: the build in use's kept lease into the Core again, its bytes, its manifest and its build, and
 * nothing else (no time, no piece, no attempt told, nothing of its row). 0 when the Core took it (or holds it); else -1 */
int tf__pm_put_back(TfPm *p, const char *build) {
  if (!p || !build || !*build) return -1;
  qlc_lease_status s;
  tf_mutex_lock(&p->lock);
  qlc_tick(p->core, &s);
  const int rc = s.stopped ? -1 : s.valid && !strcmp(p->build, build) ? 0 : kept_restore(p, build);
  if (!rc && !strcmp(p->win_keep, build)) p->win_other = 0;
  tf_mutex_unlock(&p->lock);
  return rc;
}
/* a build's kept lease goes (44.4: a failed build's) */
void tf__pm_kept_drop(TfPm *p, const char *build) {
  char *f = p && build ? kept_path(p, build) : NULL;
  if (f) remove(f);
  free(f);
}
/* the folder a build's kept lease names (the files of its lease answer): 1 with it, else 0 */
int tf__pm_kept_base(TfPm *p, const char *build, char *out, size_t cap) {
  out[0] = 0;
  char *f = p && build ? kept_path(p, build) : NULL, *text = NULL;
  size_t n = 0;
  TfJson *j = f && !tf_read_file(f, &text, &n) ? tf_json_parse(text, n, NULL) : NULL;
  const char *b = tf_json_str(tf_json_get(j, "build")), *base = tf_json_str(tf_json_get(j, "base"));
  const int ok = b && !strcmp(b, build) && base && *base && strlen(base) < cap;
  if (ok) snprintf(out, cap, "%s", base);
  tf_json_free(j);
  free(text);
  free(f);
  return ok;
}

/* ------------------------------------------------------------------ 4.1.0 (UPDATE_41.md): the update's state
 * 44.4 Failed item 1, 44.5 item 2: the work of a start, once per host in the process (a host is made at a start, and lives
 * while a Client or a Model of the folder does) */
int tf__pm_update_start(TfPm *p) {
  if (!p) return 0;
  tf_mutex_lock(&p->lock);
  const int first = !p->upd_started;
  p->upd_started = 1;
  tf_mutex_unlock(&p->lock);
  return first;
}
/* the trial's open, warm chunk and close: taken only while no model of the folder is open and none is being opened (no
 * holder, no open model, no live Model); while it is on, a Model's open of the folder waits (tf_model.c slot_take) */
int tf__pm_trial_take(TfPm *p) {
  if (!p) return -1;
  tf_mutex_lock(&p->lock);
  /* 44.3: a window that an app's open or a take ended does not go on to the open */
  if (p->win_active && p->win_abort) {
    tf_mutex_unlock(&p->lock);
    return -2;
  }
  int live = 0;
  for (int i = 0; i < TF_PM_LIVE; ++i) live += p->live[i].n > 0;
  const int ok = !p->trial && !p->holder && p->open_models == 0 && !live;
  if (ok) p->trial = 1;
  tf_mutex_unlock(&p->lock);
  return ok ? 0 : -1;
}
/* the same condition, nothing taken */
int tf__pm_trial_free(TfPm *p) {
  if (!p) return 0;
  tf_mutex_lock(&p->lock);
  int live = 0;
  for (int i = 0; i < TF_PM_LIVE; ++i) live += p->live[i].n > 0;
  const int ok = !p->trial && !p->holder && p->open_models == 0 && !live;
  tf_mutex_unlock(&p->lock);
  return ok;
}
/* 44.6 item 4 in a trial: the Core refused the new build's open for another build's lease; its kept lease again (valid at the
 * Core's clock), whatever lease.json says, inside the window. 0 when the Core took it */
int tf__pm_kept_again(TfPm *p, const char *build) {
  if (!p || !build) return -1;
  tf_mutex_lock(&p->lock);
  int rc = -1;
  if (!(p->win_active && p->win_abort) && kept_valid_locked(p, build)) {
    rc = kept_restore(p, build);
    if (!rc && p->win_active) p->win_other = 1;
  }
  tf_mutex_unlock(&p->lock);
  return rc;
}
void tf__pm_trial_give(TfPm *p) {
  if (!p) return;
  tf_mutex_lock(&p->lock);
  p->trial = 0;
  tf_cond_signal(&p->cv);
  tf_mutex_unlock(&p->lock);
}
int tf__pm_trial_on(TfPm *p) { return p && p->trial; } /* under the host's lock */
/* waits (at most max_s) for a trial's open, warm chunk and close to end: 0 when none runs now */
int tf__pm_trial_wait(TfPm *p, double max_s) {
  if (!p) return 0;
  const double until = tf__now_s() + max_s;
  tf_mutex_lock(&p->lock);
  while (p->trial && tf__now_s() < until) tf_cond_wait_ms(&p->cv, &p->lock, 10);
  const int on = p->trial;
  tf_mutex_unlock(&p->lock);
  return on ? -1 : 0;
}
void tf__pm_fresh(TfPm *p, const char *build, int on) {
  if (!p || !build) return;
  tf_mutex_lock(&p->lock);
  if (on) snprintf(p->fresh, sizeof p->fresh, "%.40s", build);
  else if (!strcmp(p->fresh, build)) p->fresh[0] = 0;
  tf_mutex_unlock(&p->lock);
}
int tf__pm_fresh_is(TfPm *p, const char *build) {
  if (!p || !build) return 0;
  tf_mutex_lock(&p->lock);
  const int yes = p->fresh[0] && !strcmp(p->fresh, build);
  tf_mutex_unlock(&p->lock);
  return yes;
}
/* 44.1, 44.5: a window, which may lease a build other than `keep` (the build in use). -1 when one runs already */
int tf__pm_window_begin(TfPm *p, const char *keep) {
  if (!p) return -1;
  tf_mutex_lock(&p->lock);
  const int ok = !p->win_active;
  if (ok) {
    p->win_active = 1;
    p->win_abort = 0;
    p->win_other = 0;
    snprintf(p->win_keep, sizeof p->win_keep, "%s", keep ? keep : "");
  }
  tf_mutex_unlock(&p->lock);
  return ok ? 0 : -1;
}
/* the window ends: 1 when the Core still holds the other build's lease it accepted in it (the caller puts the build in
 * use's back, 44.5 item 2), 0 when nothing is to be put back (none was accepted: 44.5 item 4; or it is back already) */
int tf__pm_window_end(TfPm *p) {
  if (!p) return 0;
  tf_mutex_lock(&p->lock);
  const int other = p->win_active && p->win_other;
  p->win_active = p->win_abort = p->win_other = 0;
  tf_cond_signal(&p->cv);
  tf_mutex_unlock(&p->lock);
  return other;
}
int tf__pm_window_on(TfPm *p) {
  if (!p) return 0;
  tf_mutex_lock(&p->lock);
  const int on = p->win_active;
  tf_mutex_unlock(&p->lock);
  return on;
}
int tf__pm_window_aborted(TfPm *p) {
  if (!p) return 0;
  tf_mutex_lock(&p->lock);
  const int a = p->win_active && p->win_abort;
  tf_mutex_unlock(&p->lock);
  return a;
}
/* 44.7 item 2, 44.3: a take starts, or the app's open comes: the window ends at once. The build in use's kept lease goes
 * back now, before the take starts, when the window had another build's accepted (a local call); the window's own thread
 * then stops between files */
void tf__pm_window_stop(TfPm *p) {
  if (!p) return;
  tf_mutex_lock(&p->lock);
  /* 44.3: a trial in its open, warm chunk and close is not ended: the open (or the take) waits for it (slot_take), and its
   * window puts the lease back before it lets the slot go */
  if (p->win_active && !p->trial) {
    p->win_abort = 1;
    if (p->win_other && p->win_keep[0] && kept_restore(p, p->win_keep) == 0) p->win_other = 0;
  }
  tf_mutex_unlock(&p->lock);
}

/* 44.6 item 5, the lease floor: the time of a build's last good lease (a lease the Core accepted from an answer), in memory
 * and in install/lease_good.json ({"<build>": unix s}, the last 4 builds). A write that fails never lifts it; a value read
 * back from disk never lowers the one in memory */
#define TF_LEASE_FLOOR_S 1800
static char *good_path(const TfPm *p) {
  char *inst = p->dir ? tf_path_join(p->dir, "install") : NULL, *f = inst ? tf_path_join(inst, "lease_good.json") : NULL;
  free(inst);
  return f;
}
static long long good_mem(const TfPm *p, const char *build) {
  for (int i = 0; i < 4; ++i)
    if (!strcmp(p->good[i].build, build)) return p->good[i].at;
  return 0;
}
static void good_note(TfPm *p, const char *build, long long at) { /* under the host's lock */
  int k = 3;
  for (int i = 0; i < 4; ++i)
    if (!strcmp(p->good[i].build, build)) k = i;
  for (int i = k; i > 0; --i) p->good[i] = p->good[i - 1];
  snprintf(p->good[0].build, sizeof p->good[0].build, "%.40s", build);
  p->good[0].at = at;
  char *f = good_path(p);
  TfBuf b;
  tf_buf_init(&b);
  tf_buf_puts(&b, "{");
  for (int i = 0, n = 0; i < 4; ++i)
    if (p->good[i].build[0]) tf_buf_printf(&b, "%s\"%s\":%lld", n++ ? "," : "", p->good[i].build, p->good[i].at);
  tf_buf_puts(&b, "}\n");
  if (f && b.p && !b.oom) tf_write_file(f, b.p, b.n);
  tf_buf_free(&b);
  free(f);
}
/* 1 while `build` had a good lease less than TF_LEASE_FLOOR_S ago (memory, or the disk when later) */
static int good_recent(TfPm *p, const char *build) {
  long long at = good_mem(p, build);
  char *f = good_path(p), *text = NULL;
  size_t n = 0;
  TfJson *j = f && !tf_read_file(f, &text, &n) ? tf_json_parse(text, n, NULL) : NULL;
  const TfJson *v = tf_json_get(j, build);
  if (v && v->type == TJ_NUM && (long long)v->num > at) at = (long long)v->num;
  tf_json_free(j);
  free(text);
  free(f);
  const long long now = now_s();
  return at > 0 && now >= at && now - at < TF_LEASE_FLOOR_S;
}

/* the build whose lease the Core holds, as lease.json names it ("" for none) */
void tf__pm_lease_build(TfPm *p, char out[41]) {
  out[0] = 0;
  if (!p) return;
  tf_mutex_lock(&p->lock);
  snprintf(out, 41, "%s", p->build);
  tf_mutex_unlock(&p->lock);
}

/* qlc_detail's codes by name (qlcore.h QLC_D_*), for the messages */
static const char *lease_detail(int d) {
  switch (d) {
  case QLC_D_LEASE_FORMAT: return "format";
  case QLC_D_LEASE_SIGNATURE: return "signature";
  case QLC_D_LEASE_INSTALL: return "another install";
  case QLC_D_LEASE_RELEASE: return "another Core release";
  case QLC_D_LEASE_BUILD: return "another build";
  case QLC_D_LEASE_KEY_ID: return "another key id";
  case QLC_D_LEASE_MODEL: return "another model";
  case QLC_D_LEASE_EXPIRED: return "expired";
  case QLC_D_LEASE_OUTER_TAG: return "outer wrap";
  case QLC_D_LEASE_INNER_TAG: return "inner wrap";
  case QLC_D_LEASE_SITE: return "site";
  case QLC_D_LEASE_UNWRAP: return "unwrap";
  case QLC_D_LEASE_NO_ACCEL: return "no accelerator";
  default: return "other";
  }
}
static const char *file_detail(int d) {
  static const char *const n[] = {"other", "magic", "version", "header length", "form", "suite", "payload", "record shift", "reserved",
                                  "variant", "size", "path hash", "key id", "index", "tag", "plaintext SHA-256", "notice"};
  return d >= QLC_D_FILE_MAGIC && d <= QLC_D_FILE_NOTICE ? n[d] : n[0];
}
int tf__pm_lease_expired(int status, int detail) { return status == QLC_E_NEEDS_CONNECTION || (status == QLC_E_LEASE && detail == QLC_D_LEASE_EXPIRED); }

/* 24.3: a Core status as the cause of the error it maps to (error_name the status's name, error_code its detail, else
 * its number). The stage is where the Core was asked: installing a container (download), else what the status says. */
static _Thread_local const char *t_core_stage;
/* ERRORS_40.md 24.3 (Gate C, contract 7f097b9): set while a failed qlc_model_open is mapped (tf__pm_open) */
static _Thread_local int t_core_open;
static int pm_error_code(int status, int detail);
static const char *core_name(int status) {
  static const char *const n[] = {"QLC_OK", "QLC_E_ARG", "QLC_E_NOMEM", "QLC_E_STORAGE", "QLC_E_MANIFEST", "QLC_E_NEEDS_CONNECTION",
                                  "QLC_E_LEASE", "QLC_E_FILE", "QLC_E_ENGINE", "QLC_E_STOPPED", "QLC_E_KEYSTORE", "QLC_E_BUSY"};
  return status <= 0 && status >= QLC_E_BUSY ? n[-status] : "QLC_E";
}
static int core_cause(int rc, int status, int detail) {
  const char *stage = "verify", *reason = "invalid";
  switch (status) {
  case QLC_E_NOMEM: stage = "model_open", reason = "memory"; break;
  case QLC_E_STORAGE: reason = "missing"; break;
  case QLC_E_NEEDS_CONNECTION: stage = "lease", reason = "network"; break;
  case QLC_E_LEASE: stage = "lease", reason = detail == QLC_D_LEASE_EXPIRED ? "expired" : "invalid"; break;
  case QLC_E_FILE: reason = "hash"; break;
  case QLC_E_ENGINE: stage = "model_open", reason = "engine"; break;
  case QLC_E_KEYSTORE: stage = "storage", reason = "read"; break;
  case QLC_E_STOPPED: stage = "lease", reason = "refused"; break;
  default: break;
  }
  if (t_core_stage && status == QLC_E_FILE) stage = t_core_stage;
  char code[16];
  snprintf(code, sizeof code, "%d", detail ? detail : status);
  /* 24.3 (4.0.1, Gate C): when qlc_model_open fails with a status this SDK answers engine_failed for, error_code is the
   * status's name without QLC_E_, in lower case: QLC_E_NOMEM is reason memory, nomem; QLC_E_ENGINE is reason engine,
   * engine (errors_40.json core_open). C answers QLC_E_BUSY with session_open, never reported, and QLC_E_ARG with
   * model_invalid, so only these two carry it. Elsewhere (an install, a lease) error_code stays the detail or number. */
  if (t_core_open && (status == QLC_E_NOMEM || status == QLC_E_ENGINE)) {
    const char *n = core_name(status) + 6; /* past "QLC_E_" */
    size_t i = 0;
    for (; n[i] && i + 1 < sizeof code; ++i) code[i] = (char)(n[i] >= 'A' && n[i] <= 'Z' ? n[i] + 32 : n[i]);
    code[i] = 0;
  }
  tf__cause_now(rc, stage, reason, 0, core_name(status), code);
  return rc;
}
int tf__pm_error(int status, int detail) {
  const int rc = status == QLC_OK ? 0 : status == QLC_E_BUSY ? tf__fail(TF_ERR_SESSION_OPEN, NULL) : pm_error_code(status, detail);
  return rc && status != QLC_E_BUSY ? core_cause(rc, status, detail) : rc;
}
static int pm_error_code(int status, int detail) {
  switch (status) {
  case QLC_OK: return 0;
  case QLC_E_NEEDS_CONNECTION: return tf__fail(TF_ERR_NEEDS_CONNECTION, NULL);
  case QLC_E_MANIFEST: return tf__fail(TF_ERR_MODEL_INVALID, "the build's manifest is not one the Core takes (%d)", detail);
  case QLC_E_LEASE:
    /* a lease past its time needs a new one: a connection, as with none (15.3) */
    if (detail == QLC_D_LEASE_EXPIRED) return tf__fail(TF_ERR_NEEDS_CONNECTION, NULL);
    return tf__fail(TF_ERR_MODEL_INVALID, "the lease was refused (%s, %d)", lease_detail(detail), detail);
  case QLC_E_FILE: return tf__fail(TF_ERR_CHECKSUM_MISMATCH, "an encrypted model file was refused (%s, %d)", file_detail(detail), detail);
  case QLC_E_STORAGE: return tf__fail(TF_ERR_MODEL_MISSING, "a model file is not installed on this device");
  case QLC_E_ENGINE: return tf__fail(TF_ERR_ENGINE_FAILED, "the engine could not open the model");
  case QLC_E_KEYSTORE: return tf__fail(TF_ERR_STORAGE_FAILED, "the install key store failed");
  case QLC_E_STOPPED: return tf__fail(TF_ERR_INVALID_KEY, NULL);
  case QLC_E_BUSY: return tf__fail(TF_ERR_SESSION_OPEN, NULL);
  case QLC_E_NOMEM: return tf__fail(TF_ERR_ENGINE_FAILED, "out of memory");
  default: return tf__fail(TF_ERR_MODEL_INVALID, "the Core refused the call (%d)", status);
  }
}

/* ------------------------------------------------------------------ the host */
static TfPm **slot(TfClient *c) { return (TfPm **)tf__client_pm_slot(c); }

static int core_make(TfPm *p, int pending) {
  if (p->core) {
    if (p->open_models) return QLC_E_BUSY;
    qlc_destroy(p->core);
    p->core = NULL;
  }
  size_t n = 0;
  uint8_t *st = tf__plat_state(p->plat, &n);
  int status = 0;
  p->core = qlc_create(tf__plat_table(p->plat, pending), st, n, &status);
  if (st) memset(st, 0, n);
  free(st);
  return p->core ? 0 : status ? status : QLC_E_NOMEM;
}

/* the Client's Core host, made at first use: the install keys (made when there are none), the platform table, the
 * Core with the state it saved last. NULL and an error when the key store cannot be used. */
/* 4.0.2: one Core host per storage folder in this process. A Client made while the folder's host still lives (a Model
 * of an earlier Client open, holding it) takes that host, refcounted, so two Cores never save one folder's state; the
 * entry goes with the host's last holder (pm_drop), and the next Client makes a new one. */
#define TF_PM_REG 16
static TfPm *g_reg[TF_PM_REG];
static volatile char g_reg_spin;
static void reg_lock(void) {
  while (__atomic_test_and_set(&g_reg_spin, __ATOMIC_ACQUIRE)) {
  }
}
static void reg_unlock(void) { __atomic_clear(&g_reg_spin, __ATOMIC_RELEASE); }
static void pm_free(TfPm *p);
/* one holder less; the host goes with its last (out of the registry first, so no Client takes it then) */
static void pm_drop(TfPm *p) {
  reg_lock();
  tf_mutex_lock(&p->lock);
  const int last = --p->refs == 0;
  tf_mutex_unlock(&p->lock);
  if (last)
    for (int i = 0; i < TF_PM_REG; ++i)
      if (g_reg[i] == p) g_reg[i] = NULL;
  reg_unlock();
  if (last) pm_free(p);
}

int tf__pm_made; /* tests: Core hosts made in this process */
TfPm *tf__pm(TfClient *c) {
  if (!c) return NULL;
  TfPm **s = slot(c);
  if (*s) return *s;
  const char *dir = tf__client_dir(c);
  reg_lock();
  for (int i = 0; dir && i < TF_PM_REG; ++i)
    if (g_reg[i] && g_reg[i]->dir && !strcmp(g_reg[i]->dir, dir)) {
      TfPm *live = g_reg[i];
      tf_mutex_lock(&live->lock);
      live->refs++;
      live->client_gone = 0;
      tf_mutex_unlock(&live->lock);
      reg_unlock();
      *s = live;
      return live;
    }
  reg_unlock();
  tf__pm_made++;
  TfPm *p = (TfPm *)calloc(1, sizeof *p);
  if (!p) {
    tf__fail(TF_ERR_ENGINE_FAILED, "out of memory");
    return NULL;
  }
  tf_mutex_init(&p->lock);
  tf_cond_init(&p->cv);
  p->refs = 1;
  p->ik = tf__ikey_open(tf__client_dir(c), 1);
  p->plat = p->ik ? tf__plat_new(tf__client_dir(c), p->ik) : NULL;
  const int st = p->ik && p->plat ? core_make(p, 0) : 0;
  if (!p->ik || !p->plat || st) {
    tf__plat_free(p->plat);
    tf__ikey_close(p->ik);
    tf_cond_destroy(&p->cv);
    tf_mutex_destroy(&p->lock);
    free(p);
    const int rc = tf__fail(TF_ERR_STORAGE_FAILED, "the install key store cannot be used (%s)", tf__client_dir(c));
    /* 24.3: the key store that cannot be read, or the Core that refused to start (runtime core, its status) */
    char code[16];
    snprintf(code, sizeof code, "%d", st);
    if (st) tf__cause_now(rc, "runtime", "core", 0, core_name(st), code);
    else tf__cause_now(rc, "storage", "read", 0, NULL, NULL);
    return NULL;
  }
  char *inst = tf_path_join(tf__client_dir(c), "install");
  p->rec = inst ? tf_path_join(inst, "lease.json") : NULL;
  p->row = inst ? tf_path_join(inst, "lease_row.json") : NULL;
  free(inst);
  rec_load(p);
  row_load(p);
  p->dir = dir ? strdup(dir) : NULL;
  reg_lock();
  for (int i = 0; p->dir && i < TF_PM_REG; ++i)
    if (!g_reg[i]) {
      g_reg[i] = p;
      break;
    }
  reg_unlock();
  *s = p;
  return p;
}
/* The Client's Core host when this install already has its keys (a model was installed in some launch), made now if
 * needed; NULL when it has none. For the learner's days, which live in the Core's journal (Core request R10): an
 * install that never had a model has no days, and no keys are made for them. */
TfPm *tf__pm_existing(TfClient *c) {
  if (!c) return NULL;
  if (*slot(c)) return *slot(c);
  char *inst = tf_path_join(tf__client_dir(c), "install"), *id = inst ? tf_path_join(inst, "identity.json") : NULL;
  const int have = tf__ikey_test_pkcs8 || (id && tf_file_exists(id));
  free(id);
  free(inst);
  if (!have) return NULL;
  return tf__pm(c);
}
qlc_core *tf__pm_core(TfPm *p) { return p ? p->core : NULL; }
TfPm *tf__pm_if_made(TfClient *c) { return c ? *slot(c) : NULL; } /* 4.1.0: the Client's Core host, never made here */
TfIkey *tf__pm_ikey(TfPm *p) { return p ? p->ik : NULL; }
TfPlat *tf__pm_plat(TfPm *p) { return p ? p->plat : NULL; }
/* where the files of `build` are: the base of the lease answer for that build, or NULL (the default host's URLs) */
int tf__pm_base(TfPm *p, const char *build, char *out, size_t cap) {
  if (!p || !build || !out || !cap) return 0;
  tf_mutex_lock(&p->lock);
  const int ok = p->base[0] && !strcmp(p->build, build) && strlen(p->base) < cap;
  if (ok) snprintf(out, cap, "%s", p->base);
  tf_mutex_unlock(&p->lock);
  return ok;
}

static void pm_free(TfPm *p) {
  qlc_destroy(p->core);
  tf__plat_free(p->plat);
  tf__ikey_close(p->ik);
  tf_cond_destroy(&p->cv);
  tf_mutex_destroy(&p->lock);
  free(p->rec);
  free(p->row);
  free(p->dir);
  free(p);
}
void tf__pm_retain(TfPm *p) {
  tf_mutex_lock(&p->lock);
  p->refs++;
  tf_mutex_unlock(&p->lock);
}
void tf__pm_release(TfPm *p) { pm_drop(p); }
/* 4.1.0: a Model of `build` opens (add 1) or closes (add -1) on this host */
void tf__pm_live(TfPm *p, const char *build, int add) {
  if (!p || !build || !*build) return;
  tf_mutex_lock(&p->lock);
  int at = -1, free_at = -1;
  for (int i = 0; i < TF_PM_LIVE; ++i) {
    if (p->live[i].n > 0 && !strcmp(p->live[i].build, build)) at = i;
    else if (p->live[i].n <= 0 && free_at < 0) free_at = i;
  }
  if (at < 0 && add > 0 && free_at >= 0) {
    at = free_at;
    snprintf(p->live[at].build, sizeof p->live[at].build, "%s", build);
    p->live[at].n = 0;
  }
  if (at >= 0) {
    p->live[at].n += add;
    if (p->live[at].n <= 0) p->live[at].n = 0, p->live[at].build[0] = 0;
  }
  tf_mutex_unlock(&p->lock);
}
/* 1 and the build of an open Model of this host into out (the first one), 0 when none is open */
int tf__pm_live_first(TfPm *p, char out[41]) {
  out[0] = 0;
  if (!p) return 0;
  tf_mutex_lock(&p->lock);
  for (int i = 0; i < TF_PM_LIVE && !out[0]; ++i)
    if (p->live[i].n > 0) snprintf(out, 41, "%s", p->live[i].build);
  tf_mutex_unlock(&p->lock);
  return out[0] != 0;
}
/* 1 when a Model of `build` is open on this host */
int tf__pm_live_has(TfPm *p, const char *build) {
  if (!p || !build || !*build) return 0;
  int has = 0;
  tf_mutex_lock(&p->lock);
  for (int i = 0; i < TF_PM_LIVE; ++i)
    if (p->live[i].n > 0 && !strcmp(p->live[i].build, build)) has = 1;
  tf_mutex_unlock(&p->lock);
  return has;
}
/* 1 when a Model of a build other than `build` is open on this host */
int tf__pm_live_other(TfPm *p, const char *build) {
  if (!p) return 0;
  int other = 0;
  tf_mutex_lock(&p->lock);
  for (int i = 0; i < TF_PM_LIVE; ++i)
    if (p->live[i].n > 0 && (!build || strcmp(p->live[i].build, build))) other = 1;
  tf_mutex_unlock(&p->lock);
  return other;
}
/* the Client goes: the host stays while a model of its Core is open */
void tf__pm_client_gone(TfClient *c) {
  TfPm **s = slot(c), *p = *s;
  *s = NULL;
  if (!p) return;
  tf_mutex_lock(&p->lock);
  p->client_gone = 1;
  tf_mutex_unlock(&p->lock);
  pm_drop(p);
}

/* ------------------------------------------------------------------ attest */
static void b64u(const uint8_t *in, size_t n, char *out) { tf_b64url(in, n, out); }

/* 24.3: model_unavailable from an answer of the attest or lease routes (the route off, a malformed request), whose
 * pair 24.4 would read as a failed download: the code is the route's own rule (18.4), the answer its cause */
static int off_cause(int rc, const char *stage, int status, const char *code) {
  tf__cause_now(rc, stage, "http", status, NULL, code);
  return rc;
}

static int attest_taken(void *user, const TfHttpResponse *r);
/* An attest with the install's keys: a new agreement key, its certificate, and the Client's token. Needs no Core
 * model open (the Core is made again for the new key). 0, or an error (the old key and certificate stay). */
int tf__pm_attest(TfClient *c, TfPm *p) {
  tf_mutex_lock(&p->lock);
  if (p->open_models) {
    tf_mutex_unlock(&p->lock);
    return tf__fail(TF__ERR_NOT_AVAILABLE, "a new install certificate waits until the model is closed");
  }
  int rc = tf__ikey_rotate(p->ik) ? tf__fail(TF_ERR_STORAGE_FAILED, "the install key store could not make a key") : 0;
  int st = rc ? 0 : core_make(p, 1);
  if (!rc && st) rc = tf__pm_error(st, 0);
  char sig[128] = "";
  if (!rc && (st = qlc_attest_sig(p->core, NULL, sig, sizeof sig)) != QLC_OK) rc = tf__pm_error(st, qlc_detail(p->core));
  TfBuf b;
  tf_buf_init(&b);
  if (!rc) {
    char ka[130], ks[130];
    size_t n = 0;
    b64u(tf__ikey_spki(p->ik, 2, &n), 91, ka);
    b64u(tf__ikey_spki(p->ik, 1, &n), 91, ks);
    tf_buf_puts(&b, "{\"platform\":");
    tf_buf_json_str(&b, tf__client_platform(c));
    tf_buf_puts(&b, ",\"bundle_id\":");
    tf_buf_json_str(&b, tf__client_app(c));
    tf_buf_printf(&b, ",\"install_key\":\"%s\",\"install_sign_key\":\"%s\",\"install_sig\":\"%s\",\"install_hw\":%d}", ka, ks, sig,
                  tf__ikey_hw(p->ik));
  }
  tf_mutex_unlock(&p->lock);
  TfHttpResponse r;
  memset(&r, 0, sizeof r);
  if (!rc) rc = tf__client_call_taken(c, "POST", "/v1/attest", b.p, 0, attest_taken, NULL, &r);
  tf_buf_free(&b);
  TfJson *j = !rc && r.status == 200 ? tf_json_parse(r.body, r.body_n, NULL) : NULL;
  const char *cert = tf_json_str(tf_json_get(j, "install_cert")), *token = tf_json_str(tf_json_get(j, "token"));
  const TfJson *ex = tf_json_get(j, "expires_in");
  if (!rc && r.status != 200) {
    const TfJson *e = r.body ? tf_json_parse(r.body, r.body_n, NULL) : NULL;
    const char *code = tf_json_str(tf_json_get(e, "error"));
    if (r.status == 400 && code && !strcmp(code, "invalid_body")) {
      /* the server takes no install keys (the protected model is off there): no lease can come */
      p->route_off = 1;
      rc = off_cause(tf__fail(TF_ERR_MODEL_UNAVAILABLE, NULL), "attest", 400, "invalid_body");
    } else if (r.status == 403 && code && !strcmp(code, "lease_integrity_failed")) {
      /* the token request refused for an integrity check: server_rejected naming it, as at the lease (24.3, 69326fb);
       * the cause (attest, integrity_failed, why:check) was recorded with the answer (tf__cause_answer) */
      char detail[400];
      tf__integrity_detail(tf_json_str(tf_json_get(e, "why")), tf_json_str(tf_json_get(e, "check")), detail, sizeof detail);
      rc = tf__fail(TF_ERR_SERVER_REJECTED, "%s", detail);
    } else {
      rc = tf__fail(TF__ERR_HTTP, "attest: HTTP %d %s", r.status, code ? code : "");
    }
    tf_json_free((TfJson *)e);
  } else if (!rc && (!cert || !token)) {
    tf__cause("attest", "invalid_answer", 200, NULL, NULL);
    rc = tf__fail(TF__ERR_HTTP, "attest: no install certificate in the answer");
  }
  tf_mutex_lock(&p->lock);
  if (!rc && tf__ikey_commit(p->ik, cert)) rc = tf__fail(TF_ERR_STORAGE_FAILED, "the install certificate cannot be kept");
  if (rc) tf__ikey_discard(p->ik);
  st = core_make(p, 0);
  tf_mutex_unlock(&p->lock);
  if (!rc && st) rc = tf__pm_error(st, 0);
  if (!rc) tf__client_set_token(c, token, ex && ex->type == TJ_NUM ? (long long)ex->num : 3600);
  tf_json_free(j);
  tf_http_response_free(&r);
  return rc;
}

/* ------------------------------------------------------------------ the lease */
/* A refusal of the lease route (18.4.10: a 4xx answer with a body, 429 aside) goes to the Core whatever it says. The
 * Core acts on a stop only when it verifies its signature (a pinned key; this install, key, reason and challenge;
 * within 10 minutes): then it is the Client's refusal and the models go, as 15.3. Any other refusal while a new data
 * piece is in force sends the Core back to its last good piece for the next ask (18.6.7). 1 when it was a stop. */
static int refusal(TfClient *c, TfPm *p, const TfHttpResponse *r) {
  if (r->status < 400 || r->status > 499 || r->status == 429 || !r->body || !r->body_n) return 0;
  const char *kid = tf__ikey_key_id(p->ik);
  tf_mutex_lock(&p->lock);
  const int st = qlc_refusal_accept(p->core, r->body, r->body_n, kid ? kid : "");
  if (st == QLC_E_STOPPED) {
    p->build[0] = p->base[0] = 0; /* the Core cleared its lease */
    p->lease_iat = 0;
    rec_save(p);
    tf__pm_leases_drop(p); /* 4.1.0: no kept lease may take the Core out of its stop */
  }
  tf_mutex_unlock(&p->lock);
  if (st != QLC_E_STOPPED) return 0;
  char why[48];
  if (!tf__body_stop_reason(r->body, r->body_n, why)) snprintf(why, sizeof why, "%s", "invalid_key");
  tf__client_refuse_api(c, why);
  return 1;
}

static int http_code(const TfHttpResponse *r, char out[48], char why[48], char check[48]) {
  out[0] = why[0] = check[0] = 0;
  TfJson *j = r->body ? tf_json_parse(r->body, r->body_n, NULL) : NULL;
  const char *e = tf_json_str(tf_json_get(j, "error")), *w = tf_json_str(tf_json_get(j, "why")), *k = tf_json_str(tf_json_get(j, "check"));
  if (e) snprintf(out, 48, "%s", e);
  if (w) snprintf(why, 48, "%s", w);
  if (k) snprintf(check, 48, "%s", k);
  tf_json_free(j);
  return out[0] != 0;
}

/* 17.8 `lease`, the cause of a failed request: 1 offline, 2 refused, 3 expired, 4 clock, 5 attestation, 6 other */
static _Thread_local int t_cause;
/* the attempt ended with a stop the Core verified (18.4.10) */
static _Thread_local int t_stopped;
/* the Retry-After of the answer that ended the attempt (the lease route's 503 lease_unavailable: 30), 0 for none */
static _Thread_local int t_retry_after;
/* 28.3, 28.5: the answers of the lease's routes that are taken on a host; any other 2xx is that host unreachable and
 * the next api host is asked (a challenge from one host is good with a lease request that another host answers) */
static int challenge_taken(void *user, const TfHttpResponse *r) {
  (void)user;
  TfJson *j = r->status == 200 ? tf_json_parse(r->body, r->body_n, NULL) : NULL;
  const char *ch = tf_json_str(tf_json_get(j, "challenge"));
  const int ok = ch && *ch && strlen(ch) < 80;
  tf_json_free(j);
  return ok;
}
static int attest_taken(void *user, const TfHttpResponse *r) {
  (void)user;
  TfJson *j = r->status == 200 ? tf_json_parse(r->body, r->body_n, NULL) : NULL;
  const int ok = tf_json_str(tf_json_get(j, "install_cert")) && tf_json_str(tf_json_get(j, "token"));
  tf_json_free(j);
  return ok;
}
/* A lease answer (18.4.5) on one host: taken only when its base is a folder of 28.4 (or absent) and the Core accepts
 * its lease, which it does here, at once, with the piece after it (the file's comment). A 200 that is not that is the
 * host unreachable (28.3, 18.4.7.1's table); the first such answer is remembered, so the request that every host left
 * unreachable fails as its first host's answer did. */
typedef struct {
  TfClient *c;
  TfPm *p;
  const char *manifest, *build;
  size_t mn;
  int accepted; /* the Core accepted a lease */
  int bad;      /* the first 200 that was not taken: 1 no lease, 2 a base off the allow-list, 3 a lease the Core refused, 4 a
                   new build's lease that came after its window ended (a take started: not accepted) */
  int a, d;     /* the Core's status and detail for 3 */
  int newb;     /* 4.1.0: a new build's lease (44.6 item 6): the build in use's row is not touched; inside a window */
  int keep;     /* the build in use's lease asked to be kept (44.5 item 1) */
  int kept_only; /* that answer came while a window or a trial ran: kept on disk, not accepted */
} LeaseTake;
/* 4.1.0: this thread's lease attempt is for a new build (tf__pm_lease_new), and how its last request ended */
static _Thread_local int t_newb;
static _Thread_local int t_keep;
static _Thread_local int t_saved; /* the last lease_once's answer was only kept (no lease obtained) */
static _Thread_local TfLeaseEnd t_le;
/* 4.1.0 (spec fix 17, PROTECTED_MODEL.md 18.4.7.4): the server's signed time of a lease answer goes to the Core before the
 * accept of the same answer, so the lease is judged at the server's time, when the Core has qlc_lease_time (a Core of the
 * clock anchor, QLC_CLOCK_ANCHOR: the pinned Core 4.1.1-c4 is one, as 4.1.0-c4 was; UPDATE_41.md 44.8). Its status is never the app's error:
 * the answer is taken as it is either way. */
typedef int (*LeaseTimeFn)(qlc_core *c, const char *time, size_t n);
int (*tf__lease_time_test)(qlc_core *c, const char *time, size_t n);
static LeaseTimeFn lease_time_fn(void) {
  if (tf__lease_time_test) return tf__lease_time_test;
#ifdef QLC_CLOCK_ANCHOR
  return qlc_lease_time;
#else
  return NULL; /* a Core without the clock anchor is handed nothing */
#endif
}
static int lease_taken(void *user, const TfHttpResponse *r) {
  LeaseTake *t = (LeaseTake *)user;
  if (r->status != 200) return 0;
  TfJson *j = tf_json_parse(r->body, r->body_n, NULL);
  const char *lease64 = tf_json_str(tf_json_get(j, "lease")), *base = tf_json_str(tf_json_get(j, "base"));
  const char *cert = tf_json_str(tf_json_get(j, "install_cert")), *piece64 = tf_json_str(tf_json_get(j, "piece"));
  uint8_t lease[4096], piece[4096];
  const int ln = lease64 && strlen(lease64) < 5400 ? tf_base64_decode(lease64, lease, sizeof lease) : -1;
  int ok = 0, why = 0, a = 0, d = 0;
  if (ln <= 0) {
    why = 1;
  } else if (base && !base_ok(base) && !tf__lease_test_base) {
    why = 2; /* 28.4: a base off the allow-list is not a lease answer (4.0.0 took the lease and dropped the base) */
  } else {
    TfPm *p = t->p;
    tf_mutex_lock(&p->lock);
    int64_t exp = 0, ra = 0;
    const char *tm = tf_json_str(tf_json_get(j, "time"));
    const LeaseTimeFn set_time = tm ? lease_time_fn() : NULL;
    if (set_time) (void)set_time(p->core, tm, strlen(tm));
    /* 44.7 item 2: a new build's window that a take ended accepts nothing more */
    const int cut = t->newb && p->win_active && p->win_abort;
    /* an answer for another build than the window's (a keep, a refresh, a forced lease) that comes while a window or a
     * trial runs: kept on disk for the swap back, never accepted under them */
    const int hold = !cut && !t->newb && (p->win_active || p->trial);
    a = cut || hold ? QLC_E_BUSY : qlc_lease_accept(p->core, lease, (size_t)ln, t->manifest, t->mn, t->build, &exp, &ra);
    d = cut || hold ? 0 : qlc_detail(p->core);
    if (cut) why = 4;
    if (hold) {
      const TfJson *ij = tf_json_get(j, "iat"), *ej = tf_json_get(j, "exp");
      if (ej && ej->type == TJ_NUM && ej->num > 0) {
        kept_save(p, t->build, base ? base : "", ij && ij->type == TJ_NUM ? (long long)ij->num : 0, (long long)ej->num, lease64);
        if (cert) tf__ikey_set_cert(p->ik, cert); /* the install's certificate, not the lease's: kept as on an accept */
        ok = 1;
        t->kept_only = 1;
      }
    } else if (a == QLC_OK) {
      /* the data piece after the accept (the file's comment): the lease was granted under the piece in force, which
       * the accept made the last good one; this one is in force from the next ask. A piece that does not verify
       * changes nothing. */
      if (piece64 && strlen(piece64) < 5400) {
        const int pn = tf_base64_decode(piece64, piece, sizeof piece);
        if (pn > 0) qlc_lease_piece(p->core, piece, (size_t)pn);
      }
      snprintf(p->build, sizeof p->build, "%s", t->build);
      p->base[0] = 0;
      if (base && strlen(base) < sizeof p->base) snprintf(p->base, sizeof p->base, "%s", base);
      const TfJson *iat = tf_json_get(j, "iat");
      p->lease_iat = iat && iat->type == TJ_NUM && iat->num > 0 ? (long long)iat->num : 0;
      rec_save(p);
      kept_save(p, t->build, p->base, p->lease_iat, (long long)exp, lease64); /* 4.1.0: this build's lease, for a swap back with no request */
      good_note(p, t->build, now_s()); /* 44.6 item 5 */
      if (cert) tf__ikey_set_cert(p->ik, cert);
      if (t->newb) {
        if (p->win_active) p->win_other = 1; /* the build in use's lease goes back when the window ends */
      } else {
        p->fails = 0;
        p->next_try = 0;
        row_save(p);
      }
      ok = t->accepted = 1;
    } else if (!cut) {
      why = 3;
    }
    tf_mutex_unlock(&p->lock);
  }
  memset(lease, 0, sizeof lease);
  tf_json_free(j);
  if (!ok && !t->bad) {
    t->bad = why;
    t->a = a;
    t->d = d;
  }
  return ok;
}
/* one lease request; 0 with the lease accepted, 1 to repeat once (a new challenge or certificate), or an error */
static int lease_once(TfClient *c, TfPm *p, const char *manifest, size_t mn, const TfJson *m, const char *build, int *renewed) {
  t_cause = 1;
  const TfJson *enc = tf_json_get(m, "encryption");
  const char *key_id = tf_json_str(tf_json_get(enc, "key_id"));
  const char *model = tf_json_str(tf_json_get(m, "model_id")), *version = tf_json_str(tf_json_get(m, "version"));
  if (!key_id || !model || !version) return tf__fail(TF_ERR_MODEL_INCOMPATIBLE, "the build is not encrypted: SDK 4 runs encrypted builds only");
  /* the challenge, with the app token (18.4.1 step 3) */
  TfHttpResponse r;
  memset(&r, 0, sizeof r);
  int rc = tf__client_call_taken(c, "GET", "/v1/attest/challenge", NULL, 1, challenge_taken, NULL, &r);
  if (rc) {
    t_retry_after = r.retry_after; /* 28.5: every host unreachable: the largest Retry-After any host gave */
    tf_http_response_free(&r);
    return rc;
  }
  TfJson *j = r.status == 200 ? tf_json_parse(r.body, r.body_n, NULL) : NULL;
  char challenge[80] = "";
  const char *ch = tf_json_str(tf_json_get(j, "challenge"));
  if (ch && strlen(ch) < sizeof challenge) snprintf(challenge, sizeof challenge, "%s", ch);
  tf_json_free(j);
  if (!challenge[0]) {
    t_retry_after = r.retry_after;
    t_cause = r.status == 404 || r.status == 401 || r.status == 403 ? 2 : 1;
    if (r.status == 200) tf__cause("lease", "invalid_answer", 200, NULL, NULL); /* a 200 without a challenge */
    rc = r.status == 404 ? off_cause(tf__fail(TF_ERR_MODEL_UNAVAILABLE, NULL), "lease", 404, NULL) : tf__fail(TF__ERR_HTTP, "challenge: HTTP %d", r.status);
    tf_http_response_free(&r);
    return rc;
  }
  tf_http_response_free(&r);
  /* the Core's part of the request */
  char core_json[512], sig[128];
  tf_mutex_lock(&p->lock);
  const int st = qlc_lease_ask(p->core, challenge, build, core_json, sizeof core_json, sig, sizeof sig);
  const int detail = qlc_detail(p->core);
  tf_mutex_unlock(&p->lock);
  if (st) {
    t_cause = 6;
    return tf__pm_error(st, detail);
  }
  /* the data piece the proof was made under (core.piece, 0 without one) */
  TfJson *cj = tf_json_parse(core_json, strlen(core_json), NULL);
  const TfJson *pc = tf_json_get(cj, "piece");
  const int under_piece = pc && pc->type == TJ_NUM && pc->num > 0;
  tf_json_free(cj);
  char ka[130], ks[130];
  size_t n = 0;
  b64u(tf__ikey_spki(p->ik, 0, &n), 91, ka);
  b64u(tf__ikey_spki(p->ik, 1, &n), 91, ks);
  TfBuf b;
  tf_buf_init(&b);
  tf_buf_puts(&b, "{\"v\":1,\"platform\":");
  tf_buf_json_str(&b, tf__client_platform(c));
  tf_buf_puts(&b, ",\"install_cert\":");
  tf_buf_json_str(&b, tf__ikey_cert(p->ik));
  tf_buf_printf(&b, ",\"install_key\":\"%s\",\"install_sign_key\":\"%s\",\"challenge\":", ka, ks);
  tf_buf_json_str(&b, challenge);
  tf_buf_printf(&b, ",\"install_sig\":\"%s\",\"model\":", sig);
  tf_buf_json_str(&b, model);
  tf_buf_puts(&b, ",\"version\":");
  tf_buf_json_str(&b, version);
  tf_buf_printf(&b, ",\"build\":\"%s\",\"key_id\":", build);
  tf_buf_json_str(&b, key_id);
  tf_buf_printf(&b, ",\"core\":%s}", core_json);
  memset(&r, 0, sizeof r);
  LeaseTake lt;
  memset(&lt, 0, sizeof lt);
  lt.c = c;
  lt.p = p;
  lt.manifest = manifest;
  lt.mn = mn;
  lt.build = build;
  lt.newb = t_newb;
  lt.keep = t_keep;
  t_saved = 0;
  rc = b.p ? tf__client_call_lease(c, b.p, lease_taken, &lt, &r) : tf__fail(TF_ERR_ENGINE_FAILED, "out of memory");
  tf_buf_free(&b);
  if (rc) {
    t_retry_after = r.retry_after;
    t_le.http_status = 0;
    snprintf(t_le.code, sizeof t_le.code, "%s", !strcmp(tf__cause_reason(), "timeout") ? "timeout" : "network");
    tf_http_response_free(&r);
    return rc;
  }
  if (r.status != 200) {
    char code[48], why[48], check[48];
    http_code(&r, code, why, check);
    t_le.http_status = r.status; /* 4.1.0: how a new build's lease ended (44.4's table) */
    snprintf(t_le.code, sizeof t_le.code, "%.32s", code[0] ? code : r.status == 429 ? "rate_limited" : "http");
    t_retry_after = r.retry_after; /* a 503 lease_unavailable is unreachable: asked again after it, never a refusal */
    t_cause = r.status == 429 || r.status >= 500 || r.status < 400 ? 1 : !strcmp(code, "install_cert_invalid") || !strcmp(code, "lease_attestation_required") ? 5
              : r.status == 400 || !strcmp(code, "challenge_invalid") ? 6 : 2;
    if (refusal(c, p, &r)) {
      /* 24.4 rule 3: a stop the Core verified (reason stopped; invalid_key or server_rejected by 15.3) */
      t_stopped = 1;
      rc = tf__fail_gate(c);
      tf__cause_now(rc, "lease", "stopped", r.status, NULL, tf__client_gate(c));
    } else if (r.status == 401 && !strcmp(code, "install_cert_invalid") && !*renewed) {
      tf_mutex_lock(&p->lock);
      tf__ikey_drop_cert(p->ik);
      tf_mutex_unlock(&p->lock);
      *renewed = 1;
      rc = 1;
    } else if (r.status == 401 && !strcmp(code, "challenge_invalid") && !*renewed) {
      *renewed = 1;
      rc = 1;
    } else if (r.status == 403 && !strcmp(code, "lease_integrity_failed") && !strcmp(why, "core") && under_piece && !*renewed) {
      /* 18.6.7: the proof under a new data piece was refused; the Core went back to its last good piece (above), and
       * the lease is asked once more under it. A piece that was already the last good one stays: the repeat is
       * refused the same way and the request fails. */
      *renewed = 1;
      rc = 1;
    } else if (r.status == 403 && !strcmp(code, "lease_integrity_failed")) {
      /* 18.4.10: the refusal names the failed check; the developer's message says it in words with the server's
       * tokens, the report's error_code is why:check (ERRORS_40.md 24.3, contract 69326fb); not a stop */
      char detail[400], ec[33];
      tf__integrity_detail(why, check, detail, sizeof detail);
      if (!tf__integrity_code(why, check, ec)) snprintf(ec, sizeof ec, "%s", code);
      rc = tf__fail(TF_ERR_SERVER_REJECTED, "%s", detail);
      tf__cause_now(rc, "lease", "integrity_failed", r.status, NULL, ec);
    } else if (r.status == 403 && !strcmp(code, "sdk_too_old")) {
      TfJson *e = tf_json_parse(r.body, r.body_n, NULL);
      rc = tf__fail_sdk_too_old(tf_json_str(tf_json_get(e, "min_sdk")) ? tf_json_str(tf_json_get(e, "min_sdk")) : "");
      tf_json_free(e);
    } else if (r.status == 404) {
      if (!strcmp(code, "not_found")) p->route_off = 1;
      rc = off_cause(tf__fail(TF_ERR_MODEL_UNAVAILABLE, NULL), "lease", 404, code);
    } else if (r.status == 400) {
      tf__client_report_issue(c, "update_failed", "lease_request", NULL); /* an SDK bug: reported, never retried as it is */
      rc = off_cause(tf__fail(TF_ERR_MODEL_UNAVAILABLE, "the lease request was refused as malformed (%s)", why[0] ? why : code), "lease", 400, code);
    } else if (r.status >= 400 && r.status < 500 && r.status != 429 && code[0]) {
      /* 24.4 rule 3: a refusal the Core did not verify as a stop (an unsigned one too) is server_rejected, reason
       * refused with the server's error (the integrity check's own reason for lease_integrity_failed). Only the API's
       * own answer is a refusal: a 4xx without its JSON error (a proxy's, a firewall's or a captive portal's page) is
       * http, tried later as a 5xx is (24.3; 18.4.7.1 counts it unreachable; an HTML 403 must not read refused) */
      rc = tf__fail(TF_ERR_SERVER_REJECTED, "%s%s%s", code[0] ? code : "refused", why[0] ? ": " : "", why);
      tf__cause_now(rc, "lease", "refused", r.status, NULL, code);
    } else {
      /* 429, 5xx, a redirect: try later (18.4.7's backoff), never a refusal */
      rc = tf__fail(TF__ERR_HTTP, "lease: HTTP %d %s", r.status, code);
    }
    tf_http_response_free(&r);
    return rc;
  }
  /* a 200: the Core accepted its lease on the host that gave it (lease_taken), or every host was unreachable and this
   * is the first host's answer, which fails as it did there */
  t_saved = lt.kept_only;
  if (!lt.accepted && !lt.kept_only) {
    t_le.http_status = 200;
    t_le.code[0] = 0;
    t_le.core_status = lt.bad == 3 ? lt.a : 0;
    t_le.core_detail = lt.bad == 3 ? lt.d : 0;
    if (lt.bad == 4) {
      rc = tf__fail(TF__ERR_NOT_NOW, "a take started: the new build's lease was not taken");
    } else if (lt.bad == 3) {
      t_cause = tf__pm_lease_expired(lt.a, lt.d) ? 3 : 6;
      rc = tf__pm_error(lt.a, lt.d);
    } else if (lt.bad == 2) {
      tf__cause("lease", "invalid_answer", 200, NULL, "invalid_response");
      rc = tf__fail(TF__ERR_HTTP, "invalid_response: the lease answer names a model folder that is not on Quran Lab's hosts; nothing was downloaded");
    } else {
      tf__cause("lease", "invalid_answer", 200, NULL, NULL); /* a 200 that is not what was asked for */
      rc = tf__fail(TF__ERR_HTTP, "lease: no lease in the answer");
    }
  }
  tf_http_response_free(&r);
  return rc;
}

/* The lease for this build, so its files can be installed and opened: kept when the Core holds a valid one for it
 * and its refresh is not due; else asked for now (a refresh that is due goes to the background when the lease in
 * hand is still valid). Without a network a valid lease for this build is enough. 0, or an error. */
/* ------------------------------------------------------------------ grace (18.4.7.1) */
/* the 24.3 reason of the failure that ended an attempt, as the report of an open in grace names it */
static const char *grace_reason(int st) {
  static const char *const ok[] = {"network", "timeout", "http", "rate_limited", "redirect", "invalid_answer", "invalid", "lease_unavailable"};
  const char *r = tf__cause_reason();
  for (size_t i = 0; i < sizeof ok / sizeof ok[0]; ++i)
    if (!strcmp(r, ok[i])) return ok[i];
  if (!st) return "network";
  if (st == 429) return "rate_limited";
  if (st >= 300 && st < 400) return "redirect";
  if (st >= 200 && st < 300) return "invalid"; /* a lease the Core refused */
  return "http";
}
/* An attempt that brought no lease, told to the Core by how it ended (the file's comment). seq0: this thread's
 * request count before it; code: the code a call fails with for it. */
int tf__pm_attempts_told; /* tests: attempts told to the Core (qlc_lease_attempt) */
static void attempt_ended(TfPm *p, unsigned seq0, int code, int stopped) {
  int st = 0, api = 0;
  const unsigned seq = tf__http_answer(&st, &api);
  if (stopped || seq == seq0 || seq0 == (unsigned)-1) return; /* -1: an attempt not told (pm_lease) */
  const int refused = st >= 400 && st < 500 && st != 429 && api;
  tf_mutex_lock(&p->lock);
  qlc_lease_attempt(p->core, refused ? QLC_ATTEMPT_REFUSED : QLC_ATTEMPT_UNREACHABLE);
  tf__pm_attempts_told++;
  p->att_end = tf__now_s();
  p->att_unreachable = !refused;
  p->att_code = code;
  p->att_status = st;
  snprintf(p->att_reason, sizeof p->att_reason, "%s", grace_reason(st));
  tf_mutex_unlock(&p->lock);
}
/* the code of a request that failed in the transport: needs_connection for no answer, download_failed for an answer
 * that began and then stalled (24.3 `timeout`, the cause this thread recorded) */
static int net_code(void) { return !strcmp(tf__cause_reason(), "timeout") ? TF_ERR_DOWNLOAD_FAILED : TF_ERR_NEEDS_CONNECTION; }
static void attempt_begin(TfPm *p) {
  tf_mutex_lock(&p->lock);
  p->attempting++;
  tf_mutex_unlock(&p->lock);
}
static void attempt_done(TfPm *p, int leased) {
  tf_mutex_lock(&p->lock);
  if (leased) p->att_end = 0; /* the Core cleared what it kept */
  p->attempting--;
  tf_cond_signal(&p->cv);
  tf_mutex_unlock(&p->lock);
}
long long tf__pm_next_try(TfPm *p) { return p ? p->next_try : 0; }
/* 4.0.2: the Client is being destroyed. A lease attempt in flight (the timer's refresh, an open's) gets up to max_s to
 * end before the close cancels the Client's requests, so a lease the server gives is accepted, and kept: the accept saves
 * it (lease_taken). The wait wakes at each attempt's end. */
void tf__pm_closing(TfClient *c, double max_s) {
  TfPm *p = c ? *slot(c) : NULL;
  if (!p) return;
  const double until = tf__now_s() + max_s;
  tf_mutex_lock(&p->lock);
  for (;;) {
    const double left = until - tf__now_s();
    if (p->attempting <= 0 || left <= 0) break;
    tf_cond_wait_ms(&p->cv, &p->lock, (long)(left * 1000) + 1);
  }
  tf_mutex_unlock(&p->lock);
}
/* an attempt that failed because the Client's close cancelled its requests: no failed attempt (no unreachable told to
 * the Core, no failure row, no wait) */
static int cut_by_close(TfClient *c, int rc) {
  volatile int *f = rc ? tf__client_cancel_flag(c) : NULL, *t = rc ? tf__client_thread_cancel_get() : NULL;
  return (f && *f) || (t && *t); /* the Client's close, or this thread's own cancel (tf_client_remove_models' stop) */
}
int tf__pm_grace(TfPm *p, long long *until) {
  int64_t u = 0;
  if (!p) return 0;
  tf_mutex_lock(&p->lock);
  const int g = qlc_lease_grace(p->core, &u) == 1;
  tf_mutex_unlock(&p->lock);
  if (until) *until = (long long)u;
  return g;
}
/* 24.1 item 2: an open in grace, silently reported with the answer that ended the attempt */
static void grace_report(TfPm *p) {
  tf_mutex_lock(&p->lock);
  const int st = p->att_status;
  char why[33]; /* not 16: lease_unavailable would reach the report cut to lease_unavailab */
  snprintf(why, sizeof why, "%s", p->att_reason[0] ? p->att_reason : "network");
  tf_mutex_unlock(&p->lock);
  tf__rep_silent("lease", "grace", st, NULL, why);
}

/* 18.4.7.3 (4.0.2, contract dd76474): the wait after a failed attempt, drawn uniformly from 600 to 1800 s afresh at each
 * failure from the platform's random source, so installs that failed together do not come back together */
static long long lease_step(void) {
  uint32_t r = 0;
  if (tf_random_bytes((uint8_t *)&r, sizeof r)) r = (uint32_t)time(NULL) * 2654435761u;
  return 600 + (long long)(r % 1201u);
}
long long tf__pm_lease_step(void) { return lease_step(); }
/* an attempt that brought no lease (a 5xx, a 429, no answer; not a verified stop): the next background attempt waits
 * the drawn time, or the answer's Retry-After when that is longer (a floor: it never shortens the wait); kept */
static void row_failed(TfPm *p, int retry_after) {
  if (p->fails < 100) p->fails++;
  long long wait = lease_step();
  if (retry_after > wait) wait = retry_after;
  p->next_try = now_s() + wait;
  row_save(p);
}
static void row_ended(TfPm *p) {
  const int had = p->fails;
  p->fails = 0;
  p->next_try = 0;
  if (had) row_save(p);
}
int tf__pm_fails(TfPm *p) { return p ? p->fails : 0; }

static int pm_lease(TfClient *c, TfPm *p, const char *manifest, size_t mn, const TfJson *m, const char *build, int force);
int tf__pm_lease(TfClient *c, TfPm *p, const char *manifest, size_t mn, const TfJson *m, const char *build) {
  return pm_lease(c, p, manifest, mn, m, build, 0);
}
/* 4.1.0: a forced lease (the Core refused an open of the build for a lease of another build or key id) asks the server at
 * most once a build per TF_FORCED_LEASE_S, across Clients and restarts (install/lease_again.json: {"<build>": unix s},
 * the last 4 builds): a server that keeps issuing a lease the Core refuses gets one request per build and half hour, not
 * one per open (thousands of requests a day otherwise). Past that the open fails with the Core's error, as before. */
#define TF_FORCED_LEASE_S 1800
static char *forced_path(const TfPm *p) {
  char *inst = p->dir ? tf_path_join(p->dir, "install") : NULL, *f = inst ? tf_path_join(inst, "lease_again.json") : NULL;
  free(inst);
  return f;
}
/* 1 when a forced request for `build` may go now, and then it is noted */
static int forced_take(TfPm *p, const char *build) {
  char *f = forced_path(p), *text = NULL;
  size_t n = 0;
  TfJson *j = f && !tf_read_file(f, &text, &n) ? tf_json_parse(text, n, NULL) : NULL;
  const long long now = now_s();
  const TfJson *last = tf_json_get(j, build);
  const int may = !(last && last->type == TJ_NUM && now >= (long long)last->num && now - (long long)last->num < TF_FORCED_LEASE_S);
  if (may && f) {
    TfBuf b;
    tf_buf_init(&b);
    tf_buf_printf(&b, "{\"%.40s\":%lld", build, now);
    for (int i = 0, kept = 0; j && j->type == TJ_OBJ && i < j->n && kept < 3; ++i) {
      const TfJson *e = &j->kids[i];
      if (!e->key || strlen(e->key) != 40 || !strcmp(e->key, build) || e->type != TJ_NUM) continue;
      tf_buf_printf(&b, ",\"%s\":%lld", e->key, (long long)e->num);
      kept++;
    }
    tf_buf_puts(&b, "}\n");
    if (b.p && !b.oom) tf_write_file(f, b.p, b.n);
    tf_buf_free(&b);
  }
  tf_json_free(j);
  free(text);
  free(f);
  return may;
}
/* 4.1.0: the lease of `build` asked again even when the host's record says the Core holds a valid one for it: the Core
 * refused an open of that build for a lease of another build or key id (tf__pm_open_lease_other). Its kept lease first;
 * a request at most once a build per TF_FORCED_LEASE_S, else TF__ERR_NOT_NOW (the open keeps the Core's error) */
int tf__pm_lease_again(TfClient *c, TfPm *p, const char *manifest, size_t mn, const TfJson *m, const char *build) {
  return pm_lease(c, p, manifest, mn, m, build, 1);
}
static int pm_lease(TfClient *c, TfPm *p, const char *manifest, size_t mn, const TfJson *m, const char *build, int force) {
  if (!p) return tf__error_code() ? tf__error_code() : tf__fail(TF_ERR_STORAGE_FAILED, "no install key store");
  qlc_lease_status s;
  tf_mutex_lock(&p->lock);
  qlc_tick(p->core, &s);
  const int same = !strcmp(p->build, build);
  tf_mutex_unlock(&p->lock);
  if (s.stopped && !*tf__client_gate(c)) {
    /* a stop an earlier run verified: the key is accepted again only through a new lease */
  } else if (s.valid && same && !force) {
    if (s.refresh_due && !p->next_try) p->next_try = now_s(); /* the timer refreshes it */
    return 0;
  } else if (!s.stopped && (!same || force) && kept_restore_locked(p, build, &s) == 0) {
    /* 4.1.0: the Core held another build's lease (an update's download or trial took it), or refused an open for a lease
     * of another build: this build's kept lease, still valid, is the Core's again with no request */
    if (s.refresh_due && !p->next_try) p->next_try = now_s();
    return 0;
  }
  if (force && !forced_take(p, build)) return tf__fail(TF__ERR_NOT_NOW, "a forced lease of this build was asked less than 30 minutes ago");
  if (p->route_off) return off_cause(tf__fail(TF_ERR_MODEL_UNAVAILABLE, NULL), "lease", 404, "not_found");
  /* 18.4.7.1: this build's lease has expired. An unreachable outcome of this process less than a minute old serves the
   * open without a new request; else it waits for an attempt already running, then makes its own, all within ONE wait
   * of at most 10 s (`until`). An attempt of another thread still running at `until` is unreachable for this open (its
   * answer is used when it comes: a lease accepted, a refusal told to the Core). Without the one wait the open would
   * wait 10 s for the running attempt, then give its own attempt 10 s more, and a second call of the same open would
   * wait for the running one again: 32 s behind a hanging lease request. */
  const int expired = s.has_lease && !s.valid && !s.stopped && same;
  /* another build's lease in the Core (an update's window with nothing kept): this build's open has the same 10 s bound
   * (18.4.7.1); nothing is told to the Core (the attempt is not of the lease it holds) */
  const int other = s.has_lease && !s.stopped && !same;
  /* 18.4.7.3 item 3: an open while the lease is in its grace, during a row of failures, waits for the row's next
   * attempt like the SDK's own attempts (no request now); a call with no usable lease asks at once (item 4) */
  if (expired && p->fails > 0 && p->next_try > now_s() && tf__pm_grace(p, NULL)) return 0; /* the open reports it */
  double until = other ? tf__now_s() + tf__lease_wait_s : 0;
  if (expired) {
    tf_mutex_lock(&p->lock);
    until = tf__now_s() + tf__lease_wait_s;
    int reuse = p->att_end > 0 && p->att_unreachable && tf__now_s() - p->att_end < tf__lease_reuse_s;
    if (!reuse) {
      while (p->attempting && tf__now_s() < until) tf_cond_wait_ms(&p->cv, &p->lock, (long)((until - tf__now_s()) * 1000) + 1);
      reuse = p->att_end > 0 && p->att_unreachable && tf__now_s() - p->att_end < tf__lease_reuse_s;
      if (!reuse && p->attempting) {
        qlc_lease_attempt(p->core, QLC_ATTEMPT_UNREACHABLE);
        tf__pm_attempts_told++;
        p->att_end = tf__now_s();
        p->att_unreachable = 1;
        p->att_code = TF_ERR_NEEDS_CONNECTION;
        p->att_status = 0;
        snprintf(p->att_reason, sizeof p->att_reason, "%s", "timeout");
        reuse = 1;
      }
    }
    const int code = p->att_code, st = p->att_status;
    char why[33];
    snprintf(why, sizeof why, "%s", p->att_reason[0] ? p->att_reason : "network");
    tf_mutex_unlock(&p->lock);
    if (reuse) {
      if (tf__pm_grace(p, NULL)) return 0; /* the open reports it (tf__pm_open) */
      const int rc = code == TF_ERR_DOWNLOAD_FAILED ? tf__fail(code, "the lease request of less than a minute ago brought no lease")
                                                   : tf__fail(TF_ERR_NEEDS_CONNECTION, NULL);
      /* 24.3: the cause is the attempt this open reuses (without it the report would read download, other) */
      tf__cause_now(rc, "lease", why, st, NULL, !strcmp(why, "lease_unavailable") ? why : NULL);
      return rc;
    }
  }
  attempt_begin(p);
  /* 4.1.0 (PROTECTED_MODEL.md 18.4.7, 44.6 item 6): an attempt while the Core holds another build's lease is not told to the
   * Core (it would keep the outcome with that lease) */
  const unsigned seq0 = s.has_lease && !same && !s.stopped ? (unsigned)-1 : tf__http_answer(NULL, NULL);
  if (until > 0) tf__client_deadline(until);
  t_stopped = 0;
  t_retry_after = 0;
  int renewed = 0, rc = 0;
  for (int attempt = 0; attempt < 2; ++attempt) {
    const char *cert = tf__ikey_cert(p->ik);
    if (!cert || tf__ikey_cert_exp(p->ik) - now_s() < 3600) {
      rc = tf__pm_attest(c, p);
      if (rc) {
        t_cause = rc == TF__ERR_NETWORK ? 1 : 5;
        break;
      }
    }
    rc = lease_once(c, p, manifest, mn, m, build, &renewed);
    if (rc != 1) break;
  }
  tf__client_deadline(0);
  if (rc == 1) rc = tf__fail(TF_ERR_SERVER_REJECTED, "the lease was refused twice"); /* rule 3: a refusal, not a stop */
  /* 4.0.2: an attempt the Client's close cancelled is none: nothing told to the Core, counted or kept */
  const int cut = cut_by_close(c, rc);
  if (!cut && (rc || !t_saved)) tf__client_count_lease(c, rc ? t_cause : 0); /* a kept-only answer: no lease obtained */ /* 17.8 lease: a request was made */
  const int stopped = t_stopped;
  /* no answer, or try later: a valid lease of this build still opens it */
  if (rc && (rc == TF__ERR_NETWORK || rc == TF__ERR_HTTP) && s.valid && same) {
    if (!cut) attempt_ended(p, seq0, rc == TF__ERR_NETWORK ? net_code() : TF_ERR_DOWNLOAD_FAILED, stopped);
    attempt_done(p, 0);
    if (!cut && tf__http_answer(NULL, NULL) != seq0 && seq0 != (unsigned)-1) row_failed(p, t_retry_after); /* 18.4.7.3: an attempt that asked */
    tf__clear_error();
    return 0;
  }
  /* 24.4 rule 1: needs_connection only when no answer came at all; an answer that began and then stalled (24.3
   * `timeout`) is an answer, download_failed by rule 2 (as needs_connection, the report would lose its cause) */
  if (rc == TF__ERR_NETWORK) {
    const int nc = net_code();
    rc = tf__fail(nc, nc == TF_ERR_DOWNLOAD_FAILED ? "the lease answer began and then stalled" : NULL);
  }
  /* 24.4 rule 2: a server's answer that is not a refusal (429, 5xx, a redirect, a 200 without a lease) is
   * download_failed, never the server_rejected an internal HTTP error would read as: try again later */
  if (rc == TF__ERR_HTTP) rc = tf__error_as(TF_ERR_DOWNLOAD_FAILED);
  if (rc && !cut) attempt_ended(p, seq0, rc, stopped);
  attempt_done(p, !rc && !t_saved);
  /* 18.4.7.3: the app's attempt is a failed attempt like any other, its Retry-After a floor; a call that met a held
   * route (28.11 item 2: it failed as that answer did, without a request) asked nothing and draws no new wait */
  if (rc && !stopped && !cut && (seq0 == (unsigned)-1 || tf__http_answer(NULL, NULL) != seq0)) row_failed(p, t_retry_after);
  else if (stopped) row_ended(p);
  /* 18.4.7.1: the expired lease opens in its grace (the Core decides: an attempt ended unreachable since the lease,
   * none refused, before exp + 86400); the timer asks again after the row's wait */
  if (rc && !stopped && same && tf__pm_grace(p, NULL)) {
    tf__clear_error();
    return 0; /* the open reports it (tf__pm_open) */
  }
  return rc;
}

/* 4.1.0 (44.6 item 3): the new build's lease attempts that bring no lease wait in a row of their own, kept across
 * restarts (install/lease_row_new.json: {"build","fails","next_try"}), never the build in use's row */
static char *newrow_path(const TfPm *p) {
  char *inst = p->dir ? tf_path_join(p->dir, "install") : NULL, *f = inst ? tf_path_join(inst, "lease_row_new.json") : NULL;
  free(inst);
  return f;
}
static long long newrow_next(TfPm *p, const char *build, int *fails) {
  char *f = newrow_path(p), *text = NULL;
  size_t n = 0;
  TfJson *j = f && !tf_read_file(f, &text, &n) ? tf_json_parse(text, n, NULL) : NULL;
  const char *b = tf_json_str(tf_json_get(j, "build"));
  const TfJson *t = tf_json_get(j, "next_try"), *k = tf_json_get(j, "fails");
  long long next = b && !strcmp(b, build) && t && t->type == TJ_NUM ? (long long)t->num : 0;
  if (next > now_s() + 21600) next = now_s(); /* a clock that moved back */
  if (fails) *fails = b && !strcmp(b, build) && k && k->type == TJ_NUM ? (int)k->num : 0;
  tf_json_free(j);
  free(text);
  free(f);
  return next;
}
static void newrow_failed(TfPm *p, const char *build, int retry_after) {
  int fails = 0;
  newrow_next(p, build, &fails);
  long long wait = lease_step();
  if (retry_after > wait) wait = retry_after;
  char t[160];
  const int n = snprintf(t, sizeof t, "{\"build\":\"%.40s\",\"fails\":%d,\"next_try\":%lld}\n", build, fails < 100 ? fails + 1 : 100, now_s() + wait);
  char *f = newrow_path(p);
  if (f) tf_write_file(f, t, (size_t)n);
  free(f);
}
static void newrow_clear(TfPm *p) {
  char *f = newrow_path(p);
  if (f) remove(f);
  free(f);
}
long long tf__pm_new_next_try(TfPm *p, const char *build) { return p && build ? newrow_next(p, build, NULL) : 0; }
/* 44.5 item 1: the build in use's lease kept (its bytes on the disk, valid at the Core's clock) before any window. An
 * install that an earlier SDK made has none (4.0.5 kept none): one lease attempt for it, within its row (18.4.7.3) and the
 * floor (44.6 item 5), told to the Core only while the Core holds that build's lease. 0 when it is kept now, else -1 */
int tf__pm_lease_keep(TfClient *c, TfPm *p, const char *manifest, size_t mn, const TfJson *m, const char *build) {
  if (!p || !build) return -1;
  if (tf__pm_kept_valid(p, build)) return 0;
  /* never inside a window or under a trial: its lease would replace the one the window or the trial put in the Core */
  tf_mutex_lock(&p->lock);
  const int busy = p->win_active || p->trial;
  tf_mutex_unlock(&p->lock);
  if (busy) return -1;
  qlc_lease_status s;
  tf_mutex_lock(&p->lock);
  qlc_tick(p->core, &s);
  const int same = !strcmp(p->build, build);
  tf_mutex_unlock(&p->lock);
  if (s.stopped || p->route_off || (p->fails > 0 && p->next_try > now_s()) || (s.valid && same && good_recent(p, build))) return -1;
  attempt_begin(p);
  const unsigned seq0 = tf__http_answer(NULL, NULL);
  t_stopped = 0;
  t_retry_after = 0;
  int rc = 0, renewed = 0;
  t_keep = 1;
  for (int attempt = 0; attempt < 2; ++attempt) {
    if (!tf__ikey_cert(p->ik) || tf__ikey_cert_exp(p->ik) - now_s() < 3600) {
      rc = tf__pm_attest(c, p);
      if (rc) {
        t_cause = rc == TF__ERR_NETWORK ? 1 : 5;
        break;
      }
    }
    rc = lease_once(c, p, manifest, mn, m, build, &renewed);
    if (rc != 1) break;
  }
  if (rc == 1) rc = tf__fail(TF_ERR_SERVER_REJECTED, "the lease was refused twice");
  const int cut = cut_by_close(c, rc);
  if (!cut && (rc || !t_saved)) tf__client_count_lease(c, rc ? t_cause : 0); /* a kept-only answer: no lease obtained */
  t_keep = 0;
  const int asked = tf__http_answer(NULL, NULL) != seq0;
  if (rc && !cut && (same || !s.has_lease))
    attempt_ended(p, seq0, rc == TF__ERR_NETWORK ? TF_ERR_NEEDS_CONNECTION : TF_ERR_DOWNLOAD_FAILED, t_stopped);
  attempt_done(p, !rc && !t_saved);
  if (rc && !t_stopped && !cut && asked) row_failed(p, t_retry_after);
  else if (t_stopped) row_ended(p);
  tf__clear_error();
  return tf__pm_kept_valid(p, build) ? 0 : -1;
}
/* contract 660664d (44.5 item 1): the build in use cannot be leased. Its lease has ended past any grace (the Core holds no
 * valid lease of it and is not in its grace, its kept lease is not valid at the Core's clock) and its last lease attempt was
 * refused or failed (an attempt that ended with no lease, a failure in its row, or the lease route off: a build the server
 * no longer leases, 404 build_unknown, a refusal that is not a stop). Never after a stop: that is the key's (15.3) */
int tf__pm_unleasable(TfPm *p, const char *build) {
  if (!p || !build || tf__pm_kept_valid(p, build)) return 0;
  qlc_lease_status s;
  int64_t until = 0;
  tf_mutex_lock(&p->lock);
  qlc_tick(p->core, &s);
  const int same = !strcmp(p->build, build);
  const int grace = qlc_lease_grace(p->core, &until) == 1;
  const int tried = p->att_end > 0 || p->fails > 0 || p->route_off;
  tf_mutex_unlock(&p->lock);
  if (s.stopped || (same && (s.valid || grace))) return 0;
  return tried;
}
/* 4.1.0 (44.3 item 3, 44.6 items 3 and 6): a new build's lease, for its trial or its window. The Core holds a valid one:
 * nothing to do. Its kept lease is valid at the Core's clock: accepted again, with no request. Else, when `net`, one lease
 * attempt (18.4.1, the answer's time first, 44.8), in its own row, never told to the Core (qlc_lease_attempt marks the lease
 * the Core holds, the build in use's), never the build in use's row, failure counts or grace. 0 (with *accepted 1 when the
 * Core accepted a lease of it here); TF__ERR_NOT_NOW with no request (no network allowed, the row's wait, the window ended);
 * else the attempt's error, how its last request ended in *le */
int tf__pm_lease_new(TfClient *c, TfPm *p, const char *manifest, size_t mn, const TfJson *m, const char *build, int net, int *accepted, TfLeaseEnd *le) {
  memset(le, 0, sizeof *le);
  *accepted = 0;
  if (!p) return tf__fail(TF_ERR_STORAGE_FAILED, "no install key store");
  qlc_lease_status s;
  tf_mutex_lock(&p->lock);
  qlc_tick(p->core, &s);
  if (s.valid && !s.stopped && !strcmp(p->build, build)) {
    tf_mutex_unlock(&p->lock);
    *accepted = 1; /* the new build's lease is in the Core, however it got there: a not-now after it holds (44.6 item 2) */
    return 0;
  }
  int rc = -1, refused_kept = 0;
  const int ended = p->win_active && p->win_abort;
  if (!s.stopped && !ended && kept_valid_locked(p, build)) {
    rc = kept_restore(p, build);
    if (!rc && p->win_active) p->win_other = 1;
    refused_kept = rc != 0; /* valid on paper, refused by the Core: the floor does not hold (44.6 item 5) */
  }
  tf_mutex_unlock(&p->lock);
  if (!rc) {
    *accepted = 1;
    return 0;
  }
  if (ended) return tf__fail(TF__ERR_NOT_NOW, "a take started: the window ended");
  if (!net) return tf__fail(TF__ERR_NOT_NOW, "the new build's lease is neither held nor kept valid, and no request is made now");
  if (p->route_off) {
    le->http_status = 404;
    snprintf(le->code, sizeof le->code, "%s", "not_found");
    return off_cause(tf__fail(TF_ERR_MODEL_UNAVAILABLE, NULL), "lease", 404, "not_found");
  }
  if (newrow_next(p, build, NULL) > now_s()) return tf__fail(TF__ERR_NOT_NOW, "the new build's lease waits after a failed attempt (18.4.7.3)");
  /* 44.6 item 5, the floor: no lease of the new build within 30 minutes of a good one (a lease the Core accepted); the one
   * held for it is neither in the Core nor kept valid here, and a kept copy that could not be written is no reason to ask
   * again */
  if (!refused_kept && good_recent(p, build)) return tf__fail(TF__ERR_NOT_NOW, "the new build had a good lease less than 30 minutes ago (44.6 item 5)");
  attempt_begin(p);
  const unsigned seq0 = tf__http_answer(NULL, NULL);
  t_newb = 1;
  t_stopped = 0;
  t_retry_after = 0;
  memset(&t_le, 0, sizeof t_le);
  int renewed = 0;
  rc = 0;
  for (int attempt = 0; attempt < 2; ++attempt) {
    if (!tf__ikey_cert(p->ik) || tf__ikey_cert_exp(p->ik) - now_s() < 3600) {
      rc = tf__pm_attest(c, p);
      if (rc) {
        t_cause = rc == TF__ERR_NETWORK ? 1 : 5;
        snprintf(t_le.code, sizeof t_le.code, "%s", rc == TF__ERR_NETWORK ? "network" : "attest");
        break;
      }
    }
    rc = lease_once(c, p, manifest, mn, m, build, &renewed);
    if (rc != 1) break;
  }
  t_newb = 0;
  if (rc == 1) rc = tf__fail(TF_ERR_SERVER_REJECTED, "the lease was refused twice");
  const int cut = cut_by_close(c, rc);
  if (!cut && rc != TF__ERR_NOT_NOW) tf__client_count_lease(c, rc ? t_cause : 0); /* 17.8 lease: a request was made */
  attempt_done(p, !rc && !t_saved);
  *le = t_le;
  le->stopped = t_stopped;
  if (!rc) {
    *accepted = 1;
    tf_mutex_lock(&p->lock);
    const int bad = !strcmp(p->kept_bad, build);
    tf_mutex_unlock(&p->lock);
    /* a lease whose kept copy could not be written is a failure that backs off (its row), never a success that asks again */
    if (bad) newrow_failed(p, build, 0);
    else newrow_clear(p);
    return 0;
  }
  if (!cut && !t_stopped && rc != TF__ERR_NOT_NOW && tf__http_answer(NULL, NULL) != seq0) newrow_failed(p, build, t_retry_after);
  return rc;
}

/* On the Client's timer: the Core's tick (the lease's clock, the day's audio, the recited journal, the saved state),
 * and the refresh when it is due. The manifest of the build in use is the one on disk. */
void tf__pm_tick(TfClient *c, const char *build_dir, const char *build) {
  TfPm *p = *slot(c);
  if (!p) return;
  qlc_lease_status s;
  tf_mutex_lock(&p->lock);
  qlc_tick(p->core, &s);
  tf_mutex_unlock(&p->lock);
  if (!build_dir || !build || !s.has_lease || s.stopped || p->route_off || !(s.refresh_due || !s.valid)) return;
  if (p->next_try && now_s() < p->next_try) return;
  if (tf__pm_window_on(p)) return; /* 44.5: no lease swapped in under a window (it puts the build in use's back itself) */
  /* 44.6 item 5: no lease is asked within TF_LEASE_FLOOR_S of a good one for the build while the one held is valid */
  if (s.valid && good_recent(p, build)) return;
  const int told = !strcmp(p->build, build); /* 44.6 item 6: an attempt for a build whose lease the Core does not hold is not told */
  char *mp = tf_path_join(build_dir, "manifest.json"), *text = NULL;
  size_t n = 0;
  TfJson *m = mp && !tf_read_file(mp, &text, &n) ? tf_json_parse(text, n, NULL) : NULL;
  free(mp);
  int rc = -1, asked = 0, cut = 0;
  if (m) {
    int renewed = 0;
    attempt_begin(p);
    const unsigned seq0 = tf__http_answer(NULL, NULL);
    t_stopped = 0;
    t_retry_after = 0;
    for (int attempt = 0; attempt < 2; ++attempt) {
      if (!tf__ikey_cert(p->ik) || tf__ikey_cert_exp(p->ik) - now_s() < 3600) {
        rc = tf__pm_attest(c, p); /* waits until the model is closed */
        if (rc) break;
      }
      rc = lease_once(c, p, text, n, m, build, &renewed);
      if (rc != 1) break;
    }
    /* 18.4.7.1: a background attempt that brought no lease is told to the Core too; 4.0.2: one the Client's close cancelled
     * is no attempt (read before attempt_done, which ends the close's wait) */
    cut = rc && rc != TF__ERR_NOT_AVAILABLE && cut_by_close(c, rc);
    if (rc && rc != TF__ERR_NOT_AVAILABLE && !cut && told)
      attempt_ended(p, seq0, rc == TF__ERR_NETWORK ? TF_ERR_NEEDS_CONNECTION : rc == 1 ? TF_ERR_SERVER_REJECTED : TF_ERR_DOWNLOAD_FAILED, t_stopped);
    attempt_done(p, !rc && !t_saved);
    asked = tf__http_answer(NULL, NULL) != seq0;
  }
  if (cut) {
    tf__clear_error();
    tf_json_free(m);
    free(text);
    return;
  }
  if (m && rc != TF__ERR_NOT_AVAILABLE) tf__client_count_lease(c, rc ? (rc == 1 ? 6 : t_cause) : 0);
  if (rc && rc != TF__ERR_NOT_AVAILABLE) tf__cause_silent(); /* 24.1: the background refresh failed (not on the network) */
  if (rc && t_stopped) {
    row_ended(p); /* 18.4.7.3 item 5: a verified stop ends the row */
  } else if (rc && (asked || !p->next_try)) {
    /* 18.4.7.3: 600 to 1800 s drawn afresh, the answer's Retry-After as a floor (4.0.1 let it replace the step: 503
     * lease_unavailable's 30 s made a lease outage a 30 s retry loop) */
    row_failed(p, t_retry_after);
  } else if (rc) {
    /* a refresh that met a held route asked nothing: the next attempt after the hold */
    p->next_try = now_s() + (t_retry_after > 0 ? t_retry_after : lease_step());
    row_save(p);
  } else {
    row_ended(p);
  }
  tf__clear_error(); /* a background refresh is never the app's error */
  tf_json_free(m);
  free(text);
}

/* ------------------------------------------------------------------ install and open */
int tf__pm_install_calls; /* tests: the installs asked (of the Core or the busy hook) */
int tf__pm_install_fail_status, tf__pm_install_fail_detail; /* tests: qlc_install is not called and fails so (0: never) */
static _Thread_local int t_inst_st, t_inst_d;
int tf__pm_install_status(int *detail) {
  if (detail) *detail = t_inst_d;
  return t_inst_st;
}
int tf__pm_install(TfPm *p, const char *build_dir, const char *manifest, size_t mn, const char *decoded_path) {
  tf_mutex_lock(&p->lock);
  tf__pm_install_calls++;
  tf__plat_set_build(p->plat, build_dir);
  const int st = tf__pm_install_busy_test ? QLC_E_BUSY : tf__pm_install_fail_status ? tf__pm_install_fail_status : qlc_install(p->core, manifest, mn, decoded_path);
  const int d = tf__pm_install_fail_status ? tf__pm_install_fail_detail : qlc_detail(p->core);
  t_inst_st = st;
  t_inst_d = st ? d : 0;
  tf_mutex_unlock(&p->lock);
  t_core_stage = "download"; /* a container the Core refuses at its install is the download's */
  const int rc = st ? tf__pm_error(st, d) : 0;
  t_core_stage = NULL;
  return rc;
}

/* 4.1.0: the Core status and detail of this thread's last open that failed (0 after one that opened) */
static _Thread_local int t_open_st, t_open_d;
/* 44.6 item 4: detail 5 (build), 6 (key id) or 7 (model): the Core holds another build's lease */
int tf__pm_open_lease_other(void) {
  return t_open_st == QLC_E_LEASE && (t_open_d == QLC_D_LEASE_KEY_ID || t_open_d == QLC_D_LEASE_BUILD || t_open_d == QLC_D_LEASE_MODEL);
}
int tf__pm_open_detail(void) { return t_open_d; }
int tf__pm_open_status(void) { return t_open_st; }
void tf__pm_open_status_reset(void) { t_open_st = t_open_d = 0; }
int tf__pm_open_calls; /* tests: the opens asked of the Core (or of the test hook) */
qlc_model *tf__pm_open(TfPm *p, const char *build_dir, const char *manifest, size_t mn, const char *context, int threads, int rate, int pin) {
  qlc_open_options o = qlc_open_default_options();
  o.context = context;
  o.threads = threads;
  o.sample_rate = rate == 16000 ? 0 : rate;
  o.no_pin = pin ? (pin < 0 ? 1 : 0) : -1;
  int st = 0;
  tf_mutex_lock(&p->lock);
  tf__plat_set_build(p->plat, build_dir);
  tf__pm_open_calls++;
  /* tests: the hook's status (and detail) instead of the Core's, for every open or, with fail_times, the next ones only */
  const int sim = tf__pm_open_fail_status, sim_d = tf__pm_open_fail_detail;
  if (sim && tf__pm_open_fail_times > 0 && --tf__pm_open_fail_times == 0) tf__pm_open_fail_status = tf__pm_open_fail_detail = 0;
  qlc_model *m = sim ? NULL : qlc_model_open(p->core, manifest, mn, &o, &st);
  const int d = sim ? sim_d : qlc_detail(p->core);
  if (sim) st = sim;
  if (m) {
    p->open_models++;
    p->refs++;
  }
  tf_mutex_unlock(&p->lock);
  t_open_st = m ? 0 : st;
  t_open_d = m ? 0 : d;
  if (!m) {
    t_core_open = 1; /* 24.3: the open's status names the report's error_code */
    tf__pm_error(st, d);
    t_core_open = 0;
  } else if (tf__pm_grace(p, NULL)) {
    grace_report(p); /* 24.1 item 2: each open in grace (18.4.7.1) */
  }
  return m;
}

void tf__pm_close(TfPm *p, qlc_model *m) {
  if (!p || !m) return;
  qlc_model_close(m);
  tf_mutex_lock(&p->lock);
  p->open_models--;
  tf_cond_signal(&p->cv);
  tf_mutex_unlock(&p->lock);
  pm_drop(p);
}

/* 4.0.3: the Core holds one open model (a second qlc_model_open is QLC_E_BUSY) and the Clients of a storage folder
 * share its Core (4.0.2), so the open model is the folder's: one Model of the folder at a time has it, `holder`, read and
 * changed under the host's lock (tf_model.c slot_take). The waits are on `cv` (shared with the lease attempts: every
 * waiter checks its own condition again). */
TfModel *tf__pm_holder(TfPm *p) { return p ? p->holder : NULL; }
void tf__pm_set_holder(TfPm *p, TfModel *m) { p->holder = m; }
void tf__pm_wait(TfPm *p, long ms) { tf_cond_wait_ms(&p->cv, &p->lock, ms); }
void tf__pm_notify(TfPm *p) { tf_cond_signal(&p->cv); }
/* a Model's open model closed under the host's lock. Never the host's last reference: the Model holds its own
 * (tf__pm_retain) until its close */
void tf__pm_close_held(TfPm *p, qlc_model *m) {
  qlc_model_close(m);
  p->open_models--;
  p->refs--;
  tf_cond_signal(&p->cv);
}

int tf__pm_status(TfPm *p, qlc_lease_status *s) {
  memset(s, 0, sizeof *s);
  if (!p) return -1;
  tf_mutex_lock(&p->lock);
  const int rc = qlc_tick(p->core, s);
  tf_mutex_unlock(&p->lock);
  return rc;
}

/* tests (tf40_tests lifetime): lease.json written for `build` as from a lease issued at `iat` */
void tf__pm_test_rec_save(TfPm *p, const char *build, long long iat) {
  if (!p) return;
  tf_mutex_lock(&p->lock);
  snprintf(p->build, sizeof p->build, "%s", build);
  p->lease_iat = iat;
  rec_save(p);
  tf_mutex_unlock(&p->lock);
}
void tf__pm_lock(TfPm *p) { tf_mutex_lock(&p->lock); }
void tf__pm_unlock(TfPm *p) { tf_mutex_unlock(&p->lock); }

const char *tf__lease_test_base; /* tests: a stand-in server's base (http://127.0.0.1) is taken */
int tf__pm_open_fail_status;     /* tests: qlc_model_open is not called and fails with this status (0: never) */
int tf__pm_install_busy_test;    /* tests: qlc_install is not called and refuses as beside a model that reads the file */
int tf__pm_open_fail_detail;     /* tests: the detail of that failure (qlc_detail's) */
int tf__pm_open_fail_times;      /* tests: 0 every open fails so; n: the next n opens, then the hook is off */
