/* SDK 4.1.0: an update never stops a working install (UPDATE_41.md, section 44) and an install that a take holds back is
 * "not now". Included by tf40_tests.c after tf40_api_tests.inc.
 *
 *   tf40_tests update_outcomes <data>          vectors/update_outcomes_44.json, every case through C's classifier
 *   tf40_tests update <nowait40 fixture> <work>
 *
 * On the stand-in server with the fixture's two builds: b1 and its update b2 (make_flow40.py --contexts: its own version
 * and key id, as a production update has, its signed config and its lease for the same install). The stand-in Core opens
 * no engine of either build (no model data): an open ends at the engine. A trial's open and warm chunk that pass are the
 * test hook's (tf__trial_test_open), and so is a process that dies there; a Core refusal at the trial's open is
 * tf__pm_open_fail_status's.
 *
 *   44.11 item 1  the build in use open while the new build downloads (no lease, no Core call) and installs in a window;
 *                 after the window it opens with no request; a take started in the window ends it with no hold
 *   item 3        a passed trial: the switch at the next open (current.json written and confirmed), the old build pruned
 *                 only then; a record that cannot be written leaves the build in use
 *   item 4        a death at the trial's open: not now and a hold; a second: failed, reported once, recorded, not fetched
 *                 again; a death outside the sentinel counts nothing
 *   item 5        the new build's lease refused (403, 404 build_unknown, 503): not now, no report, nothing of the build
 *                 in use's grace or row, no qlc_lease_attempt
 *   item 6        QLC_E_FILE after a fresh install: failed; on device forms an earlier process left: not now, removed
 *   item 7        the trial's lease answer's time goes to the Core before its accept; with the real test Core of the c4 line, a
 *                 clock 2 days ahead takes the fresh lease because of it
 *   item 8        the lease floor; the hold read back after a restart; one re-lease per open, one request per 30 min */

static int upd_has(const char *work, const char *rel, const char *needle) {
  char p[1300];
  snprintf(p, sizeof p, "%s/%s", work, rel);
  char *t = NULL;
  size_t n = 0;
  const int ok = !tf_read_file(p, &t, &n) && t && (!needle || strstr(t, needle));
  free(t);
  return ok;
}
static int upd_exists(const char *work, const char *rel) {
  char p[1300];
  snprintf(p, sizeof p, "%s/%s", work, rel);
  return tf_file_exists(p);
}
static void upd_rm(const char *work, const char *rel) {
  char p[1300];
  snprintf(p, sizeof p, "%s/%s", work, rel);
  remove(p);
}
/* lease requests that named b2 (1) or b1 (0) since the stand-in's reset */
static int upd_leases(int b2) {
  int n = 0;
  for (int i = 0; i < g_f.n_lease_b2; ++i) n += g_f.lease_b2[i] == b2;
  return n;
}
static void upd_forget(void) {
  tf_mutex_lock(&g_f_lock);
  g_f.n_req = 0;
  g_f.n_lease_b2 = 0;
  g_f.b2_files = g_f.b2_manifests = 0;
  g_f.leases = 0;
  tf_mutex_unlock(&g_f_lock);
}
/* the trial's open and warm chunk, as the hook says: 0 through, 1 the process dies at g_die_at, else that Core status */
static int g_die_at, g_fail_at, g_fail_st;
static int upd_trial_hook(int stage) {
  if (stage == g_die_at) return 1;
  if (stage == g_fail_at) return g_fail_st;
  return 0;
}
static void upd_hooks(int die_at, int fail_at, int fail_st) {
  g_die_at = die_at, g_fail_at = fail_at, g_fail_st = fail_st;
  tf__trial_test_open = upd_trial_hook;
}
static void upd_hooks_off(void) {
  tf__trial_test_open = NULL;
  g_die_at = g_fail_at = -1;
  g_fail_st = 0;
}
static char g_b2_version[24];
static const char *upd_b2_version(const TfJson *fx) {
  TfJson *m = tf_json_parse(S(fx, "b2_manifest"), strlen(S(fx, "b2_manifest")), NULL);
  snprintf(g_b2_version, sizeof g_b2_version, "%s", tf_json_str(tf_json_get(m, "version")) ? tf_json_str(tf_json_get(m, "version")) : "");
  tf_json_free(m);
  return g_b2_version;
}
/* b1 installed and current, the config then naming b2; with prefetch_b2 the prefetch that downloads b2 and runs its trial */
static TfClient *rv_two(const char *work, const char *name, int prefetch_b2, char *w, size_t wn) {
  snprintf(w, wn, "%s/%s", work, name);
  fake_reset(LEASE_OK);
  TfClient *c = flow_client(w);
  if (!c || tf_client_prefetch(c, NULL)) {
    if (c) tf_client_destroy(c);
    return NULL;
  }
  g_f.cfg = "b2_config";
  /* b2's trial, with no model open: its open out of memory (the stand-in Core refuses the vector build's manifest, which
   * would fail it): not now, b2 installed and held, b1 current */
  if (prefetch_b2) upd_hooks(-1, TF_TRIAL_OPEN, QLC_E_NOMEM);
  const int pre_b2 = prefetch_b2 ? tf_client_prefetch(c, NULL) : 0;
  upd_hooks_off();
  if (pre_b2) {
    tf_client_destroy(c);
    g_f.cfg = NULL;
    return NULL;
  }
  upd_forget();
  return c;
}
static int rv_engine_error(void) { return tf_last_error() && strstr(tf_last_error(), "not one the Core takes") != NULL; }

/* ------------------------------------------------------------------ 44.10: the vectors */
static int t_update_outcomes(const char *data) {
  TfJson *v = load_json(data, "update_outcomes_44.json");
  if (!v) return 2;
  const TfJson *cases = tf_json_get(v, "cases");
  const int want = (int)N(tf_json_get(v, "counts"), "cases");
  int n = 0, bad = 0, failed = 0, passed = 0, not_now = 0;
  for (int i = 0; cases && i < cases->n; ++i, ++n) {
    const TfJson *k = &cases->kids[i], *er = tf_json_get(k, "error");
    TfTrialEnd e;
    memset(&e, 0, sizeof e);
    e.stage = tf__trial_stage_of(S(k, "stage"));
    const char *kind = S(er, "kind");
    e.kind = !strcmp(kind, "core") ? TF_END_CORE : !strcmp(kind, "http") ? TF_END_HTTP : !strcmp(kind, "platform") ? TF_END_PLATFORM : TF_END_NONE;
    const TfJson *cs = tf_json_get(er, "core_status"), *cd = tf_json_get(er, "core_detail"), *hs = tf_json_get(er, "http_status");
    e.core_status = cs && cs->type == TJ_NUM ? (int)cs->num : 0;
    e.core_detail = cd && cd->type == TJ_NUM ? (int)cd->num : 0;
    e.http_status = hs && hs->type == TJ_NUM ? (int)hs->num : 0;
    const char *code = tf_json_str(tf_json_get(er, "error_code")), *plat = tf_json_str(tf_json_get(er, "platform"));
    snprintf(e.code, sizeof e.code, "%s", code ? code : "");
    snprintf(e.platform, sizeof e.platform, "%s", plat ? plat : "");
    e.fresh = tf_json_get(k, "fresh_install")->boolean;
    e.re_leased = tf_json_get(k, "re_leased")->boolean;
    e.after_lease = tf_json_get(k, "after_lease")->boolean;
    e.deaths = (int)N(k, "crashes_with_sentinel");
    TfTrialOutcome o;
    tf__trial_classify(&e, &o);
    const char *exp = S(k, "expected"), *rc = tf_json_str(tf_json_get(k, "report_code")), *sig = tf_json_str(tf_json_get(k, "signal"));
    const char *got = o.outcome == TF_TRIAL_PASSED ? "passed" : o.outcome == TF_TRIAL_FAILED ? "failed" : "not_now";
    const int ok = e.stage >= 0 && !strcmp(got, exp) && o.hold_s == (long long)N(k, "hold_s") && o.report == (int)tf_json_get(k, "report")->boolean &&
                   (rc ? o.report && !strcmp(o.code, rc) : !o.report) && (sig ? o.signal && !strcmp(o.signal, sig) : !o.signal);
    if (!ok) {
      bad++;
      fprintf(stderr, "update_outcomes: %s: got %s hold %lld report %s signal %s; want %s hold %lld report %s signal %s\n", S(k, "name"), got, o.hold_s,
              o.report ? o.code : "none", o.signal ? o.signal : "none", exp, (long long)N(k, "hold_s"), rc ? rc : "none", sig ? sig : "none");
    }
    failed += o.outcome == TF_TRIAL_FAILED, passed += o.outcome == TF_TRIAL_PASSED, not_now += o.outcome == TF_TRIAL_NOT_NOW;
  }
  CHECK(n == want && want == 71 && !bad, "44.10: %d of %d cases (the file says %d) through C's classifier, %d differ; %d passed, %d failed, %d not now", n - bad, n,
        want, bad, passed, failed, not_now);
  tf_json_free(v);
  return done("update_outcomes");
}

/* ------------------------------------------------------------------ 44.6 item 4: one re-lease per open */
static void upd_refused_open(const char *work) {
  char w[1100];
  snprintf(w, sizeof w, "%s/u1", work);
  fake_reset(LEASE_OK);
  TfClient *c = flow_client(w);
  const int pre = c ? tf_client_prefetch(c, NULL) : -1;
  TfModel *m = pre == 0 ? nw_model(c) : NULL;
  CHECK(m != NULL, "update 1: b1 on disk and its Model (%s)", m ? "ok" : tf_last_error());
  if (!m) {
    if (c) tf_client_destroy(c);
    return;
  }
  static const struct {
    int detail, again;
    const char *name;
  } k[] = {{QLC_D_LEASE_KEY_ID, 1, "another key id"}, {QLC_D_LEASE_BUILD, 1, "another build"}, {QLC_D_LEASE_MODEL, 1, "another model"},
           {QLC_D_LEASE_SIGNATURE, 0, "a signature"}};
  for (size_t i = 0; i < sizeof k / sizeof k[0]; ++i) {
    upd_forget();
    tf__pm_open_fail_status = QLC_E_LEASE;
    tf__pm_open_fail_detail = k[i].detail;
    tf__pm_open_fail_times = 1;
    const int o0 = tf__pm_open_calls, r0 = tf__pm_restores;
    qlc_stream *zs = tf__model_stream(m, "c16_l64", 16000);
    const int opens = tf__pm_open_calls - o0, leases = g_f.leases, b1 = upd_leases(0), kept = tf__pm_restores - r0;
    tf__pm_open_fail_status = tf__pm_open_fail_detail = tf__pm_open_fail_times = 0;
    /* the second open reaches the stand-in Core, which refuses the vector build's engine: never a lease refusal. The
     * folder's own lease comes back from the kept one (the prefetch's), with no request */
    CHECK(!zs && opens == (k[i].again ? 2 : 1) && kept == (k[i].again ? 1 : 0) && leases == 0 && b1 == 0,
          "update 1 (%s): the open refused for the lease: %d open(s), b1's kept lease taken again %d time(s), %d request(s); want %d, %d and 0",
          k[i].name, opens, kept, leases, k[i].again ? 2 : 1, k[i].again ? 1 : 0);
    if (k[i].again)
      CHECK(tf_last_error() && !strstr(tf_last_error(), "lease was refused"), "update 1 (%s): the error is the second open's, the Core's own (%s)", k[i].name,
            tf_last_error() ? tf_last_error() : "none");
  }
  tf_model_close(m);
  tf_client_destroy(c);
}

/* ------------------------------------------------------------------ 44.11 item 1: the new build beside the open one */
static TfPm *g_hook_pm;
static void upd_take_starts(int stage) {
  (void)stage;
  tf__pm_window_stop(g_hook_pm); /* a take starts on another thread (tf_session.c does this before the take) */
}
static void upd_ios(const TfJson *fx, const char *work) {
  const char *b1 = S(fx, "build"), *b2 = S(fx, "b2_build");
  char w[1100], rel[200];
  TfClient *c = rv_two(work, "u2", 0, w, sizeof w);
  TfModel *m1 = c ? nw_model(c) : NULL;
  if (!m1) {
    CHECK(0, "update 2: setup");
    if (c) tf_client_destroy(c);
    g_f.cfg = NULL;
    return;
  }
  upd_forget();
  const int told0 = tf__pm_attempts_told, r0 = tf__pm_restores, i0 = tf__pm_install_calls;
  const int rc = tf_client_prefetch(c, NULL);
  /* the lease of b2 came after every one of its files: the download asked for none */
  /* the download came whole before any lease request (the stand-in's lease then names another folder of the models hosts:
   * the files come again from there, 38.6) */
  int b2_before = 0, first_lease = -1;
  for (int i = 0; i < g_f.n_req && i < 160; ++i) {
    if (strstr(g_f.req[i], "/v1/model-key") && first_lease < 0) first_lease = i;
    if (first_lease < 0 && strstr(g_f.req[i], b2)) b2_before++;
  }
  snprintf(rel, sizeof rel, "models/%s.install", b2);
  CHECK(rc == 0 && b2_before >= 2 && first_lease > 0 && upd_leases(1) == 1 && upd_has(w, rel, "installed"),
        "update 2 (44.2 item 1): b1 open, the prefetch downloads b2 beside it with no lease (%d requests of b2 before the first lease request), "
        "then leases it (%d) and installs it in a window (%s)",
        b2_before, upd_leases(1), tf_error_name(rc));
  CHECK(tf__pm_install_calls > i0 && upd_has(w, "models/current.test.json", b1) && upd_has(w, "install/lease.json", b1) && tf__pm_restores > r0 &&
            !upd_exists(w, "models/trial.json") && tf__pm_attempts_told == told0,
        "update 2 (44.5): after the window b1 is current, its kept lease back in the Core with no request (%d put back), the trial waits for an "
        "open (no model may open now), nothing told to the Core (%d)",
        tf__pm_restores - r0, tf__pm_attempts_told - told0);
  upd_forget();
  tf__pm_open_status_reset();
  qlc_stream *zs = tf__model_stream(m1, "c16_l64", 16000);
  CHECK(!zs && g_f.leases == 0 && tf__pm_open_status() != QLC_E_LEASE,
        "update 2 (44.11 item 1): b1 opens again with no request (%d) and no open refused for another build's lease (the stand-in's engine: %d)", g_f.leases,
        tf__pm_open_status());
  tf_model_close(m1);
  tf_client_destroy(c);
  g_f.cfg = NULL;

  /* a take that starts during the window ends it at once: not now, no hold, b1's lease back */
  c = rv_two(work, "u2b", 0, w, sizeof w);
  m1 = c ? nw_model(c) : NULL;
  g_hook_pm = c ? tf__pm(c) : NULL;
  tf__trial_test_hook = upd_take_starts;
  const int r1 = tf__pm_restores;
  const int rc2 = c ? tf_client_prefetch(c, NULL) : -1;
  tf__trial_test_hook = NULL;
  snprintf(rel, sizeof rel, "models/%s.install", b2);
  CHECK(m1 && rc2 == 0 && upd_leases(1) == 1 && !upd_exists(w, "models/trial_hold.json") && upd_has(w, "install/lease.json", b1) && tf__pm_restores > r1 &&
            upd_has(w, rel, "downloading"),
        "update 2 (44.7 item 2): a take started in the window: it ended between files, no hold, b1's lease back first (%d), b2 not installed",
        tf__pm_restores - r1);
  if (m1) tf_model_close(m1);
  if (c) tf_client_destroy(c);
  g_f.cfg = NULL;
}

/* ------------------------------------------------------------------ 44.11 item 3: the switch */
static void upd_switch(const TfJson *fx, const char *work) {
  const char *b1 = S(fx, "build"), *b2 = S(fx, "b2_build");
  char w[1100], rel[200];
  TfClient *c = rv_two(work, "u3", 0, w, sizeof w);
  upd_hooks(-1, -1, 0);
  const int rc = c ? tf_client_prefetch(c, NULL) : -1;
  upd_hooks_off();
  CHECK(c && rc == 0 && upd_has(w, "models/trial.json", "\"passed\":true") && upd_has(w, "models/current.test.json", b1) && upd_has(w, "install/lease.json", b1),
        "update 3: no model open, the prefetch's trial passed (lease, install, open, one warm chunk, close); b1 still current, its lease back");
  upd_forget();
  TfModel *m = c ? tf_client_model(c, NULL) : NULL;
  snprintf(rel, sizeof rel, "models/%s/manifest.json", b1);
  CHECK(!m && upd_has(w, "models/current.test.json", b2) && upd_exists(w, rel) && !g_f.leases && upd_has(w, "install/lease.json", b2) &&
            !upd_exists(w, "models/trial.json"),
        "update 3 (44.2 item 3): the next open switches: current.json names b2 (confirmed), b2's kept lease in the Core with no request (%d), b1 kept "
        "until a b2 Model opens (the stand-in's engine refused it)",
        g_f.leases);
  if (c) tf__store_prune(c, b2);
  CHECK(!upd_exists(w, rel), "update 3: the prune after the switch takes b1");
  if (c) tf_client_destroy(c);
  g_f.cfg = NULL;

  /* a record that cannot be written (a kill between the temporary file and the rename leaves the old one): not now, b1 */
  c = rv_two(work, "u3b", 0, w, sizeof w);
  upd_hooks(-1, -1, 0);
  if (c) tf_client_prefetch(c, NULL);
  upd_hooks_off();
  tf__store_current_cut_test = 1; /* (a read-only file would not do it for root, as the Linux runner's tests may run) */
  m = c ? tf_client_model(c, NULL) : NULL;
  tf__store_current_cut_test = 0;
  snprintf(rel, sizeof rel, "models/%s/manifest.json", b1);
  CHECK(c && !m && rv_engine_error() && upd_has(w, "models/current.test.json", b1) && upd_exists(w, rel) && upd_has(w, "models/trial.json", "\"passed\":true"),
        "update 3: current.json could not be written: b1 opens (the stand-in's engine), stays on disk, the passed trial switches at a later open");
  if (c) tf_client_destroy(c);
  g_f.cfg = NULL;
}

/* ------------------------------------------------------------------ 44.11 item 4: deaths */
static void upd_deaths(const TfJson *fx, const char *work) {
  const char *b1 = S(fx, "build"), *b2 = S(fx, "b2_build");
  char w[1100], rel[200], want[80];
  TfClient *c = rv_two(work, "u4", 0, w, sizeof w);
  upd_hooks(TF_TRIAL_OPEN, -1, 0);
  if (c) tf_client_prefetch(c, NULL);
  upd_hooks_off();
  CHECK(c && upd_has(w, "models/trial.json", "\"stage\":\"open\""), "update 4: the process dies at the trial's open: the sentinel is on the disk");
  if (c) tf_client_destroy(c);
  c = flow_client_in(w);
  upd_forget();
  if (c) tf_client_prefetch(c, NULL);
  CHECK(c && upd_has(w, "models/trial.json", "\"deaths\":1") && upd_has(w, "models/trial.json", "\"stage\":\"\"") && upd_has(w, "models/trial_hold.json", b2) &&
            !upd_exists(w, "models/failed.json") && !upd_has(w, "issues.json", "trial:") && !upd_leases(1) && upd_has(w, "install/lease.json", b1),
        "update 4 (44.4): the next start counts one death: not now, the hold, no report; the hold read back keeps b2's lease from being asked (%d)",
        upd_leases(1));
  if (c) tf_client_destroy(c);
  /* after the hold: the trial again (from the device forms), and a second death */
  upd_rm(w, "models/trial_hold.json");
  c = flow_client_in(w);
  upd_hooks(TF_TRIAL_OPEN, -1, 0);
  if (c) tf_client_prefetch(c, NULL);
  upd_hooks_off();
  if (c) tf_client_destroy(c);
  c = flow_client_in(w);
  if (c) tf_client_prefetch(c, NULL);
  snprintf(rel, sizeof rel, "models/%s", b2);
  snprintf(want, sizeof want, "\"revision\":\"%s\"", upd_b2_version(fx));
  CHECK(c && upd_has(w, "models/failed.json", b2) && upd_has(w, "models/failed.json", "\"code\":\"crash\"") &&
            upd_has(w, "models/failed.json", "\"stage\":\"open\"") && upd_has(w, "issues.json", "\"code\":\"trial:open:crash\"") &&
            upd_has(w, "issues.json", want) && !upd_exists(w, rel) && upd_has(w, "models/current.test.json", b1),
        "update 4 (44.4): the second death fails b2: one update_failed trial:open:crash with b2's version, the failed-build record, b2's files gone");
  upd_forget();
  if (c) tf_client_prefetch(c, NULL);
  CHECK(!g_f.b2_manifests && !g_f.b2_files && !upd_leases(1), "update 4: b2 failed: not downloaded or leased again while the config names it (%d, %d, %d)",
        g_f.b2_manifests, g_f.b2_files, upd_leases(1));
  {
    char p[1300], *t = NULL;
    size_t n = 0;
    snprintf(p, sizeof p, "%s/issues.json", w);
    int k = 0;
    for (const char *q = !tf_read_file(p, &t, &n) && t ? t : ""; (q = strstr(q, "\"code\":\"trial:")) != NULL; ++q) ++k;
    free(t);
    CHECK(k == 1, "update 4: reported once (%d)", k);
  }
  g_f.cfg = NULL;
  if (c) tf_client_prefetch(c, NULL);
  CHECK(!upd_exists(w, "models/failed.json"), "update 4: a config that names another build ends the failed-build record");
  if (c) tf_client_destroy(c);

  /* a death in a window after b2's lease was accepted (the Core still holds it at the next start): not now with the hold, and
   * b1's kept lease back before any open (44.5 item 2; vectors install_kill) */
  c = rv_two(work, "u4c", 0, w, sizeof w);
  TfModel *m1 = c ? nw_model(c) : NULL;
  if (c) tf_client_prefetch(c, NULL); /* b1 open: b2 leased and installed in a window, b1's lease back */
  if (m1) tf_model_close(m1);
  const int took = c && !tf__pm_put_back(tf__pm(c), b2) && upd_has(w, "install/lease.json", b2); /* as when the process died there */
  if (c) tf_client_destroy(c);
  c = flow_client_in(w);
  if (c) tf_client_model(c, NULL);
  CHECK(took && upd_has(w, "models/trial_hold.json", b2) && upd_has(w, "install/lease.json", b1) && !upd_exists(w, "models/failed.json"),
        "update 4: a death in the window after b2's lease: the next start holds b2 (not now) and puts b1's kept lease back before the open");
  if (c) tf_client_destroy(c);
  g_f.cfg = NULL;

  /* a death outside the sentinel (killed during a lease that brings no answer) counts nothing */
  c = rv_two(work, "u4b", 0, w, sizeof w);
  g_f.b2_fail = -1;
  if (c) tf_client_prefetch(c, NULL);
  g_f.b2_fail = 0;
  if (c) tf_client_destroy(c);
  c = flow_client_in(w);
  if (c) tf_client_model(c, NULL);
  CHECK(c && !upd_exists(w, "models/trial.json") && !upd_exists(w, "models/trial_hold.json") && !upd_exists(w, "models/failed.json"),
        "update 4: a lease with no answer, then a new start: nothing counted, no hold");
  if (c) tf_client_destroy(c);
  g_f.cfg = NULL;
}

/* ------------------------------------------------------------------ 44.11 item 5: refusals of the new build's lease */
static void upd_refusals(const TfJson *fx, const char *work) {
  const char *b1 = S(fx, "build"), *b2 = S(fx, "b2_build");
  static const struct {
    int status;
    const char *body;
  } k[] = {{403, "{\"error\":\"app_blocked\"}"}, {404, "{\"error\":\"build_unknown\"}"}, {503, "{\"error\":\"lease_unavailable\"}"}};
  for (size_t i = 0; i < sizeof k / sizeof k[0]; ++i) {
    char w[1100], name[16];
    snprintf(name, sizeof name, "u5_%u", (unsigned)i);
    TfClient *c = rv_two(work, name, 0, w, sizeof w);
    TfPm *p = c ? tf__pm(c) : NULL;
    if (!p) {
      CHECK(0, "update 5: setup");
      if (c) tf_client_destroy(c);
      continue;
    }
    long long until0 = 0, until1 = 0;
    const int grace0 = tf__pm_grace(p, &until0), told0 = tf__pm_attempts_told, fails0 = tf__pm_fails(p), r0 = tf__pm_restores;
    const long long next0 = tf__pm_next_try(p);
    g_f.b2_fail = k[i].status, g_f.b2_fail_body = k[i].body;
    const int rc = tf_client_prefetch(c, NULL);
    g_f.b2_fail = 0, g_f.b2_fail_body = NULL;
    const int grace1 = tf__pm_grace(p, &until1);
    char *day = tf__client_day_body(c);
    const long long nt = tf__pm_new_next_try(p, b2), now = (long long)time(NULL);
    CHECK(rc == 0 && upd_leases(1) >= 1 && !upd_exists(w, "models/failed.json") && !upd_has(w, "issues.json", "update_failed") && grace0 == grace1 &&
              until0 == until1 && tf__pm_attempts_told == told0 && tf__pm_fails(p) == fails0 && tf__pm_next_try(p) == next0 &&
              upd_has(w, "install/lease.json", b1) && !upd_exists(w, "models/trial_hold.json") && tf__pm_restores == r0,
          "update 5 (%d): b2's lease refused: not now, no report, no hold; b1's grace, row and failure count as before, nothing told to the Core "
          "(%d), nothing put back (%d: the Core never left b1's lease, 44.5 item 4)",
          k[i].status, tf__pm_attempts_told - told0, tf__pm_restores - r0);
    CHECK(day && !strstr(day, "\"failed\":1") && nt >= now + 600 - 5 && nt <= now + 1800 + 5,
          "update 5 (%d): no failed download; b2's attempts wait in a row of their own (%lld s)", k[i].status, nt - now);
    free(day);
    tf_client_destroy(c);
    g_f.cfg = NULL;
  }
}

/* ------------------------------------------------------------------ 44.11 item 6: QLC_E_FILE */
static void upd_file(const TfJson *fx, const char *work) {
  const char *b1 = S(fx, "build"), *b2 = S(fx, "b2_build");
  char w[1100], rel[200];
  /* after a fresh install: failed */
  TfClient *c = rv_two(work, "u6a", 0, w, sizeof w);
  tf__pm_open_fail_status = QLC_E_FILE, tf__pm_open_fail_detail = 14, tf__pm_open_fail_times = 1;
  if (c) tf_client_prefetch(c, NULL);
  tf__pm_open_fail_status = tf__pm_open_fail_detail = tf__pm_open_fail_times = 0;
  CHECK(c && upd_has(w, "models/failed.json", "\"code\":\"file:14\"") && upd_has(w, "issues.json", "\"code\":\"trial:open:file:14\"") &&
            upd_has(w, "models/current.test.json", b1),
        "update 6: a device form refused (tag) after the trial's own install: failed, trial:open:file:14");
  if (c) tf_client_destroy(c);
  g_f.cfg = NULL;
  /* on device forms an earlier process left: not now, those forms removed, the next trial installs fresh ones */
  c = rv_two(work, "u6b", 0, w, sizeof w);
  TfModel *m1 = c ? nw_model(c) : NULL;
  if (c) tf_client_prefetch(c, NULL); /* b1 open: installed in a window, its open waits */
  if (m1) tf_model_close(m1);
  if (c) tf_client_destroy(c);
  snprintf(rel, sizeof rel, "models/%s.install", b2);
  const int installed = upd_has(w, rel, "installed");
  c = flow_client_in(w);
  tf__pm_open_fail_status = QLC_E_FILE, tf__pm_open_fail_detail = 14, tf__pm_open_fail_times = 1;
  upd_forget();
  if (c) tf_client_prefetch(c, NULL);
  tf__pm_open_fail_status = tf__pm_open_fail_detail = tf__pm_open_fail_times = 0;
  char dev[200];
  snprintf(dev, sizeof dev, "models/%s/dev", b2);
  CHECK(installed && !upd_exists(w, "models/failed.json") && upd_has(w, rel, "downloading") && !upd_exists(w, dev) && upd_has(w, "models/trial_hold.json", b2),
        "update 6: the same on device forms an earlier process installed: not now (with the hold), the forms removed");
  upd_rm(w, "models/trial_hold.json");
  upd_forget();
  upd_hooks(-1, -1, 0);
  if (c) tf_client_prefetch(c, NULL);
  upd_hooks_off();
  CHECK(g_f.b2_files > 0 && upd_has(w, "models/trial.json", "\"passed\":true"), "update 6: the next trial downloads and installs fresh forms (%d files) and passes",
        g_f.b2_files);
  if (c) tf_client_destroy(c);
  g_f.cfg = NULL;
}

/* ------------------------------------------------------------------ 44.8: the trial's lease answer's time before its accept */
static int g_time_calls, g_time_before;
static char g_time_seen[64];
static TfPm *g_time_pm;
static const char *g_time_build;
static int rv_lease_time(qlc_core *core, const char *time, size_t n) {
  (void)core;
  char held[41];
  tf__pm_lease_build(g_time_pm, held);
  g_time_calls++;
  g_time_before += !g_time_build ? held[0] == 0 : strcmp(held, g_time_build) != 0; /* the answer's lease not yet accepted */
  snprintf(g_time_seen, sizeof g_time_seen, "%.*s", (int)(n < 63 ? n : 63), time);
  return QLC_OK;
}
static void rv_signed_time(const TfJson *fx, const char *work) {
  char w[1100];
  snprintf(w, sizeof w, "%s/rt", work);
  fake_reset(LEASE_OK);
  g_f.lease_time = "dGltZQ.c2ln";
  TfClient *c = flow_client(w);
  g_time_pm = c ? tf__pm(c) : NULL;
  g_time_calls = g_time_before = 0;
  g_time_seen[0] = 0;
  g_time_build = NULL;
  tf__lease_time_test = rv_lease_time;
  const int rc = c ? tf_client_prefetch(c, NULL) : -1;
  CHECK(rc == 0 && g_time_calls == 1 && g_time_before == 1 && !strcmp(g_time_seen, "dGltZQ.c2ln"),
        "44.8: the lease answer's time went to qlc_lease_time once, before its accept (%d call(s), %s), and the lease was taken (%s)",
        g_time_calls, g_time_seen, tf_error_name(rc));
  /* the new build's lease in its trial alike */
  g_f.cfg = "b2_config";
  g_time_calls = g_time_before = 0;
  g_time_build = S(fx, "b2_build");
  const int rc2 = c ? tf_client_prefetch(c, NULL) : -1;
  tf__lease_time_test = NULL;
  CHECK(rc2 == 0 && upd_leases(1) == 1 && g_time_calls == 1 && g_time_before == 1,
        "44.8: the trial's lease answer's time went to qlc_lease_time before its accept (%d call(s))", g_time_calls);
  g_f.lease_time = NULL;
  g_f.cfg = NULL;
  if (c) tf_client_destroy(c);
}

/* ------------------------------------------------------------------ 44.11 item 7: a Core whose clock runs 2 days ahead (the
 * real test Core's clock (the c4 line), spec fix 17: its boot counter 2 days on) takes the trial's fresh lease because the answer's
 * signed time went to it first; without the time it refuses the lease as expired */
static void upd_clock_ahead(const TfJson *fx, const char *work) {
  const char *b2 = S(fx, "b2_build");
  for (int sign = 0; sign < 2; ++sign) {
    char w[1100], rel[200];
    set_clock((long long)time(NULL), 1000000, "boot-ahead");
    TfClient *c = rv_two(work, sign ? "u7b" : "u7a", 0, w, sizeof w);
    tf__plat_test_boot_ms = 1000000 + 2LL * 86400 * 1000; /* the Core's clock 2 days ahead of the server's */
    g_f.sign_time = sign;
    upd_hooks(-1, TF_TRIAL_OPEN, QLC_E_NOMEM); /* the trial's open after its lease: not now (the stand-in's manifest) */
    if (c) tf_client_prefetch(c, NULL);
    upd_hooks_off();
    g_f.sign_time = 0;
    qlc_lease_status ls;
    memset(&ls, 0, sizeof ls);
    if (c) tf__pm_status(tf__pm(c), &ls);
    snprintf(rel, sizeof rel, "models/%s.install", b2);
    const long long now = (long long)time(NULL);
    if (sign)
      CHECK(c && upd_leases(1) == 1 && upd_has(w, rel, "installed") && ls.now >= now - 120 && ls.now <= now + 120,
            "update 7 (44.11 item 7): the Core 2 days ahead took b2's fresh lease, its clock set by the answer's signed time (%lld s off)",
            (long long)ls.now - now);
    else
      /* b1's kept lease is past its exp at that clock: b1's lease is asked first (44.5 item 1), and refused as expired too.
       * b1 then cannot be leased (ended past its grace, its attempt failed): the window runs anyway, and
       * b2's fresh lease is refused as expired as well: not now, b2 not installed */
      CHECK(c && upd_leases(0) >= 1 && upd_leases(1) >= 1 && upd_has(w, rel, "downloading") && ls.now > now + 86400,
            "update 7: without the signed time the Core 2 days ahead refuses a fresh lease as expired (b1's, %d request(s)), and b2's in "
            "the window that runs anyway (%d): b2 not installed (%lld s ahead)",
            upd_leases(0), upd_leases(1), (long long)ls.now - now);
    if (c) tf_client_destroy(c);
    g_f.cfg = NULL;
    tf__plat_test_wall_ms = tf__plat_test_boot_ms = -1;
    tf__plat_test_boot_id = NULL;
  }
}

/* ------------------------------------------------------------------ 44.6 item 5: the lease floor */
static void upd_floor(const TfJson *fx, const char *work) {
  const TfJson *l = tf_json_get(fx, "lease");
  const long long iat = N(l, "iat"), refresh = N(l, "refresh_after"), b0 = 3600000;
  load_clock(iat + 60, iat, b0);
  char w[1100];
  snprintf(w, sizeof w, "%s/u8", work);
  fake_reset(LEASE_OK);
  TfClient *c = flow_client(w);
  const int rc = c ? tf_client_prefetch(c, NULL) : -1;
  /* the Core's clock past refresh_after, the SDK's within 30 minutes of the good lease: no request */
  load_clock(refresh + 120, iat, b0);
  tf__now_override = iat + 60 + 600;
  upd_forget();
  if (c) tf__store_tick(c);
  const int within = g_f.leases;
  tf__now_override = iat + 60 + 1800 + 5;
  if (c) tf__store_tick(c);
  const int after = g_f.leases;
  CHECK(rc == 0 && within == 0 && after == 1,
        "update 8 (44.6 item 5): no lease is asked within 30 minutes of a good one while it is valid (%d), one after (%d)", within, after);
  if (c) tf_client_destroy(c);
  load_reset();
}

/* ------------------------------------------------------------------ 44.2, 44.3: the update's own thread (the timer and the
 * app's open start it): b1 open, the new build downloads beside it, leases and installs in a window, the app waiting for
 * none of it */
static void upd_thread(const TfJson *fx, const char *work) {
  const char *b1 = S(fx, "build"), *b2 = S(fx, "b2_build");
  char w[1100], rel[200];
  TfClient *c = rv_two(work, "u9", 0, w, sizeof w);
  TfModel *m1 = c ? nw_model(c) : NULL;
  snprintf(rel, sizeof rel, "models/%s.install", b2);
  if (c) tf__client_refresh_config(c); /* the config naming b2 in force, as the app's open takes it */
  if (c) tf__client_update_kick(c);
  int done = 0;
  for (int i = 0; c && i < 600 && !done; ++i) {
    done = upd_has(w, rel, "installed") && upd_has(w, "install/lease.json", b1);
    if (!done) tf__sleep_ms(50);
  }
  CHECK(m1 && done && upd_leases(1) == 1 && upd_has(w, "models/current.test.json", b1),
        "update 9: the update's thread: b2 downloaded, leased and installed beside the open b1, b1's lease back, b1 current");
  if (m1) tf_model_close(m1);
  if (c) tf_client_destroy(c); /* joins the thread */
  g_f.cfg = NULL;
}

/* 44.3: an app's open that comes during a background trial waits for the trial's open, warm chunk and close */
static TfClient *g_open_c;
static volatile int g_open_done;
static double g_open_end, g_hook_end;
static TfThread g_open_th;
static int g_open_started, g_open_waited;
static void upd_app_open(void *arg) {
  (void)arg;
  TfModel *m = tf_client_model(g_open_c, NULL);
  if (m) tf_model_close(m);
  g_open_end = tf__now_s();
  __atomic_store_n(&g_open_done, 1, __ATOMIC_SEQ_CST);
}
static int upd_open_during(int stage) {
  if (stage == TF_TRIAL_OPEN && !g_open_started) {
    g_open_started = !tf_thread_start(&g_open_th, upd_app_open, NULL);
    tf__sleep_ms(400);
    g_open_waited = !__atomic_load_n(&g_open_done, __ATOMIC_SEQ_CST);
    g_hook_end = tf__now_s();
  }
  return 0;
}
static void upd_open_waits(const TfJson *fx, const char *work) {
  const char *b2 = S(fx, "b2_build");
  char w[1100], rel[200];
  TfClient *c = rv_two(work, "u10", 0, w, sizeof w);
  TfModel *m1 = c ? nw_model(c) : NULL;
  if (c) tf_client_prefetch(c, NULL); /* b1 open: b2 installed in a window, its trial's open waits */
  if (m1) tf_model_close(m1);
  snprintf(rel, sizeof rel, "models/%s.install", b2);
  g_open_c = c;
  g_open_done = g_open_started = g_open_waited = 0;
  tf__trial_test_open = upd_open_during;
  if (c && upd_has(w, rel, "installed")) tf__client_update_kick(c);
  int passed = 0;
  for (int i = 0; c && i < 600 && !passed; ++i) {
    passed = upd_has(w, "models/trial.json", "\"passed\":true");
    if (!passed) tf__sleep_ms(50);
  }
  for (int i = 0; g_open_started && i < 600 && !__atomic_load_n(&g_open_done, __ATOMIC_SEQ_CST); ++i) tf__sleep_ms(50);
  if (g_open_started) tf_thread_join(g_open_th);
  tf__trial_test_open = NULL;
  CHECK(passed && g_open_started && g_open_waited && g_open_end >= g_hook_end,
        "update 10 (44.3): an app's open during a background trial's open waited for its open, warm chunk and close (%s), then went on",
        g_open_waited ? "waited" : "did not wait");
  if (c) tf_client_destroy(c);
  g_f.cfg = NULL;
}

/* ------------------------------------------------------------------ the update's work: leases, windows and the timer */
/* 1 and 5: no window without the build in use's kept lease, valid at the Core's clock (44.5 item 1). An install a 4.0.5 SDK
 * made has none: the build in use's lease is asked first, within its row; the new build is not leased before it is kept. A
 * trial that finds the new build's lease in the Core holds after a not-now (the hold whatever put that lease there) */
static void rv2_kept_first(const TfJson *fx, const char *work) {
  const char *b1 = S(fx, "build"), *b2 = S(fx, "b2_build");
  char w[1100], rel[200];
  TfClient *c = rv_two(work, "v1", 0, w, sizeof w);
  if (c) tf_client_destroy(c);
  /* as an install of 4.0.5: no kept lease, no good lease noted */
  snprintf(rel, sizeof rel, "install/leases/%s.json", b1);
  upd_rm(w, rel);
  upd_rm(w, "install/lease_good.json");
  c = flow_client_in(w);
  g_f.cfg = "b2_config";
  upd_forget();
  g_f.b1_fail = 503;
  const long long now = (long long)time(NULL);
  for (int i = 0; c && i < 3; ++i) {
    upd_hooks(-1, TF_TRIAL_OPEN, QLC_E_NOMEM);
    tf_client_prefetch(c, NULL);
    upd_hooks_off();
    upd_rm(w, "models/trial_hold.json"); /* as 6 hours later */
  }
  CHECK(c && !upd_leases(1) && upd_leases(0) <= 4 && upd_has(w, "install/lease.json", b1) && tf__pm_next_try(tf__pm(c)) >= now + 590,
        "update: no kept lease of b1 and its lease refused (503): three prefetches lease b2 %d time(s), ask b1's %d time(s) (one attempt, its "
        "hosts), the Core keeps b1's lease, b1's row waits",
        upd_leases(1), upd_leases(0));
  if (c) tf_client_destroy(c);
  /* the server answers again (a new process, its row passed): b1's lease is asked and kept first, then the window */
  lease_row_passed(w);
  c = flow_client_in(w);
  g_f.b1_fail = 0;
  upd_forget();
  upd_hooks(-1, TF_TRIAL_OPEN, QLC_E_NOMEM);
  if (c) tf_client_prefetch(c, NULL);
  upd_hooks_off();
  int first_b1 = -1, first_b2 = -1;
  for (int i = 0; i < g_f.n_lease_b2; ++i) {
    if (g_f.lease_b2[i] == 0 && first_b1 < 0) first_b1 = i;
    if (g_f.lease_b2[i] == 1 && first_b2 < 0) first_b2 = i;
  }
  CHECK(c && upd_exists(w, rel) && first_b1 >= 0 && first_b2 > first_b1 && upd_has(w, "install/lease.json", b1),
        "update: b1's lease asked and kept (%d) before b2's (%d); after the window the Core holds b1's again", first_b1, first_b2);
  if (c) tf_client_destroy(c);
  g_f.cfg = NULL;

  /* 5: the new build's lease already in the Core when a trial starts: its not-now holds */
  c = rv_two(work, "v5", 0, w, sizeof w);
  TfModel *m1 = c ? nw_model(c) : NULL;
  if (c) tf_client_prefetch(c, NULL); /* b1 open: b2 leased and installed in a window, b1's lease back */
  if (m1) tf_model_close(m1);
  /* b2's lease in the Core (a window a refused put-back left), b1's kept lease gone: the update's timer runs its work */
  const int in_core = c && !tf__pm_put_back(tf__pm(c), b2) && upd_has(w, "install/lease.json", b2);
  snprintf(rel, sizeof rel, "install/leases/%s.json", b1);
  upd_rm(w, rel);
  upd_hooks(-1, TF_TRIAL_OPEN, QLC_E_NOMEM);
  if (c) tf__store_update(c, 0);
  upd_hooks_off();
  CHECK(in_core && upd_has(w, "models/trial_hold.json", b2) && upd_has(w, "install/lease.json", b1),
        "update: a trial that found b2's lease in the Core ended not now: the hold, and b1's lease back");
  if (c) tf_client_destroy(c);
  g_f.cfg = NULL;
}

/* 2: the update's timer with no network, an hour of 10 s ticks: no config request of its own (C asks for the config at the
 * launch and at the app's calls), and its attempts back off (minutes, growing), never one every tick */
static void rv2_timer_offline(const TfJson *fx, const char *work) {
  (void)fx;
  char w[1100];
  TfClient *c = rv_two(work, "v2", 0, w, sizeof w);
  /* the config naming b2 is in force (a prefetch took it; b2's files did not come), then the network goes */
  g_f.fail_url = "/models/", g_f.fail_status = 503;
  if (c) tf_client_prefetch(c, NULL);
  g_f.fail_url = "https://", g_f.fail_status = 0;
  const int cfg0 = g_f.config_asks, mod0 = g_f.model_asks;
  const long long t0 = (long long)time(NULL);
  int ran = 0;
  for (int i = 0; c && i < 360; ++i) {
    tf__now_override = t0 + i * 10LL;
    if (tf__store_update_due(c)) {
      ran++;
      tf__store_update(c, 1);
    }
  }
  tf__now_override = 0;
  g_f.fail_url = NULL;
  CHECK(c && g_f.config_asks == cfg0 && ran >= 1 && ran <= 8,
        "update: an hour of the update's timer offline: %d config request(s) (want 0), %d run(s) (want 1 to 8), %d model request(s)",
        g_f.config_asks - cfg0, ran, g_f.model_asks - mod0);
  if (c) tf_client_destroy(c);
  g_f.cfg = NULL;
}

/* 3: an app's open never waits for an update's download, lease or trial: a prefetch downloads b2 (each of its requests held
 * 2.5 s) while another thread's tf_client_model opens b1 */
static TfClient *g_pf_c;
static volatile int g_pf_done;
static void rv2_prefetch_thread(void *arg) {
  (void)arg;
  tf_client_prefetch(g_pf_c, NULL);
  __atomic_store_n(&g_pf_done, 1, __ATOMIC_SEQ_CST);
}
static void rv2_open_no_wait(const TfJson *fx, const char *work) {
  char w[1100];
  TfClient *c = rv_two(work, "v3", 0, w, sizeof w);
  g_f.hold_url = S(fx, "b2_build"), g_f.hold_ms = 2500, g_f.holding = 0;
  g_pf_c = c;
  g_pf_done = 0;
  TfThread th;
  const int started = c && !tf_thread_start(&th, rv2_prefetch_thread, NULL);
  for (int i = 0; started && i < 1000 && !__atomic_load_n(&g_f.holding, __ATOMIC_SEQ_CST); ++i) tf__sleep_ms(10);
  const int in_download = __atomic_load_n(&g_f.holding, __ATOMIC_SEQ_CST) == 1;
  const double t0 = tf__now_s();
  TfModel *m = c ? tf_client_model(c, NULL) : NULL;
  const double dt = tf__now_s() - t0;
  const int pf_still = !__atomic_load_n(&g_pf_done, __ATOMIC_SEQ_CST);
  if (m) tf_model_close(m);
  if (started) tf_thread_join(th);
  g_f.hold_url = NULL, g_f.hold_ms = 0;
  CHECK(started && in_download && dt < 1.5 && pf_still,
        "update: tf_client_model during a prefetch's download of b2 returns in %.2f s (want under 1.5), the download still going (%s)", dt,
        pf_still ? "yes" : "no");
  if (c) tf_client_destroy(c);
  g_f.cfg = NULL;
}

/* 7: an app's open (tf__pm_window_stop, as tf__store_update_open calls it) that comes while a trial opens leaves the trial
 * alone: no lease put back under it, no abort, the trial passes; one that comes before the trial takes its slot ends it not
 * now, with no hold */
static int g_r0, g_restored_in_open;
static int rv2_stop_in_open(int stage) {
  if (stage == TF_TRIAL_OPEN) {
    g_r0 = tf__pm_restores;
    tf__pm_window_stop(g_hook_pm);
    g_restored_in_open = tf__pm_restores - g_r0;
  }
  return 0;
}
static int g_opened;
static int rv2_count_open(int stage) {
  g_opened += stage == TF_TRIAL_OPEN;
  return 0;
}
static void rv2_stop_before_slot(int stage) {
  if (stage == TF_TRIAL_OPEN) tf__pm_window_stop(g_hook_pm);
}
static void rv2_open_vs_trial(const TfJson *fx, const char *work) {
  char w[1100];
  TfClient *c = rv_two(work, "v7a", 0, w, sizeof w);
  g_hook_pm = c ? tf__pm(c) : NULL;
  g_restored_in_open = -1;
  tf__trial_test_open = rv2_stop_in_open;
  if (c) tf_client_prefetch(c, NULL);
  tf__trial_test_open = NULL;
  CHECK(c && g_restored_in_open == 0 && upd_has(w, "models/trial.json", "\"passed\":true") && !upd_exists(w, "models/trial_hold.json"),
        "update: an open that comes during the trial's open put %d lease(s) back under it (want 0); the trial passed, no hold", g_restored_in_open);
  if (c) tf_client_destroy(c);
  g_f.cfg = NULL;
  c = rv_two(work, "v7b", 0, w, sizeof w);
  g_hook_pm = c ? tf__pm(c) : NULL;
  g_opened = 0;
  tf__trial_test_open = rv2_count_open;
  tf__trial_test_hook = rv2_stop_before_slot;
  if (c) tf_client_prefetch(c, NULL);
  tf__trial_test_hook = NULL;
  tf__trial_test_open = NULL;
  CHECK(c && !g_opened && !upd_exists(w, "models/trial_hold.json") && !upd_has(w, "models/trial.json", "\"passed\":true") &&
            upd_has(w, "install/lease.json", S(fx, "build")),
        "update: an open that comes after the install, before the trial takes its slot: the trial ends not now (no open: %d), no hold, b1's "
        "lease back",
        g_opened);
  if (c) tf_client_destroy(c);
  g_f.cfg = NULL;
}

/* 4: the switch only with the new build's lease usable at the open: held, or kept and
 * valid at the Core's clock. A passed trial whose kept lease is gone, offline: b1 opens and stays current */
static void rv2_switch_needs_lease(const TfJson *fx, const char *work) {
  const char *b1 = S(fx, "build"), *b2 = S(fx, "b2_build");
  char w[1100], rel[200];
  TfClient *c = rv_two(work, "v4", 0, w, sizeof w);
  upd_hooks(-1, -1, 0);
  if (c) tf_client_prefetch(c, NULL);
  upd_hooks_off();
  const int passed = upd_has(w, "models/trial.json", "\"passed\":true") && upd_has(w, "install/lease.json", b1);
  snprintf(rel, sizeof rel, "install/leases/%s.json", b2);
  upd_rm(w, rel);
  g_f.fail_url = "https://", g_f.fail_status = 0; /* no network */
  TfModel *m = c ? tf_client_model(c, NULL) : NULL;
  g_f.fail_url = NULL;
  CHECK(c && passed && !m && upd_has(w, "models/current.test.json", b1) && upd_has(w, "models/trial.json", "\"passed\":true"),
        "update: a passed trial, b2's lease neither held nor kept, offline: no switch, b1 current (the stand-in's engine refuses it), the "
        "switch at a later open");
  g_f.fail_url = NULL;
  if (m) tf_model_close(m);
  if (c) tf_client_destroy(c);
  g_f.cfg = NULL;
}

/* 8: the timer's refresh asks no lease while a window runs (it would swap the Core's lease under the window) */
static void rv2_tick_in_window(const TfJson *fx, const char *work) {
  const TfJson *l = tf_json_get(fx, "lease");
  const long long iat = N(l, "iat"), refresh = N(l, "refresh_after"), b0 = 3600000;
  load_clock(iat + 60, iat, b0);
  char w[1100];
  snprintf(w, sizeof w, "%s/v8", work);
  fake_reset(LEASE_OK);
  TfClient *c = flow_client(w);
  const int rc = c ? tf_client_prefetch(c, NULL) : -1;
  load_clock(refresh + 120, iat, b0);
  tf__now_override = iat + 60 + 3600; /* past the floor: a refresh is due */
  upd_forget();
  const int began = c && !tf__pm_window_begin(tf__pm(c), S(fx, "build"));
  if (c) tf__store_tick(c);
  const int in_window = g_f.leases;
  if (began) tf__pm_window_end(tf__pm(c));
  if (c) tf__store_tick(c);
  CHECK(rc == 0 && began && in_window == 0 && g_f.leases == 1,
        "update: a refresh due while a window runs asks nothing (%d request(s)), and once it ends asks (%d)", in_window, g_f.leases - in_window);
  if (c) tf_client_destroy(c);
  load_reset();
}

/* 10: freshness is a file's (44.1, 44.4): a trial whose install a take cut after one file, then a trial that installs the rest
 * and whose open finds a device form refused (tag): that form may be the earlier trial's, so not now (the forms removed, the
 * hold), never failed */
/* the device forms of a build on the disk (its dev folder's entries; a folder is no file to tf_file_exists on Windows) */
static int upd_dev_forms(const char *work, const char *build) {
  char d[1300];
  snprintf(d, sizeof d, "%s/models/%s/dev", work, build);
  char (*names)[256] = (char (*)[256])malloc(64 * 256);
  const int n = names ? tf__list_dir(d, names, 64) : 0;
  free(names);
  return n > 0 ? n : 0;
}
static int g_inst_n;
static void rv2_take_after_one(int stage) {
  if (stage == TF_TRIAL_INSTALL && ++g_inst_n == 2) tf__pm_window_stop(g_hook_pm);
}
static void rv2_fresh_per_file(const TfJson *fx, const char *work) {
  const char *b2 = S(fx, "b2_build");
  char w[1100], rec[200];
  TfClient *c = rv_two(work, "v10", 0, w, sizeof w);
  g_hook_pm = c ? tf__pm(c) : NULL;
  g_inst_n = 0;
  tf__trial_test_hook = rv2_take_after_one;
  if (c) tf_client_prefetch(c, NULL);
  tf__trial_test_hook = NULL;
  snprintf(rec, sizeof rec, "models/%s.install", b2);
  const int partial = upd_has(w, rec, "downloading") && upd_dev_forms(w, b2) > 0 && !upd_exists(w, "models/trial_hold.json");
  tf__pm_open_fail_status = QLC_E_FILE, tf__pm_open_fail_detail = 14, tf__pm_open_fail_times = 1;
  if (c) tf_client_prefetch(c, NULL);
  tf__pm_open_fail_status = tf__pm_open_fail_detail = tf__pm_open_fail_times = 0;
  CHECK(c && partial && !upd_exists(w, "models/failed.json") && upd_has(w, "models/trial_hold.json", b2) && upd_has(w, rec, "downloading") &&
            upd_dev_forms(w, b2) == 0,
        "update: forms of two trials, a form refused at the open: not now (forms removed, the hold), not failed (%d install(s) before the take; "
        "after it: %s, device forms %s, %s)",
        g_inst_n - 1, partial ? "partly installed" : "not partly installed", upd_dev_forms(w, b2) ? "left" : "removed", "-");
  if (c) tf_client_destroy(c);
  g_f.cfg = NULL;
}

/* 12: no update thread starts once the Client's destroy began. A kick (the timer's) that passed its first check before the
 * destroy cancelled the Client, then got the update's lock after the destroy let it go, started a thread on a Client being
 * freed. The kicking thread holds the Client (as the timer is joined before the free) */
static TfClient *g_k_c;
static volatile int g_k_in;
static void rv2_kick_hook(void) {
  __atomic_store_n(&g_k_in, 1, __ATOMIC_SEQ_CST);
  for (int i = 0; i < 1000 && !tf__client_cancel_flag(g_k_c)[0]; ++i) tf__sleep_ms(2);
  tf__sleep_ms(150); /* the destroy takes the update's lock and lets it go meanwhile */
}
static void rv2_kicker(void *arg) {
  (void)arg;
  tf__client_hold(g_k_c);
  tf__client_update_kick(g_k_c);
  tf__client_unhold(g_k_c);
}
static void rv2_no_thread_after_destroy(const TfJson *fx, const char *work) {
  (void)fx;
  char w[1100];
  TfClient *c = rv_two(work, "v12", 0, w, sizeof w);
  if (!c) {
    CHECK(0, "update: setup");
    return;
  }
  g_k_c = c;
  g_k_in = 0;
  tf__update_kick_test_hook = rv2_kick_hook;
  TfThread th;
  const int started = !tf_thread_start(&th, rv2_kicker, NULL);
  for (int i = 0; started && i < 1000 && !__atomic_load_n(&g_k_in, __ATOMIC_SEQ_CST); ++i) tf__sleep_ms(2);
  const int n0 = __atomic_load_n(&tf__update_threads, __ATOMIC_SEQ_CST);
  tf_client_destroy(c);
  if (started) tf_thread_join(th);
  tf__update_kick_test_hook = NULL;
  tf__sleep_ms(200);
  const int n1 = __atomic_load_n(&tf__update_threads, __ATOMIC_SEQ_CST);
  CHECK(started && n1 == n0, "update: update threads started once the destroy began: %d (want 0)", n1 - n0);
  g_f.cfg = NULL;
}

/* ------------------------------------------------------------------ the update's work: trials, opens and removals */
/* 1: a passed trial whose new build's lease is no longer usable (its kept lease past its time, gone, or never written) is
 * not stranded: the next open opens b1 (no switch), a window between takes leases b2 again, and the open after switches */
static void rv3_pass_releases(const TfJson *fx, const char *work) {
  const char *b1 = S(fx, "build"), *b2 = S(fx, "b2_build");
  char w[1100], rel[200];
  TfClient *c = rv_two(work, "w1", 0, w, sizeof w);
  upd_hooks(-1, -1, 0);
  if (c) tf_client_prefetch(c, NULL);
  upd_hooks_off();
  snprintf(rel, sizeof rel, "install/leases/%s.json", b2);
  upd_rm(w, rel); /* as a day later: b2's kept lease no longer usable */
  TfModel *m = c ? tf_client_model(c, NULL) : NULL;
  if (m) tf_model_close(m);
  const int stayed = upd_has(w, "models/current.test.json", b1) && upd_has(w, "models/trial.json", "\"passed\":true");
  upd_forget();
  tf__now_override = (long long)time(NULL) + 1900; /* past the 30 minutes of b2's last good lease (44.6 item 5) */
  if (c) tf__store_update(c, 1); /* the update's work (the timer's thread) */
  const int leased = upd_leases(1) == 1 && upd_exists(w, rel) && upd_has(w, "install/lease.json", b1);
  m = c ? tf_client_model(c, NULL) : NULL;
  if (m) tf_model_close(m);
  tf__now_override = 0;
  CHECK(c && stayed && leased && upd_has(w, "models/current.test.json", b2),
        "update: a passed trial with b2's lease gone: the open keeps b1 (%s), a window leases b2 again (%s, b1's lease back), the next open "
        "switches (%s)",
        stayed ? "yes" : "no", leased ? "yes" : "no", upd_has(w, "models/current.test.json", b2) ? "yes" : "no");
  if (c) tf_client_destroy(c);
  g_f.cfg = NULL;
}

/* 2 (a request runs without the Client's lock, tf_client.c call_locked): an app's open never waits
 * for the update's server requests. The update's thread asks for b2's lease of an API that holds every lease request 6 s;
 * tf_client_model meanwhile returns at once (its own config request goes out beside the held one) */
static void rv3_open_vs_update_request(const TfJson *fx, const char *work) {
  const char *b2 = S(fx, "b2_build");
  char w[1100], rel[200];
  TfClient *c = rv_two(work, "w2", 0, w, sizeof w);
  TfModel *m1 = c ? nw_model(c) : NULL;
  if (c) tf_client_prefetch(c, NULL); /* b2 downloaded, leased and installed in a window */
  if (m1) tf_model_close(m1);
  snprintf(rel, sizeof rel, "install/leases/%s.json", b2);
  upd_rm(w, rel); /* its trial asks for b2's lease again, 31 minutes on (past the floor of 44.6 item 5) */
  tf__now_override = (long long)time(NULL) + 1900;
  g_f.hold_url = "/v1/model-key", g_f.hold_ms = 6000, g_f.holding = 0;
  if (c) tf__client_update_kick(c);
  for (int i = 0; c && i < 1000 && __atomic_load_n(&g_f.holding, __ATOMIC_SEQ_CST) != 1; ++i) tf__sleep_ms(5);
  const int in_request = __atomic_load_n(&g_f.holding, __ATOMIC_SEQ_CST) == 1;
  const double t0 = tf__now_s();
  TfModel *m = c ? tf_client_model(c, NULL) : NULL;
  const double dt = tf__now_s() - t0;
  if (m) tf_model_close(m);
  CHECK(c && in_request && dt < 1.5, "update: tf_client_model while the update's lease request hangs returns in %.2f s (want under 1.5; %s, %d configs)", dt,
        m ? "opened" : tf_last_error(), g_f.config_asks);
  if (c) tf_client_destroy(c); /* its cancel ends the held request; the update's thread is joined */
  g_f.hold_url = NULL, g_f.hold_ms = 0;
  tf__now_override = 0;
  g_f.cfg = NULL;
}

/* 11 and 3: the real open path during a background trial's open. 11: tf_client_model (its use_disk) puts the build in use's
 * lease back only after the trial's close, never under its open. 3: the trial's slot goes at its close, before the
 * put-back: a put-back whose server answer is a verified stop (it removes the models, under the Api's lock) never waits
 * for an open that waits for the slot under that lock */
static TfClient *g_ro_c;
static TfThread g_ro_th;
static int g_ro_started, g_ro_restored, g_ro_stop;
static double g_ro_dt;
static const char *g_ro_kept;
static void rv3_open_thread(void *arg) {
  (void)arg;
  const double t0 = tf__now_s();
  TfModel *m = tf_client_model(g_ro_c, NULL);
  if (m) tf_model_close(m);
  g_ro_dt = tf__now_s() - t0;
}
static int rv3_open_in_trial(int stage) {
  if (stage == TF_TRIAL_OPEN && !g_ro_started) {
    if (g_ro_stop) {
      remove(g_ro_kept);                      /* the put-back goes to the server... */
      g_f.lease_mode = LEASE_SIGNED_STOP_NOW; /* ...which answers a verified stop */
    }
    const int r0 = tf__pm_restores;
    g_ro_started = !tf_thread_start(&g_ro_th, rv3_open_thread, NULL);
    tf__sleep_ms(600); /* the open reaches its build in use's lease (use_disk) meanwhile */
    g_ro_restored = tf__pm_restores - r0;
  }
  return 0;
}
static void rv3_open_during_trial(const TfJson *fx, const char *work, int stop) {
  const char *b1 = S(fx, "build");
  char w[1100], kept[1300];
  TfClient *c = rv_two(work, stop ? "w3" : "w11", 0, w, sizeof w);
  TfModel *m1 = c ? nw_model(c) : NULL;
  if (c) tf_client_prefetch(c, NULL); /* b2 installed in a window; its trial's open waits for the open model */
  if (m1) tf_model_close(m1);
  snprintf(kept, sizeof kept, "%s/install/leases/%s.json", w, b1);
  g_ro_c = c, g_ro_started = 0, g_ro_restored = -1, g_ro_stop = stop, g_ro_dt = -1, g_ro_kept = kept;
  tf__trial_test_open = rv3_open_in_trial;
  if (c) tf__client_update_kick(c);
  for (int i = 0; c && i < 2000 && !g_ro_started; ++i) tf__sleep_ms(5);
  if (g_ro_started) tf_thread_join(g_ro_th);
  tf__trial_test_open = NULL;
  if (stop)
    CHECK(g_ro_started && g_ro_dt >= 0 && g_ro_dt < 10, "update: an open during the trial whose put-back meets a verified stop returns in %.1f s (want under 10)",
          g_ro_dt);
  else
    CHECK(g_ro_started && g_ro_restored == 0, "update: the open put the build in use's lease back %d time(s) under the trial's open (want 0)",
          g_ro_restored);
  if (c) tf_client_destroy(c);
  fake_reset(LEASE_OK);
  g_f.cfg = NULL;
}

/* 4: the free checks see the network (44.6 item 1): with the last request unanswered (no network), the update's work asks
 * no lease of any build (each would be a request and 17.8's lease telemetry) */
static void rv3_offline_no_lease(const TfJson *fx, const char *work) {
  const char *b2 = S(fx, "b2_build");
  char w[1100], rel[200];
  TfClient *c = rv_two(work, "w4", 0, w, sizeof w);
  TfModel *m1 = c ? nw_model(c) : NULL;
  if (c) tf_client_prefetch(c, NULL); /* b2 installed in a window */
  if (m1) tf_model_close(m1);
  snprintf(rel, sizeof rel, "install/leases/%s.json", b2);
  upd_rm(w, rel); /* its trial would ask for b2's lease */
  g_f.fail_url = "https://", g_f.fail_status = 0; /* no network */
  if (c) tf__client_refresh_config(c);           /* the app's last request got no answer */
  const int asks0 = g_f.lease_asks;
  char *d0 = c ? tf__client_day_body(c) : NULL;
  const char *l0 = d0 ? strstr(d0, "\"lease\":{") : NULL;
  char lease0[120] = "";
  if (l0) snprintf(lease0, sizeof lease0, "%.*s", (int)(strchr(l0, '}') ? strchr(l0, '}') - l0 + 1 : 0), l0);
  for (int i = 0; c && i < 3; ++i) tf__store_update(c, 1);
  char *d1 = c ? tf__client_day_body(c) : NULL;
  const char *l1 = d1 ? strstr(d1, "\"lease\":{") : NULL;
  char lease1[120] = "";
  if (l1) snprintf(lease1, sizeof lease1, "%.*s", (int)(strchr(l1, '}') ? strchr(l1, '}') - l1 + 1 : 0), l1);
  g_f.fail_url = NULL;
  CHECK(c && g_f.lease_asks == asks0 && !strcmp(lease0, lease1),
        "update: offline, three runs of the update's work: %d lease request(s), lease telemetry %s then %s (want no attempt)", g_f.lease_asks - asks0,
        lease0[0] ? lease0 : "none", lease1[0] ? lease1 : "none");
  free(d0);
  free(d1);
  if (c) tf_client_destroy(c);
  g_f.cfg = NULL;
}

/* 6: a run that met a take, or a model open that the trial waits for, is no failure (44.7 item 1: no backoff). Once the
 * take ends and the Model closes, the update's timer has the trial's work at once, not minutes later */
static void rv3_take_no_backoff(const TfJson *fx, const char *work, int take_runs) {
  (void)fx;
  char w[1100];
  TfClient *c = rv_two(work, take_runs ? "w6a" : "w6b", 0, w, sizeof w);
  TfModel *m1 = c ? nw_model(c) : NULL;
  TfSession *take = m1 && take_runs ? tf__session_test_ended(m1) : NULL;
  if (take) tf__model_set_session(m1, take); /* a take runs */
  if (c) tf__client_refresh_config(c);       /* the config naming b2 */
  /* b2 downloaded; its trial not now for the take (before any lease), or installed in a window and pending for the open
   * Model */
  if (c) tf__store_update(c, 1);
  if (take) {
    tf__model_clear_session(m1, take);
    tf_session_destroy(take);
  }
  if (m1) tf_model_close(m1);
  const int due = c ? tf__store_update_due(c) : -1;
  CHECK(m1 && (take || !take_runs) && due == 1, "update: %s, then it ended: the update's timer has b2's trial now (%d, want 1)",
        take_runs ? "a run met a take" : "a run met the open Model", due);
  if (c) tf_client_destroy(c);
  g_f.cfg = NULL;
}

/* 9: the update's timer and a clock that moves back: a wait whose end is more than its longest (an hour) ahead ends */
static void rv3_timer_clock_back(const TfJson *fx, const char *work) {
  (void)fx;
  char w[1100];
  TfClient *c = rv_two(work, "w9", 0, w, sizeof w);
  if (c) tf__client_refresh_config(c); /* the config naming b2 */
  g_f.fail_url = "/models/", g_f.fail_status = 503;
  if (c) tf__store_update(c, 1); /* b2's download fails: the timer waits */
  g_f.fail_url = NULL;
  const long long t0 = (long long)time(NULL);
  tf__now_override = t0;
  const int waits = c ? tf__store_update_due(c) : -1;
  tf__now_override = t0 - 86400; /* the clock moves back a day */
  const int back = c ? tf__store_update_due(c) : -1;
  tf__now_override = 0;
  CHECK(waits == 0 && back == 1, "update: the timer waits after a failed download (%d, want 0); the clock a day back, it waits no more (%d, want 1)",
        waits, back);
  if (c) tf_client_destroy(c);
  g_f.cfg = NULL;
}

/* 6: a prefetch while the update's thread ends a run it began with the older config (one that named no new build) waits
 * for it, then does the update's work with the config it fetched: b2 is downloaded by the prefetch's return */
static volatile int g_ut_in;
static void rv3_slow_update_tail(void) {
  __atomic_store_n(&g_ut_in, 1, __ATOMIC_SEQ_CST);
  tf__sleep_ms(1500);
}
static void rv3_prefetch_waits_update(const TfJson *fx, const char *work) {
  (void)fx;
  char w[1100];
  TfClient *c = rv_two(work, "w6c", 0, w, sizeof w); /* the fake names b2; the Client's config still names b1 */
  __atomic_store_n(&g_ut_in, 0, __ATOMIC_SEQ_CST);
  tf__update_thread_test_hook = rv3_slow_update_tail;
  if (c) tf__client_update_kick(c); /* the update's run: nothing to do with b1's config; its end is slow */
  for (int i = 0; c && i < 1000 && !__atomic_load_n(&g_ut_in, __ATOMIC_SEQ_CST); ++i) tf__sleep_ms(5);
  const int in_run = __atomic_load_n(&g_ut_in, __ATOMIC_SEQ_CST);
  const int asks0 = g_f.model_asks;
  const double t0 = tf__now_s();
  const int rc = c ? tf_client_prefetch(c, NULL) : -1; /* the config naming b2 */
  const double dt = tf__now_s() - t0;
  /* the update's thread runs again with the config the prefetch fetched: b2 comes */
  for (int i = 0; c && i < 3000 && g_f.model_asks == asks0; ++i) tf__sleep_ms(10);
  const int asks = g_f.model_asks - asks0;
  if (c) tf_client_destroy(c);
  tf__update_thread_test_hook = NULL;
  CHECK(in_run && rc == 0 && dt < 1.0 && asks > 0,
        "update: a prefetch during the update thread's run with the older config returns at once (%.2f s, want under 1) and the "
        "update's thread then downloads b2 (%d model request(s))", dt, asks);
  g_f.cfg = NULL;
}

/* 10: the update's work and the removal of the models: tf_client_remove_models during b2's download (its manifest's request
 * held 3 s) ends the update's work first, then removes the files: nothing of b2 comes back after it, the update's run
 * done. And no update's work once the Client's destroy began (its cancel) */
static volatile int g_ut_done;
static void rv3_update_done(void) { __atomic_store_n(&g_ut_done, 1, __ATOMIC_SEQ_CST); }
static void rv3_remove_vs_update(const TfJson *fx, const char *work) {
  const char *b2 = S(fx, "b2_build");
  char w[1100], dir[200], owed[200], ver[220];
  TfClient *c = rv_two(work, "w10", 0, w, sizeof w);
  if (c) tf__client_refresh_config(c); /* the config naming b2 */
  g_f.hold_url = "manifest.json", g_f.hold_ms = 3000, g_f.holding = 0;
  __atomic_store_n(&g_ut_done, 0, __ATOMIC_SEQ_CST);
  tf__update_thread_test_hook = rv3_update_done;
  if (c) tf__client_update_kick(c);
  for (int i = 0; c && i < 1000 && __atomic_load_n(&g_f.holding, __ATOMIC_SEQ_CST) != 1; ++i) tf__sleep_ms(5);
  const int held = __atomic_load_n(&g_f.holding, __ATOMIC_SEQ_CST) == 1;
  const int rc = c ? tf_client_remove_models(c) : -1;
  const int asks_rm = g_f.model_asks;
  for (int i = 0; c && i < 6000 && !__atomic_load_n(&g_ut_done, __ATOMIC_SEQ_CST); ++i) tf__sleep_ms(5); /* the update's run ends */
  const int done = __atomic_load_n(&g_ut_done, __ATOMIC_SEQ_CST);
  const int after = g_f.model_asks - asks_rm;
  if (c) tf_client_destroy(c);
  tf__update_thread_test_hook = NULL;
  g_f.hold_url = NULL, g_f.hold_ms = 0;
  snprintf(dir, sizeof dir, "models/%s", b2);
  snprintf(owed, sizeof owed, "models/%s.update.owed", b2);
  CHECK(held && done && rc == 0 && after == 0 && !upd_exists(w, dir) && !upd_exists(w, owed),
        "update: tf_client_remove_models during the update's download: %s; after it, %d model request(s) of the update, b2's folder %s, "
        "its owed record %s (want 0, 0, gone, gone)",
        tf_error_name(rc), after, upd_exists(w, dir) ? "back" : "gone", upd_exists(w, owed) ? "back" : "gone");
  g_f.cfg = NULL;
  /* the destroy's cancel set: the update's work does nothing */
  c = rv_two(work, "w10b", 0, w, sizeof w);
  if (c) tf__client_refresh_config(c);
  if (c) __atomic_store_n(tf__client_cancel_flag(c), 1, __ATOMIC_SEQ_CST);
  const int asks0 = g_f.model_asks;
  if (c) tf__store_update(c, 1);
  snprintf(ver, sizeof ver, "models/%s/version", b2);
  CHECK(c && g_f.model_asks == asks0 && !upd_exists(w, ver), "update: the destroy began: the update's work makes no folder for b2 (%s), no request (%d)",
        upd_exists(w, ver) ? "made" : "none", g_f.model_asks - asks0);
  if (c) tf_client_destroy(c);
  g_f.cfg = NULL;
}

/* ------------------------------------------------------------------ contract 660664d (44.5 item 1) */
/* The build in use cannot be leased: its lease ended 6 hours ago (the Core's clock 30 hours on) and the server refuses it,
 * 404 build_unknown (no grace after a refusal). A window runs anyway, with no model open: nothing kept, nothing put back,
 * b2 leased (a lease the server issues now), installed and its trial passed; the next open makes b2 current. Before, no
 * window ran without b1's kept lease, and the install stayed stranded with a good update on disk */
static void rv660_unleasable(const TfJson *fx, const char *work) {
  const char *b2 = S(fx, "b2_build");
  const long long iat = N(tf_json_get(fx, "lease"), "iat"), b0 = 7000000;
  char w[1100];
  set_clock(iat + 60, b0, "boot-660");
  TfClient *c = rv_two(work, "w660", 0, w, sizeof w);
  tf__plat_test_boot_ms = b0 + 30LL * 3600 * 1000; /* 30 hours on: b1's lease and its kept copy ended 6 hours ago */
  g_f.b1_fail = 404, g_f.b1_fail_body = "{\"error\":\"build_unknown\"}";
  g_f.b2_later = 1;
  TfModel *m = c ? tf_client_model(c, NULL) : NULL; /* b1's open: its lease refused */
  const int refused = c && !m && upd_leases(0) >= 1;
  if (m) tf_model_close(m);
  upd_forget();
  upd_hooks(-1, -1, 0); /* b2's trial open and warm chunk go through (the stand-in Core refuses the vector build's manifest) */
  if (c) tf__store_update(c, 1); /* the update's work (the timer's thread): b2 downloaded, its window, its trial */
  upd_hooks_off();
  char held[41] = "";
  if (c) tf__pm_lease_build(tf__pm(c), held);
  const int passed = upd_has(w, "models/trial.json", "\"passed\":true") && upd_has(w, "models/trial.json", b2);
  const int b1_asks = upd_leases(0), b2_asks = upd_leases(1);
  m = c ? tf_client_model(c, NULL) : NULL; /* the next open switches */
  if (m) tf_model_close(m);
  const int current = upd_has(w, "models/current.test.json", b2);
  CHECK(refused && passed && b2_asks == 1 && !strcmp(held, b2) && current,
        "660664d: b1 cannot be leased (404 build_unknown: %s): a window anyway, b2 leased (%d request(s)) and passed (%s), nothing put back (the "
        "Core holds %s; %d b1 request(s)), the next open makes b2 current (%s)",
        refused ? "refused" : "not refused", b2_asks, passed ? "yes" : "no", held[0] ? held : "none", b1_asks, current ? "yes" : "no");
  if (c) tf_client_destroy(c);
  g_f.cfg = NULL;
  tf__plat_test_wall_ms = tf__plat_test_boot_ms = -1;
  tf__plat_test_boot_id = NULL;
}

/* ------------------------------------------------------------------ the update's work: the fourth read of 4.1.0 */
/* b1 cannot be leased (its lease ended 6 hours ago, refused 404 build_unknown); the shared setup of the tests below */
static TfClient *rv4_unleasable(const TfJson *fx, const char *work, const char *name, long long b0, char *w, size_t wn) {
  const long long iat = N(tf_json_get(fx, "lease"), "iat");
  set_clock(iat + 60, b0, name);
  TfClient *c = rv_two(work, name, 0, w, wn);
  tf__plat_test_boot_ms = b0 + 30LL * 3600 * 1000;
  g_f.b1_fail = 404, g_f.b1_fail_body = "{\"error\":\"build_unknown\"}";
  g_f.b2_later = 1;
  return c;
}
static void rv4_clock_off(void) {
  tf__plat_test_wall_ms = tf__plat_test_boot_ms = -1;
  tf__plat_test_boot_id = NULL;
}

/* 1: a window that ran with nothing kept (b1 cannot be leased) and ended not now with no hold (an app's open ended it at
 * the trial's open) leaves b2's lease in the Core. The next start reads that as no death (only the sentinel is one,
 * 44.4): no hold, and the open's trial runs with b2's lease and makes b2 current */
static TfClient *g_r41_c;
static void rv4_stop_at_open(int stage) {
  if (stage == TF_TRIAL_OPEN && g_r41_c) tf__pm_window_stop(tf__pm(g_r41_c));
}
static void rv4_nokeep_restart(const TfJson *fx, const char *work) {
  const char *b2 = S(fx, "b2_build");
  char w[1100], held[41] = "";
  TfClient *c = rv4_unleasable(fx, work, "w41", 7100000, w, sizeof w);
  TfModel *m = c ? tf_client_model(c, NULL) : NULL; /* b1's open: refused */
  if (m) tf_model_close(m);
  g_r41_c = c;
  tf__trial_test_hook = rv4_stop_at_open;
  if (c) tf__store_update(c, 1);
  tf__trial_test_hook = NULL;
  g_r41_c = NULL;
  if (c) tf__pm_lease_build(tf__pm(c), held);
  const int hold0 = upd_exists(w, "models/trial_hold.json");
  if (c) tf_client_destroy(c);
  c = flow_client_in(w); /* the next start */
  upd_hooks(-1, -1, 0);
  m = c ? tf_client_model(c, NULL) : NULL;
  upd_hooks_off();
  if (m) tf_model_close(m);
  const int hold = upd_exists(w, "models/trial_hold.json"), current = upd_has(w, "models/current.test.json", b2);
  CHECK(c && !strcmp(held, b2) && !hold0 && !hold && current,
        "update: after a window with nothing kept, b2's lease in the Core (%s): the next start draws no hold (%s) and the open's trial "
        "makes b2 current (%s)", held[0] ? held : "none", hold ? "a hold" : "none", current ? "yes" : "no");
  if (c) tf_client_destroy(c);
  g_f.cfg = NULL;
  rv4_clock_off();
}

/* 2: a passed b2 whose kept lease cannot be written (install/leases/<b2>.json is a folder): the window that leases it
 * again is no success (b2 is not usable once b1's lease is back), and no lease of b2 is asked within 30 minutes of a good
 * one (44.6 item 5). An hour of 10 s ticks asks a few leases, not one a tick */
static void rv4_release_floor(const TfJson *fx, const char *work) {
  const char *b2 = S(fx, "b2_build");
  char w[1100], rel[200], dir[1300];
  TfClient *c = rv_two(work, "w42", 0, w, sizeof w);
  upd_hooks(-1, -1, 0);
  if (c) tf_client_prefetch(c, NULL); /* b2's trial passes; its lease kept */
  upd_hooks_off();
  snprintf(rel, sizeof rel, "install/leases/%s.json", b2);
  upd_rm(w, rel);
  snprintf(dir, sizeof dir, "%s/%s", w, rel);
  tf_mkdirs(dir); /* no kept lease of b2 can be written */
  const int passed = upd_has(w, "models/trial.json", "\"passed\":true");
  const int asks0 = g_f.lease_asks;
  const long long t0 = (long long)time(NULL);
  int ran = 0;
  for (int i = 0; c && i < 360; ++i) {
    tf__now_override = t0 + i * 10LL;
    if (tf__store_update_due(c)) {
      ran++;
      tf__store_update(c, 1);
    }
  }
  tf__now_override = 0;
  const int asks = g_f.lease_asks - asks0;
  CHECK(c && passed && asks <= 8, "update: an hour of ticks with b2's kept lease unwritable: %d lease request(s) (want a few), %d run(s)", asks, ran);
  if (c) tf_client_destroy(c);
  g_f.cfg = NULL;
}

/* 3: the token is renewed with no Client lock held: a token request that hangs never makes another thread wait for the
 * Client's state; and the open's config request has the open's deadline */
static TfClient *g_r43_c;
static void rv4_token_thread(void *arg) {
  (void)arg;
  char tok[1200];
  tf__client_model_token(g_r43_c, 1, tok, sizeof tok);
  tf__clear_error();
}
static void rv4_token_lock(const TfJson *fx, const char *work) {
  (void)fx;
  char w[1100];
  TfClient *c = rv_two(work, "w43", 0, w, sizeof w);
  g_f.hold_url = "/v1/attest", g_f.hold_ms = 4000, g_f.holding = 0;
  g_r43_c = c;
  TfThread th;
  const int started = c && !tf_thread_start(&th, rv4_token_thread, NULL);
  for (int i = 0; started && i < 1000 && __atomic_load_n(&g_f.holding, __ATOMIC_SEQ_CST) != 1; ++i) tf__sleep_ms(5);
  const double t0 = tf__now_s();
  if (c) tf__client_flag(c, "issues", 1); /* the Client's state, under its lock */
  const double dt = tf__now_s() - t0;
  if (started) tf_thread_join(th);
  g_f.hold_url = NULL, g_f.hold_ms = 0;
  CHECK(started && dt < 1.0, "update: a token request that hangs holds no Client lock (another thread waited %.2f s, want under 1)", dt);
  if (c) tf_client_destroy(c);
  g_f.cfg = NULL;
}

/* 4: after a window with nothing kept (b2's lease in the Core, its trial not now with the hold), the open of b1 asks b1's
 * lease within the open's wait: 2 s here (10 in use), however long the server takes */
static void rv4_open_bound(const TfJson *fx, const char *work) {
  char w[1100];
  TfClient *c = rv4_unleasable(fx, work, "w44", 7200000, w, sizeof w);
  TfModel *m = c ? tf_client_model(c, NULL) : NULL;
  if (m) tf_model_close(m);
  upd_hooks(-1, TF_TRIAL_OPEN, QLC_E_NOMEM); /* not now after b2's lease: the hold, b2's lease stays in the Core */
  if (c) tf__store_update(c, 1);
  upd_hooks_off();
  g_f.b1_fail = 0;
  g_f.hold_url = "/v1/model-key", g_f.hold_ms = 15000, g_f.holding = 0;
  const double w0 = tf__lease_wait_s;
  tf__lease_wait_s = 2;
  const double t0 = tf__now_s();
  m = c ? tf_client_model(c, NULL) : NULL;
  const double dt = tf__now_s() - t0;
  if (m) tf_model_close(m);
  tf__lease_wait_s = w0;
  g_f.hold_url = NULL, g_f.hold_ms = 0;
  CHECK(c && dt < 6, "update: b1's open with b2's lease in the Core and b1's lease request hanging returns in %.1f s (want under 6)", dt);
  if (c) tf_client_destroy(c);
  g_f.cfg = NULL;
  rv4_clock_off();
}

/* 7: b1 cannot be leased and a Model is open: the run waits for its close, and so does the timer (no run every tick) */
static void rv4_due_open_model(const TfJson *fx, const char *work) {
  char w[1100];
  const long long iat = N(tf_json_get(fx, "lease"), "iat"), b0 = 7300000;
  set_clock(iat + 60, b0, "w47");
  TfClient *c = rv_two(work, "w47", 0, w, sizeof w);
  TfModel *m1 = c ? nw_model(c) : NULL; /* b1 open while its lease is valid */
  tf__plat_test_boot_ms = b0 + 30LL * 3600 * 1000;
  g_f.b1_fail = 404, g_f.b1_fail_body = "{\"error\":\"build_unknown\"}";
  if (c) tf__client_refresh_config(c);
  if (c) tf__store_update(c, 1); /* b2 downloaded; b1's lease refused; the window waits for the open Model */
  const int due = c ? tf__store_update_due(c) : -1;
  if (m1) tf_model_close(m1);
  CHECK(m1 && due == 0, "update: b1 cannot be leased and its Model is open: the timer has no run (%d, want 0)", due);
  if (c) tf_client_destroy(c);
  g_f.cfg = NULL;
  rv4_clock_off();
}

/* 8: tf_client_remove_models waits for the update's work a bounded time: 2 s here, while the update's trial is in a stage
 * the stop does not cut (its open, here 6 s) */
static volatile int g_r48_in;
static void rv4_slow_open(int stage) {
  if (stage == TF_TRIAL_OPEN) {
    __atomic_store_n(&g_r48_in, 1, __ATOMIC_SEQ_CST);
    tf__sleep_ms(6000);
  }
}
static void rv4_remove_bound(const TfJson *fx, const char *work) {
  (void)fx;
  char w[1100];
  TfClient *c = rv_two(work, "w48", 0, w, sizeof w);
  if (c) tf__client_refresh_config(c);
  __atomic_store_n(&g_r48_in, 0, __ATOMIC_SEQ_CST);
  tf__trial_test_hook = rv4_slow_open;
  if (c) tf__client_update_kick(c);
  for (int i = 0; c && i < 3000 && !__atomic_load_n(&g_r48_in, __ATOMIC_SEQ_CST); ++i) tf__sleep_ms(10);
  const int in = __atomic_load_n(&g_r48_in, __ATOMIC_SEQ_CST);
  const double w0 = tf__remove_wait_s;
  tf__remove_wait_s = 2;
  const double t0 = tf__now_s();
  if (c) tf_client_remove_models(c);
  const double dt = tf__now_s() - t0;
  tf__remove_wait_s = w0;
  if (c) tf_client_destroy(c);
  tf__trial_test_hook = NULL;
  CHECK(in && dt < 4.5, "update: tf_client_remove_models during the trial's open returns in %.1f s (want under 4.5 with a 2 s bound)", dt);
  g_f.cfg = NULL;
}

/* 9: an open during a background trial's open never puts b1's lease back under it, also past its wait (1 s here, 60 in
 * use): the open fails (session_open) and b1's lease stays out until the trial's close; and lease_keep asks nothing
 * inside a window */
static TfClient *g_r49_c;
static TfThread g_r49_th;
static int g_r49_started, g_r49_restored;
static void rv4_open_thread(void *arg) {
  (void)arg;
  TfModel *m = tf_client_model(g_r49_c, NULL);
  if (m) tf_model_close(m);
}
static int rv4_long_open(int stage) {
  if (stage == TF_TRIAL_OPEN && !g_r49_started) {
    const int r0 = tf__pm_restores;
    g_r49_started = !tf_thread_start(&g_r49_th, rv4_open_thread, NULL);
    tf__sleep_ms(3000); /* the open's wait (1 s) ends meanwhile */
    g_r49_restored = tf__pm_restores - r0;
  }
  return 0;
}
static void rv4_no_swap_under_trial(const TfJson *fx, const char *work) {
  const char *b1 = S(fx, "build");
  char w[1100], rel[200];
  TfClient *c = rv_two(work, "w49", 0, w, sizeof w);
  TfModel *m1 = c ? nw_model(c) : NULL;
  if (c) tf_client_prefetch(c, NULL); /* b2 installed in a window; its trial waits for the open model */
  if (m1) tf_model_close(m1);
  g_r49_c = c, g_r49_started = 0, g_r49_restored = -1;
  const double w0 = tf__trial_wait_s;
  tf__trial_wait_s = 1;
  tf__trial_test_open = rv4_long_open;
  if (c) tf__store_update(c, 1);
  if (g_r49_started) tf_thread_join(g_r49_th);
  tf__trial_test_open = NULL;
  tf__trial_wait_s = w0;
  CHECK(g_r49_started && g_r49_restored == 0, "update: an open past its wait during the trial's open put b1's lease back %d time(s) (want 0)",
        g_r49_restored);
  /* lease_keep inside a window asks nothing (31 minutes on: past the floor) */
  TfPm *p = c ? tf__pm(c) : NULL;
  snprintf(rel, sizeof rel, "install/leases/%s.json", b1);
  upd_rm(w, rel);
  const char *mt = S(fx, "manifest");
  TfJson *mj = tf_json_parse(mt, strlen(mt), NULL);
  tf__now_override = (long long)time(NULL) + 1900;
  const int began = p && !tf__pm_window_begin(p, b1);
  const int asks0 = g_f.lease_asks;
  if (began) tf__pm_lease_keep(c, p, mt, strlen(mt), mj, b1);
  const int asks = g_f.lease_asks - asks0;
  if (began) tf__pm_window_end(p);
  tf__now_override = 0;
  tf_json_free(mj);
  CHECK(began && asks == 0, "update: lease_keep inside a window asked %d lease request(s) (want 0)", asks);
  if (c) tf_client_destroy(c);
  g_f.cfg = NULL;
}

/* ------------------------------------------------------------------ the token, the open's waits and the update's hand-offs */
/* the token's own lock is waited for no longer than an open's deadline: another thread's renewal hangs 6 s, a call under
 * a 2 s deadline fails at 2 s (as "no answer", the open's own rule), never waits for the whole renewal */
static TfClient *g_r5_c;
static void rv5_renew_thread(void *arg) {
  (void)arg;
  char tok[1200];
  tf__client_model_token(g_r5_c, 1, tok, sizeof tok);
  tf__clear_error();
}
static void rv5_tklock_bound(const TfJson *fx, const char *work) {
  (void)fx;
  char w[1100];
  TfClient *c = rv_two(work, "w51", 0, w, sizeof w);
  g_f.hold_url = "/v1/attest", g_f.hold_ms = 6000, g_f.holding = 0;
  g_r5_c = c;
  TfThread th;
  const int started = c && !tf_thread_start(&th, rv5_renew_thread, NULL);
  for (int i = 0; started && i < 1000 && __atomic_load_n(&g_f.holding, __ATOMIC_SEQ_CST) != 1; ++i) tf__sleep_ms(5);
  const double t0 = tf__now_s();
  tf__client_deadline(t0 + 2);
  if (c) tf__client_refresh_config(c);
  tf__client_deadline(0);
  const double dt = tf__now_s() - t0;
  if (started) tf_thread_join(th);
  g_f.hold_url = NULL, g_f.hold_ms = 0;
  tf__clear_error();
  CHECK(started && dt < 4, "update: a call under a 2 s deadline behind another thread's token renewal returns in %.1f s (want under 4)", dt);
  if (c) tf_client_destroy(c);
  g_f.cfg = NULL;
}

/* a refusal of the token (the key revoked) while an app's open waits for the token: the models' removal never runs under
 * the token's lock, so the open and the renewal both end (before: the renewal held the token's lock and waited for the
 * Api's lock, which the open held while it waited for the token's) */
static volatile int g_r5_a, g_r5_b;
static void rv5_refused_renew(void *arg) {
  (void)arg;
  char tok[1200];
  tf__client_model_token(g_r5_c, 1, tok, sizeof tok);
  tf__clear_error();
  __atomic_store_n(&g_r5_a, 1, __ATOMIC_SEQ_CST);
}
static void rv5_open_thread(void *arg) {
  (void)arg;
  TfModel *m = tf_client_model(g_r5_c, NULL);
  if (m) tf_model_close(m);
  __atomic_store_n(&g_r5_b, 1, __ATOMIC_SEQ_CST);
}
static void rv5_purge_deadlock(const TfJson *fx, const char *work) {
  (void)fx;
  char w[1100];
  TfClient *c = rv_two(work, "w52", 0, w, sizeof w);
  g_r5_c = c, g_r5_a = g_r5_b = 0;
  g_f.hold_url = "/v1/attest", g_f.hold_ms = 2000, g_f.holding = 0;
  g_f.fail_url = "/v1/attest", g_f.fail_status = 401, g_f.fail_body = "{\"error\":\"invalid_key\",\"reason\":\"key_revoked\"}";
  TfThread ta, tb;
  const int sa = c && !tf_thread_start(&ta, rv5_refused_renew, NULL);
  for (int i = 0; sa && i < 1000 && __atomic_load_n(&g_f.holding, __ATOMIC_SEQ_CST) != 1; ++i) tf__sleep_ms(5);
  const int sb = sa && !tf_thread_start(&tb, rv5_open_thread, NULL);
  for (int i = 0; i < 1500 && !(__atomic_load_n(&g_r5_a, __ATOMIC_SEQ_CST) && __atomic_load_n(&g_r5_b, __ATOMIC_SEQ_CST)); ++i) tf__sleep_ms(10);
  const int done = g_r5_a && g_r5_b;
  CHECK(sa && sb && done, "update: a refused token renewal while an open waits for the token: both end (renewal %d, open %d, want 1 1)", g_r5_a, g_r5_b);
  if (!done) {
    fflush(stdout);
    fflush(stderr);
    _exit(3); /* two threads that wait for each other: nothing more can run in this process */
  }
  tf_thread_join(ta);
  tf_thread_join(tb);
  g_f.hold_url = NULL, g_f.hold_ms = 0, g_f.fail_url = NULL, g_f.fail_status = 0, g_f.fail_body = NULL;
  if (c) tf_client_destroy(c);
  g_f.cfg = NULL;
}

/* an open's config request that is slow but answered (4 s; the open's lease wait 2 s here): the open takes its answer, and
 * the network is not marked down */
static void rv5_slow_config(const TfJson *fx, const char *work) {
  (void)fx;
  char w[1100];
  TfClient *c = rv_two(work, "w53", 0, w, sizeof w);
  const double w0 = tf__lease_wait_s;
  tf__lease_wait_s = 2;
  g_f.hold_url = "/v1/config", g_f.hold_ms = 4000, g_f.holding = 0;
  TfModel *m = c ? tf_client_model(c, NULL) : NULL;
  if (m) tf_model_close(m);
  g_f.hold_url = NULL, g_f.hold_ms = 0;
  tf__lease_wait_s = w0;
  const int held = g_f.holding, off = c ? tf__client_offline(c) : -1;
  CHECK(c && held == 3 && off == 0, "update: an open's slow config request is waited for (%s) and the network not marked down (%d, want 0)",
        held == 3 ? "answered" : "cut", off);
  if (c) tf_client_destroy(c);
  g_f.cfg = NULL;
}

/* a token another thread forgets between the renewal and the request: no request goes out with an empty token */
static TfClient *g_r54_c;
static int g_r54_once;
static void rv5_drop_token(void) {
  if (!g_r54_once && g_r54_c) {
    g_r54_once = 1;
    tf__client_test_drop_token(g_r54_c);
  }
}
static void rv5_empty_token(const TfJson *fx, const char *work) {
  (void)fx;
  char w[1100];
  TfClient *c = rv_two(work, "w54", 0, w, sizeof w);
  g_r54_c = c, g_r54_once = 0;
  const int e0 = g_f.empty_bearer;
  tf__token_test_hook = rv5_drop_token;
  if (c) tf__client_refresh_config(c);
  tf__token_test_hook = NULL;
  tf__clear_error();
  CHECK(c && g_r54_once && g_f.empty_bearer == e0, "update: a token forgotten after its renewal: %d request(s) with an empty token (want 0)", g_f.empty_bearer - e0);
  if (c) tf_client_destroy(c);
  g_f.cfg = NULL;
}

/* tf_client_remove_models cuts the update's own requests (here b2's lease request, held 8 s): the files go, no wait */
static void rv5_remove_cuts_lease(const TfJson *fx, const char *work) {
  (void)fx;
  char w[1100];
  TfClient *c = rv_two(work, "w55", 0, w, sizeof w);
  if (c) tf__client_refresh_config(c);
  g_f.hold_url = "/v1/model-key", g_f.hold_ms = 8000, g_f.holding = 0;
  if (c) tf__client_update_kick(c);
  for (int i = 0; c && i < 3000 && __atomic_load_n(&g_f.holding, __ATOMIC_SEQ_CST) != 1; ++i) tf__sleep_ms(10);
  const int held = __atomic_load_n(&g_f.holding, __ATOMIC_SEQ_CST) == 1;
  const double w0 = tf__remove_wait_s;
  tf__remove_wait_s = 3;
  const double t0 = tf__now_s();
  const int rc = c ? tf_client_remove_models(c) : -1;
  const double dt = tf__now_s() - t0;
  tf__remove_wait_s = w0;
  g_f.hold_url = NULL, g_f.hold_ms = 0;
  CHECK(held && rc == 0 && dt < 2.5, "update: tf_client_remove_models during the update's lease request: %s in %.1f s (want ok under 2.5)", tf_error_name(rc), dt);
  if (c) tf_client_destroy(c);
  g_f.cfg = NULL;
}

/* a prefetch at the very end of the update thread's run (its last run decided, upd_lock still held) is not lost: the
 * update's work runs again with the prefetch's config */
static volatile int g_r57_in;
static void rv5_end_pause(void) {
  if (!__atomic_load_n(&g_r57_in, __ATOMIC_SEQ_CST)) {
    __atomic_store_n(&g_r57_in, 1, __ATOMIC_SEQ_CST);
    tf__sleep_ms(1500);
  }
}
static void rv5_prefetch_not_lost(const TfJson *fx, const char *work) {
  (void)fx;
  char w[1100];
  TfClient *c = rv_two(work, "w57", 0, w, sizeof w); /* the fake names b2; the Client's config still names b1 */
  __atomic_store_n(&g_r57_in, 0, __ATOMIC_SEQ_CST);
  tf__update_thread_end_hook = rv5_end_pause;
  if (c) tf__client_update_kick(c);
  for (int i = 0; c && i < 1000 && !__atomic_load_n(&g_r57_in, __ATOMIC_SEQ_CST); ++i) tf__sleep_ms(5);
  const int asks0 = g_f.model_asks;
  const int rc = c ? tf_client_prefetch(c, NULL) : -1;
  for (int i = 0; c && i < 800 && g_f.model_asks == asks0; ++i) tf__sleep_ms(10);
  const int asks = g_f.model_asks - asks0;
  tf__update_thread_end_hook = NULL;
  CHECK(g_r57_in && rc == 0 && asks > 0, "update: a prefetch at the update thread's end is not lost: %d model request(s) for b2 (want some)", asks);
  if (c) tf_client_destroy(c);
  g_f.cfg = NULL;
}

/* b2's kept lease valid on paper but refused by the Core at its accept: no floor (44.6 item 5), its lease is asked */
static void rv5_floor_refused_kept(const TfJson *fx, const char *work) {
  const char *b2 = S(fx, "b2_build");
  char w[1100], kp[1300];
  TfClient *c = rv_two(work, "w58", 0, w, sizeof w);
  TfModel *m1 = c ? nw_model(c) : NULL;
  if (c) tf_client_prefetch(c, NULL); /* b2 installed and its lease kept; its trial waits for the open model */
  if (m1) tf_model_close(m1);
  snprintf(kp, sizeof kp, "%s/install/leases/%s.json", w, b2);
  char *t = NULL;
  size_t n = 0;
  int bent = 0;
  if (!tf_read_file(kp, &t, &n)) {
    char *l = strstr(t, "\"lease\":\"");
    if (l && l[9] && l[10]) {
      l[9] = l[9] == 'A' ? 'B' : 'A';
      l[10] = l[10] == 'A' ? 'B' : 'A';
      bent = !tf_write_file(kp, t, n);
    }
  }
  free(t);
  upd_forget();
  upd_hooks(-1, TF_TRIAL_OPEN, QLC_E_NOMEM);
  if (c) tf__store_update(c, 1);
  upd_hooks_off();
  CHECK(bent && upd_leases(1) == 1, "update: b2's kept lease refused by the Core at its accept: its lease asked (%d request(s), want 1)", upd_leases(1));
  if (c) tf_client_destroy(c);
  g_f.cfg = NULL;
}

/* a keep request of b1's lease whose answer comes while a window holds b2's lease in the Core: the answer is kept on disk,
 * never accepted under the window */
static TfClient *g_r59_c;
static const char *g_r59_mt;
static TfJson *g_r59_mj;
static const char *g_r59_b1;
static void rv5_keep_thread(void *arg) {
  (void)arg;
  tf__pm_lease_keep(g_r59_c, tf__pm(g_r59_c), g_r59_mt, strlen(g_r59_mt), g_r59_mj, g_r59_b1);
  tf__clear_error();
}
static void rv5_keep_during_window(const TfJson *fx, const char *work) {
  const char *b1 = S(fx, "build"), *b2 = S(fx, "b2_build");
  char w[1100], rel[200], held[41] = "";
  TfClient *c = rv_two(work, "w59", 0, w, sizeof w);
  TfModel *m1 = c ? nw_model(c) : NULL;
  if (c) tf_client_prefetch(c, NULL); /* b2 installed and its lease kept */
  if (m1) tf_model_close(m1);
  snprintf(rel, sizeof rel, "install/leases/%s.json", b1);
  upd_rm(w, rel);
  tf__now_override = (long long)time(NULL) + 1900; /* past the floor */
  g_r59_c = c, g_r59_mt = S(fx, "manifest"), g_r59_mj = tf_json_parse(g_r59_mt, strlen(g_r59_mt), NULL), g_r59_b1 = b1;
  g_f.hold_url = "/v1/model-key", g_f.hold_ms = 2000, g_f.holding = 0;
  TfThread th;
  const int started = c && !tf_thread_start(&th, rv5_keep_thread, NULL);
  for (int i = 0; started && i < 1000 && __atomic_load_n(&g_f.holding, __ATOMIC_SEQ_CST) != 1; ++i) tf__sleep_ms(5);
  TfPm *p = c ? tf__pm(c) : NULL;
  const int began = p && !tf__pm_window_begin(p, NULL);
  int accepted = 0;
  TfLeaseEnd le;
  const char *m2 = S(fx, "b2_manifest");
  TfJson *mj2 = tf_json_parse(m2, strlen(m2), NULL);
  if (began) tf__pm_lease_new(c, p, m2, strlen(m2), mj2, b2, 0, &accepted, &le); /* b2's kept lease into the Core */
  if (started) tf_thread_join(th);
  if (p) tf__pm_lease_build(p, held);
  if (began) tf__pm_window_end(p);
  tf__now_override = 0;
  g_f.hold_url = NULL, g_f.hold_ms = 0;
  tf_json_free(mj2);
  tf_json_free(g_r59_mj);
  tf__clear_error();
  CHECK(began && accepted && !strcmp(held, b2) && upd_exists(w, rel),
        "update: a keep answer that came during a window: the Core still holds b2's lease (%s) and b1's is kept on disk (%s)", held[0] ? held : "none",
        upd_exists(w, rel) ? "yes" : "no");
  if (c) tf_client_destroy(c);
  g_f.cfg = NULL;
}

/* ------------------------------------------------------------------ cancels, saved answers and the SDK's own stops */
/* a keep request that tf_client_remove_models cuts (the update's own stop) is no attempt: no failure in the build in
 * use's row, the network not marked down */
static void rv6_keep_cut(const TfJson *fx, const char *work) {
  const char *b1 = S(fx, "build");
  char w[1100], rel[200];
  TfClient *c = rv_two(work, "w61", 0, w, sizeof w);
  TfModel *m1 = c ? nw_model(c) : NULL;
  if (c) tf_client_prefetch(c, NULL); /* b2 installed and kept; its trial waits for the open model */
  if (m1) tf_model_close(m1);
  snprintf(rel, sizeof rel, "install/leases/%s.json", b1);
  upd_rm(w, rel); /* the trial's window asks for b1's lease to keep */
  tf__now_override = (long long)time(NULL) + 1900;
  const int fails0 = c ? tf__pm_fails(tf__pm(c)) : -1;
  g_f.hold_url = "/v1/model-key", g_f.hold_ms = 8000, g_f.holding = 0;
  if (c) tf__client_update_kick(c);
  for (int i = 0; c && i < 3000 && __atomic_load_n(&g_f.holding, __ATOMIC_SEQ_CST) != 1; ++i) tf__sleep_ms(10);
  const int held = __atomic_load_n(&g_f.holding, __ATOMIC_SEQ_CST) == 1;
  const int rc = c ? tf_client_remove_models(c) : -1;
  g_f.hold_url = NULL, g_f.hold_ms = 0;
  const int rfails = c ? tf__pm_fails(tf__pm(c)) : -1, off = c ? tf__client_offline(c) : -1;
  tf__now_override = 0;
  CHECK(held && rc == 0 && rfails == fails0 && off == 0,
        "update: a keep request cut by tf_client_remove_models: no failure in the row (%d to %d) and the network not down (%d, want 0)", fails0, rfails, off);
  if (c) tf_client_destroy(c);
  g_f.cfg = NULL;
}

/* any answer for another build than the window's that comes during a window (here a forced lease of b1, with b2's lease in
 * the Core) is kept on disk, not accepted; and an answer only kept is no lease obtained in the day's counts */
static void rv6_lease_thread(void *arg) {
  (void)arg;
  tf__pm_lease_again(g_r59_c, tf__pm(g_r59_c), g_r59_mt, strlen(g_r59_mt), g_r59_mj, g_r59_b1);
  tf__clear_error();
}
static void rv6_any_during_window(const TfJson *fx, const char *work) {
  const char *b1 = S(fx, "build"), *b2 = S(fx, "b2_build");
  char w[1100], rel[200], held[41] = "";
  TfClient *c = rv_two(work, "w62", 0, w, sizeof w);
  TfModel *m1 = c ? nw_model(c) : NULL;
  if (c) tf_client_prefetch(c, NULL); /* b2 installed and its lease kept */
  if (m1) tf_model_close(m1);
  snprintf(rel, sizeof rel, "install/leases/%s.json", b1);
  upd_rm(w, rel);
  g_r59_c = c, g_r59_mt = S(fx, "manifest"), g_r59_mj = tf_json_parse(g_r59_mt, strlen(g_r59_mt), NULL), g_r59_b1 = b1;
  char *d0 = c ? tf__client_day_body(c) : NULL;
  const char *l0 = d0 ? strstr(d0, "\"lease\":") : NULL;
  g_f.hold_url = "/v1/model-key", g_f.hold_ms = 2000, g_f.holding = 0;
  TfThread th;
  const int started = c && !tf_thread_start(&th, rv6_lease_thread, NULL);
  for (int i = 0; started && i < 1000 && __atomic_load_n(&g_f.holding, __ATOMIC_SEQ_CST) != 1; ++i) tf__sleep_ms(5);
  TfPm *p = c ? tf__pm(c) : NULL;
  const int began = p && !tf__pm_window_begin(p, NULL);
  int accepted = 0;
  TfLeaseEnd le;
  const char *m2 = S(fx, "b2_manifest");
  TfJson *mj2 = tf_json_parse(m2, strlen(m2), NULL);
  if (began) tf__pm_lease_new(c, p, m2, strlen(m2), mj2, b2, 0, &accepted, &le);
  if (started) tf_thread_join(th);
  if (p) tf__pm_lease_build(p, held);
  if (began) tf__pm_window_end(p);
  g_f.hold_url = NULL, g_f.hold_ms = 0;
  char *d1 = c ? tf__client_day_body(c) : NULL;
  const char *l1 = d1 ? strstr(d1, "\"lease\":") : NULL;
  const int same = l0 && l1 && !strncmp(l0, l1, strcspn(l0, "}") + 1);
  tf_json_free(mj2);
  tf_json_free(g_r59_mj);
  tf__clear_error();
  CHECK(began && accepted && !strcmp(held, b2) && upd_exists(w, rel), "update: an answer for b1 that came during a window: the Core still holds b2's lease (%s), b1's kept (%s)",
        held[0] ? held : "none", upd_exists(w, rel) ? "yes" : "no");
  CHECK(same, "update: an answer only kept is no lease obtained in the day's counts (%.60s then %.60s)", l0 ? l0 : "-", l1 ? l1 : "-");
  free(d0);
  free(d1);
  if (c) tf_client_destroy(c);
  g_f.cfg = NULL;
}

/* remove_models' busy path while a destroy begins (its Client cancel first, then the update's): the destroy's stops stand */
static void rv6_busy_hook(TfClient *c) {
  tf__client_cancel_calls(c, 1);
  __atomic_store_n(tf__client_update_stop(c), 1, __ATOMIC_SEQ_CST);
}
static void rv6_remove_vs_destroy(const TfJson *fx, const char *work) {
  (void)fx;
  char w[1100];
  TfClient *c = rv_two(work, "w64", 0, w, sizeof w);
  if (c) tf__client_refresh_config(c);
  __atomic_store_n(&g_r48_in, 0, __ATOMIC_SEQ_CST);
  tf__trial_test_hook = rv4_slow_open;
  if (c) tf__client_update_kick(c);
  for (int i = 0; c && i < 3000 && !__atomic_load_n(&g_r48_in, __ATOMIC_SEQ_CST); ++i) tf__sleep_ms(10);
  const double w0 = tf__remove_wait_s;
  tf__remove_wait_s = 1;
  tf__remove_busy_test_hook = rv6_busy_hook;
  if (c) tf_client_remove_models(c); /* busy: the trial's open runs 6 s */
  tf__remove_busy_test_hook = NULL;
  tf__remove_wait_s = w0;
  const int stop = c ? __atomic_load_n(tf__client_update_stop(c), __ATOMIC_SEQ_CST) : -1;
  if (c) tf_client_destroy(c);
  tf__trial_test_hook = NULL;
  CHECK(g_r48_in && stop == 1, "update: remove_models' busy path while a destroy begins leaves the update's stop set (%d, want 1)", stop);
  g_f.cfg = NULL;
}

/* 44.7 item 0: the SDK's own cancellation at the trial's open keeps its hold (vector open_cancelled):
 * the destroy's stop reaches the trial at its open */
static void rv6_cancel_keeps_hold(const TfJson *fx, const char *work) {
  (void)fx;
  char w[1100];
  TfClient *c = rv_two(work, "w65", 0, w, sizeof w);
  if (c) tf__client_refresh_config(c);
  __atomic_store_n(&g_r48_in, 0, __ATOMIC_SEQ_CST);
  tf__trial_test_hook = rv4_slow_open;
  if (c) tf__client_update_kick(c);
  for (int i = 0; c && i < 3000 && !__atomic_load_n(&g_r48_in, __ATOMIC_SEQ_CST); ++i) tf__sleep_ms(10);
  if (c) tf_client_destroy(c); /* its stop, while the trial is at its open (b2's lease accepted) */
  tf__trial_test_hook = NULL;
  CHECK(g_r48_in && upd_exists(w, "models/trial_hold.json"), "update: the Client's close at the trial's open: the hold kept (%s)",
        upd_exists(w, "models/trial_hold.json") ? "yes" : "no");
  g_f.cfg = NULL;
}

/* ------------------------------------------------------------------ 44.7: the reference data fetched while a take runs */
static void upd_install_take(const TfJson *fx, const char *work) {
  const char *b1 = S(fx, "build");
  char w[1100], rel[300], owed[200];
  snprintf(w, sizeof w, "%s/u5", work);
  fake_reset(LEASE_OK);
  const int hosts49 = tf__telemetry_hosts49;
  tf__telemetry_hosts49 = 0; /* the day's host counts stay in its file, where the outcome is read */
  TfClient *c = flow_client(w);
  const int pre = c ? tf_client_prefetch(c, NULL) : -1;
  TfModel *m = pre == 0 ? nw_model(c) : NULL;
  TfReference *r = m ? tf_model_reference(m) : NULL;
  TfSession *take = m ? tf__session_test_ended(m) : NULL;
  CHECK(r && take && !tf_reference_is_downloaded(r), "update 7: b1's Model, its reference data not here");
  if (!r || !take) {
    if (take) tf_session_destroy(take);
    if (m) tf_model_close(m);
    if (c) tf_client_destroy(c);
    tf__telemetry_hosts49 = hosts49;
    return;
  }
  tf__model_set_session(m, take); /* a take runs */
  tf__pm_install_busy_test = 1;   /* the Core refuses the file the open model reads: QLC_E_BUSY */
  const int err0 = g_f.n_err;
  const int rc = tf_reference_fetch(r);
  tf__pm_install_busy_test = 0;
  snprintf(rel, sizeof rel, "models/%s/cdn/expected_tj3.zfx.qle", b1);
  snprintf(owed, sizeof owed, "models/%s.reference.owed", b1);
  char *day = tf__client_day_body(c);
  CHECK(rc == TF_ERR_SESSION_OPEN && !tf_reference_is_downloaded(r) && upd_exists(w, rel) && upd_exists(w, owed) && tf__model_install_owed(m),
        "update 7: during a take the reference data is downloaded and checked, its install owed (%s)", tf_error_name(rc));
  CHECK(day && !strstr(day, "not_ready") && !strstr(day, "\"failed\":1") && strstr(day, "\"outcome\":{\"ready\":2}"),
        "update 7: the download counted ready, nothing failed (%s)", day ? day : "none");
  free(day);
  /* the take ends: the install is done (the engine closed for it) */
  tf__model_clear_session(m, take);
  tf__model_installs_owed(m);
  CHECK(tf_reference_is_downloaded(r) && !upd_exists(w, rel) && !upd_exists(w, owed) && !tf__model_install_owed(m),
        "update 7: installed at the take's end, its CDN form and owed record gone");
  tf_session_destroy(take);
  tf_model_close(m);
  tf_client_destroy(c); /* a send point: the error reports go */
  CHECK(g_f.n_err == err0, "update 7: no error report for the install that waited (%d)", g_f.n_err - err0);
  tf__telemetry_hosts49 = hosts49;
}

/* ------------------------------------------------------------------ section 44: what never stops the build in use */
/* 1: a failure to get the update (its lease refused, or not answered) never stops the build on disk opening */
static void rv_update_fails(const TfJson *fx, const char *work) {
  const char *b1 = S(fx, "build");
  static const struct {
    int status;
    const char *name;
  } k[] = {{403, "refused"}, {-1, "not answered"}};
  for (size_t i = 0; i < sizeof k / sizeof k[0]; ++i) {
    char w[1100];
    TfClient *c = rv_two(work, i ? "r1b" : "r1a", 0, w, sizeof w);
    if (!c) {
      CHECK(0, "update: setup");
      continue;
    }
    g_f.b2_fail = k[i].status, g_f.b2_fail_body = "{\"error\":\"lease_denied\"}";
    const int pre = tf_client_prefetch(c, NULL);
    TfModel *m = tf_client_model(c, NULL);
    const int engine = rv_engine_error();
    CHECK(!m && engine && pre == 0 && upd_has(w, "models/current.test.json", b1) && !upd_exists(w, "models/failed.json"),
          "update: the update's lease %s: the prefetch has b1 (%s), b1 opens all the same (the stand-in's engine), b2 not failed", k[i].name,
          tf_error_name(pre));
    g_f.b2_fail = 0, g_f.b2_fail_body = NULL;
    g_f.cfg = NULL;
    tf_client_destroy(c);
  }
}

/* 2: the update's lease is not left in the Core: after b2's prefetch the Core holds b1's lease again, so b1 opens offline */
static void rv_no_lease_left(const TfJson *fx, const char *work) {
  const char *b1 = S(fx, "build");
  char w[1100];
  TfClient *c = rv_two(work, "r2", 1, w, sizeof w);
  CHECK(c && upd_has(w, "install/lease.json", b1), "update: after b2's prefetch the Core holds b1's lease again (lease.json names b1)");
  if (!c) return;
  g_f.fail_url = "https://", g_f.fail_status = 0; /* no network */
  TfModel *m = tf_client_model(c, NULL);
  const int engine = rv_engine_error(), code = tf_last_error_code();
  CHECK(!m && engine && !upd_exists(w, "models/failed.json") && upd_has(w, "models/current.test.json", b1),
        "update: offline, b1 opens with no network and b2 is not failed (%s)", tf_error_name(code));
  g_f.fail_url = NULL;
  g_f.cfg = NULL;
  tf_client_destroy(c);
}

/* 13: the background refresh never swaps the Core's lease to another build while no Model is open */
static void rv_tick_keeps(const TfJson *fx, const char *work) {
  const TfJson *l = tf_json_get(fx, "lease");
  const long long iat = N(l, "iat"), refresh = N(l, "refresh_after"), b0 = 3600000;
  load_clock(iat + 60, iat, b0);
  char w[1100];
  TfClient *c = rv_two(work, "r13", 1, w, sizeof w);
  char held[41] = "";
  {
    char p[1200], *t = NULL;
    size_t n = 0;
    snprintf(p, sizeof p, "%s/install/lease.json", w);
    const char *at = !tf_read_file(p, &t, &n) && t ? strstr(t, "\"build\":\"") : NULL;
    if (at) snprintf(held, sizeof held, "%.40s", at + 9);
    free(t);
  }
  load_clock(refresh + 120, iat, b0); /* the lease's refresh is due */
  if (c) tf__store_tick(c);
  CHECK(c && held[0] && upd_has(w, "install/lease.json", held), "update: the timer's refresh renews the lease the Core holds (%.8s), never another build's",
        held);
  if (c) tf_client_destroy(c);
  g_f.cfg = NULL;
  load_reset();
}

/* 3: a trial that ended not now after b2's lease (memory) holds 6 hours: the next open opens b1 only */
static void rv_not_now_waits(const TfJson *fx, const char *work) {
  (void)fx;
  char w[1100];
  TfClient *c = rv_two(work, "r3", 0, w, sizeof w);
  if (!c) {
    CHECK(0, "update: setup");
    return;
  }
  upd_hooks(-1, TF_TRIAL_OPEN, QLC_E_NOMEM); /* the trial's open: out of memory */
  tf_client_prefetch(c, NULL);
  upd_hooks_off();
  upd_forget();
  const int o0 = tf__pm_open_calls, t0 = tf__trial_runs;
  TfModel *m = tf_client_model(c, NULL);
  const int opens = tf__pm_open_calls - o0;
  CHECK(!m && opens == 1 && !upd_leases(1) && !g_f.b2_manifests && tf__trial_runs == t0 && !upd_exists(w, "models/failed.json") &&
            upd_has(w, "models/trial_hold.json", S(fx, "b2_build")),
        "update: after a not-now trial the next open opens b1 only (%d open(s), %d b2 lease(s), %d trial(s)), b2 held, not failed", opens, upd_leases(1),
        tf__trial_runs - t0);
  g_f.cfg = NULL;
  tf_client_destroy(c);
}

/* 9: memory, an argument the Core refused and the engine's failure are no reason to fail b2; a file the Core refuses after
 * the trial's own install is */
static void rv_refuse_only_files(const TfJson *fx, const char *work) {
  (void)fx;
  static const struct {
    int status, failed;
    const char *name;
  } k[] = {{QLC_E_NOMEM, 0, "QLC_E_NOMEM"}, {QLC_E_ARG, 0, "QLC_E_ARG"}, {QLC_E_ENGINE, 0, "QLC_E_ENGINE"}, {QLC_E_FILE, 1, "QLC_E_FILE"}};
  for (size_t i = 0; i < sizeof k / sizeof k[0]; ++i) {
    char w[1100], name[16];
    snprintf(name, sizeof name, "r9_%u", (unsigned)i);
    TfClient *c = rv_two(work, name, 0, w, sizeof w);
    if (!c) {
      CHECK(0, "update: setup");
      continue;
    }
    tf__pm_open_fail_status = k[i].status, tf__pm_open_fail_times = 1;
    tf_client_prefetch(c, NULL);
    tf__pm_open_fail_status = tf__pm_open_fail_times = 0;
    CHECK(upd_exists(w, "models/failed.json") == k[i].failed, "update: a trial whose open failed with %s %s b2", k[i].name, k[i].failed ? "fails" : "does not fail");
    g_f.cfg = NULL;
    tf_client_destroy(c);
  }
}

/* 4: the open's forced lease of its own build (a lease of another key id refused it) at most once a build per 30 minutes,
 * across Clients */
static void rv_forced_lease_bounded(const char *work) {
  char w[1100];
  snprintf(w, sizeof w, "%s/r4", work);
  fake_reset(LEASE_OK);
  TfClient *c = flow_client(w);
  TfModel *m = c && !tf_client_prefetch(c, NULL) ? nw_model(c) : NULL;
  if (!m) {
    CHECK(0, "update: setup");
    if (c) tf_client_destroy(c);
    return;
  }
  tf__pm_open_fail_status = QLC_E_LEASE, tf__pm_open_fail_detail = QLC_D_LEASE_KEY_ID, tf__pm_open_fail_times = 0; /* every open */
  upd_forget();
  /* no kept lease to take again (it would serve with no request): each open's forced lease would be a request */
  for (int i = 0; i < 3; ++i) {
    tf__pm_leases_drop(tf__pm(c));
    tf__model_stream(m, "c16_l64", 16000);
  }
  const int first = g_f.leases;
  tf__client_test_model(c, m, 1);
  tf_client_destroy(c);
  tf_model_close(m);
  c = flow_client_in(w);
  m = c ? nw_model(c) : NULL;
  upd_forget();
  if (m) tf__pm_leases_drop(tf__pm(c));
  if (m) tf__model_stream(m, "c16_l64", 16000);
  const int later = g_f.leases;
  tf__pm_open_fail_status = tf__pm_open_fail_detail = tf__pm_open_fail_times = 0;
  CHECK(first == 1 && later == 0, "update: an open refused for another key id, three times: %d forced lease(s) (want 1); a new Client within 30 min: %d (want 0)",
        first, later);
  if (m) tf_model_close(m);
  if (c) tf_client_destroy(c);
}

/* 5 and 10 and 8: the reference data during a take: a second fetch goes to no network; an install that keeps failing is
 * tried again with a wait, not at every take's end; an install never closes an engine another call is using */
static void rv_owed(const TfJson *fx, const char *work) {
  (void)fx;
  char w[1100];
  snprintf(w, sizeof w, "%s/r5", work);
  fake_reset(LEASE_OK);
  TfClient *c = flow_client(w);
  TfModel *m = c && !tf_client_prefetch(c, NULL) ? nw_model(c) : NULL;
  TfReference *r = m ? tf_model_reference(m) : NULL;
  TfSession *take = m ? tf__session_test_ended(m) : NULL;
  if (!r || !take) {
    CHECK(0, "update: setup");
    if (take) tf_session_destroy(take);
    if (m) tf_model_close(m);
    if (c) tf_client_destroy(c);
    return;
  }
  tf__model_set_session(m, take);
  tf__pm_install_busy_test = 1;
  const int rc1 = tf_reference_fetch(r);
  const int n0 = g_f.n_req;
  const int rc2 = tf_reference_fetch(r);
  CHECK(rc1 == TF_ERR_SESSION_OPEN && rc2 == TF_ERR_SESSION_OPEN && g_f.n_req == n0,
        "update: during the take a second fetch of the owed reference data asks nothing (%d request(s))", g_f.n_req - n0);
  /* 10: the take ends twice while the install stays busy: one try, then a wait */
  tf__model_clear_session(m, take);
  const int i0 = tf__pm_install_calls;
  tf__model_installs_owed(m);
  tf__model_installs_owed(m);
  CHECK(tf__pm_install_calls - i0 == 1 && tf__model_install_owed(m), "update: an owed install that stays busy is tried once, then waits (%d tries)",
        tf__pm_install_calls - i0);
  tf__pm_install_busy_test = 0;
  tf__model_owe_install_wait_test(m); /* the wait over */
  /* 8: a call holds the engine (a Session being made): the install waits for it, never closes the engine under it */
  tf__model_engine_claim(m);
  tf__model_installs_owed(m);
  const int still = tf__model_install_owed(m);
  const int rel = tf__model_engine_release(m);
  tf__model_engine_unclaim(m);
  CHECK(still && rel == TF_ERR_SESSION_OPEN, "update: with the engine in use the owed install waits (%s) and a release is not now (%s)",
        still ? "waits" : "ran", tf_error_name(rel));
  tf__model_installs_owed(m);
  CHECK(!tf__model_install_owed(m) && tf_reference_is_downloaded(r), "update: the engine free, the install is done");
  tf_session_destroy(take);
  tf_model_close(m);
  tf_client_destroy(c);
}

/* ------------------------------------------------------------------ 4.1.1, section 50 (KEY_BUILDS_50.md): a key's own builds
 *   tf40_tests key_builds <data> <work>   test/data/sdk_4.0.0/key_builds_50.json (the contract's vectors/key_builds_50.json at
 *                                         b42ebe1, byte for byte): key_id, token and stored through tf_client.c's rules;
 *                                         in_use and prune_keeps on storage folders of their own, through the store
 *   in tf40_update: two keys on one storage folder (each opens only its own key's build in use, the other key's is never
 *   leased or pruned, another key's etag is never sent), and a store from before 4.1.1 adopted by the key its token names */
void tf_b64url(const uint8_t *in, size_t n, char *out);
static const char *kb_opt(const TfJson *o, const char *k) { return tf_json_str(tf_json_get(o, k)); } /* NULL for null */
static void kb_write(const char *dir, const char *rel, const char *text) {
  char p[1300];
  snprintf(p, sizeof p, "%s/%s", dir, rel);
  tf_write_file(p, text, strlen(text));
}
static void kb_build(TfClient *c, const char *work, const char *b) {
  char p[1300];
  snprintf(p, sizeof p, "%s/models/%s", work, b);
  tf_mkdirs(p);
  snprintf(p, sizeof p, "%s/models/%s/manifest.json", work, b);
  tf_write_file(p, "{}", 2);
  tf__store_test_installed(c, b);
}
static void kb_record(const char *work, const char *name, const char *b) {
  char rel[200], text[300];
  snprintf(rel, sizeof rel, "models/%s", name);
  snprintf(text, sizeof text, "{\"build\":\"%s\",\"version\":\"4.0.0\",\"repo\":\"Quran-Lab/tajweedformer-v4\",\"folder\":\"sdk/v4.0\",\"id\":\"v4.0\"}", b);
  kb_write(work, rel, text);
}
/* a client.json as SDK 4.1.0 wrote it (no key), its token naming `owner` (k) */
static void kb_old_state(const char *work, const char *owner) {
  char claims[200], pl[400], text[900];
  snprintf(claims, sizeof claims, "{\"v\":1,\"app\":\"windows:com.example.recite\",\"att\":false,\"exp\":1797000000,\"k\":\"%s\"}", owner);
  tf_b64url((const uint8_t *)claims, strlen(claims), pl);
  snprintf(text, sizeof text,
           "{\"v\":1,\"bucket\":7,\"installed\":true,\"pending_new_install\":false,\"token\":\"qlt_v1.%s.%s\",\"token_exp\":0,"
           "\"etag\":\"\\\"e0\\\"\",\"config_exp\":0,\"register_day\":\"\",\"config_pin\":\"\",\"refused\":\"\"}",
           pl, "xxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxx");
  kb_write(work, "client.json", text);
}
static TfClient *kb_open(const char *work, const char *key_id) {
  char key[80];
  snprintf(key, sizeof key, "qlk_v1_%s_aaaaaaaaaaaaaaaaaaaaaa", key_id);
  TfClientConfig o = tf__client_default_config();
  o.key = key;
  o.app_id = "com.example.recite";
  o.storage_dir = work;
  return tf__client_open(&o);
}
static int t_key_builds(const char *data, const char *work) {
  TfJson *v = load_json(data, "key_builds_50.json");
  if (!v) return 2;
  const TfJson *cnt = tf_json_get(v, "counts");
  int bad = 0, total = 0;
  const TfJson *a = tf_json_get(v, "key_id");
  for (int i = 0; a && i < a->n; ++i, ++total) {
    const TfJson *k = &a->kids[i];
    char id[48];
    const int got = tf__key_id_of(S(k, "key"), id);
    const char *want = kb_opt(k, "key_id");
    if (want ? !(got && !strcmp(id, want)) : got) bad++, fprintf(stderr, "key_id: %s: got %s\n", S(k, "name"), got ? id : "none");
  }
  const int n_key = a ? a->n : 0;
  a = tf_json_get(v, "token");
  for (int i = 0; a && i < a->n; ++i, ++total) {
    const TfJson *k = &a->kids[i];
    const int use = tf__token_use(S(k, "key_id"), S(k, "token"));
    if (use != (int)tf_json_get(k, "use")->boolean) bad++, fprintf(stderr, "token: %s: got use %d\n", S(k, "name"), use);
  }
  const int n_tok = a ? a->n : 0;
  a = tf_json_get(v, "stored");
  for (int i = 0; a && i < a->n; ++i, ++total) {
    const TfJson *k = &a->kids[i];
    char owner[48];
    tf__state_owner(S(k, "key_id"), kb_opt(k, "stored_key"), kb_opt(k, "token_key"), owner);
    const int use = !strcmp(owner, S(k, "key_id"));
    if (strcmp(owner, S(k, "owner")) || use != (int)tf_json_get(k, "use")->boolean) bad++, fprintf(stderr, "stored: %s: got owner %s\n", S(k, "name"), owner);
  }
  const int n_st = a ? a->n : 0;
  /* in_use: the records, a record from before 4.1.1 (and its client.json), then this key's build in use from the store */
  a = tf_json_get(v, "in_use");
  for (int i = 0; a && i < a->n; ++i, ++total) {
    const TfJson *k = &a->kids[i], *recs = tf_json_get(k, "records"), *leg = tf_json_get(k, "legacy");
    char w[1100], name[1200];
    snprintf(w, sizeof w, "%s/in_use_%d", work, i);
    rmrf(w);
    snprintf(name, sizeof name, "%s/models", w);
    tf_mkdirs(name);
    const int legacy = leg && leg->type == TJ_OBJ;
    if (legacy) kb_old_state(w, S(leg, "owner"));
    TfClient *c = kb_open(w, S(k, "key_id"));
    if (!c) {
      bad++;
      continue;
    }
    int own = 0;
    for (int r = 0; recs && r < recs->n; ++r) {
      kb_build(c, w, S(&recs->kids[r], "build"));
      snprintf(name, sizeof name, "current.%s.json", S(&recs->kids[r], "key"));
      kb_record(w, name, S(&recs->kids[r], "build"));
      own |= !strcmp(S(&recs->kids[r], "key"), S(k, "key_id"));
    }
    if (legacy) {
      kb_build(c, w, S(leg, "build"));
      kb_record(w, "current.json", S(leg, "build"));
    }
    char ver[24], got[41] = "";
    const int have = tf__store_current(c, ver, got);
    const char *cfg = kb_opt(k, "config"), *want = kb_opt(k, "in_use");
    const int adopted = legacy && !own && have && !strcmp(got, S(leg, "build"));
    /* the store's own choice in tf__store_fetch: the build in use opens (an update when the config names another), else
     * the config's build is a first install */
    const char *open = have ? (!cfg || !strcmp(cfg, got) ? "in_use" : "in_use_update") : cfg ? "first_install" : "needs_connection";
    char rec[200];
    snprintf(rec, sizeof rec, "models/current.%s.json", S(k, "key_id"));
    const int ok = (want ? have && !strcmp(got, want) : !have) && adopted == (int)tf_json_get(k, "adopted")->boolean && !strcmp(open, S(k, "open")) &&
                   !upd_exists(w, "models/current.json") && (!adopted || upd_has(w, rec, got));
    if (!ok) bad++, fprintf(stderr, "in_use: %s: got %s adopted %d open %s\n", S(k, "name"), have ? got : "none", adopted, open);
    tf__client_close(c);
    rmrf(w);
  }
  const int n_iu = a ? a->n : 0;
  /* prune_keeps: four builds on disk, the records, a record from before 4.1.1; what the prune leaves */
  a = tf_json_get(v, "prune_keeps");
  static const char *const kAll[4] = {"aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa", "bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb", "cccccccccccccccccccccccccccccccccccccccc",
                                      "dddddddddddddddddddddddddddddddddddddddd"};
  for (int i = 0; a && i < a->n; ++i, ++total) {
    const TfJson *k = &a->kids[i], *recs = tf_json_get(k, "records"), *kept = tf_json_get(k, "kept");
    char w[1100], name[1200];
    snprintf(w, sizeof w, "%s/prune_%d", work, i);
    rmrf(w);
    snprintf(name, sizeof name, "%s/models", w);
    tf_mkdirs(name);
    TfClient *c = kb_open(w, "kb-tester");
    if (!c) {
      bad++;
      continue;
    }
    for (int b = 0; b < 4; ++b) kb_build(c, w, kAll[b]);
    for (int r = 0; recs && r < recs->n; ++r) {
      snprintf(name, sizeof name, "current.%s.json", S(&recs->kids[r], "key"));
      kb_record(w, name, S(&recs->kids[r], "build"));
    }
    if (kb_opt(k, "legacy")) kb_record(w, "current.json", kb_opt(k, "legacy"));
    tf__store_prune(c, kb_opt(k, "keep"));
    int ok = 1;
    for (int b = 0; b < 4; ++b) {
      int want = 0;
      for (int x = 0; kept && x < kept->n; ++x) want |= !strcmp(tf_json_str(&kept->kids[x]) ? tf_json_str(&kept->kids[x]) : "", kAll[b]);
      snprintf(name, sizeof name, "models/%s/manifest.json", kAll[b]);
      if (upd_exists(w, name) != want) ok = 0;
    }
    if (!ok) bad++, fprintf(stderr, "prune_keeps: %s: the folders left differ\n", S(k, "name"));
    tf__client_close(c);
    rmrf(w);
  }
  const int n_pk = a ? a->n : 0;
  CHECK(!bad && n_key == N(cnt, "key_id") && n_tok == N(cnt, "token") && n_st == N(cnt, "stored") && n_iu == N(cnt, "in_use") && n_pk == N(cnt, "prune_keeps") &&
            total == 48,
        "50.5: %d of %d cases through C (key_id %d, token %d, stored %d, in_use %d, prune_keeps %d), %d differ", total - bad, total, n_key, n_tok, n_st, n_iu,
        n_pk, bad);
  tf_json_free(v);
  return done("key_builds");
}

/* section 50 on the stand-in: two keys on one storage folder, one after the other */
static TfClient *kb_flow_client(const char *work, const char *key) {
  TfClientOptions o;
  memset(&o, 0, sizeof o);
  o.key = key;
  o.app_id = "com.example.recite";
  o.storage = work;
  TfClient *c = tf__client_create_with_key(&o, S(g_f.fx, "signer_hex"));
  if (!c) fprintf(stderr, "client: %s\n", tf_last_error());
  return c;
}
static void upd_two_keys(const TfJson *fx, const char *work) {
  const char *b1 = S(fx, "build"), *b2 = S(fx, "b2_build");
  static const char kDev[] = "qlk_v1_dev-key_aaaaaaaaaaaaaaaaaaaaaa", kTest[] = "qlk_v1_test_aaaaaaaaaaaaaaaaaaaaaa";
  char w[1100], m1[200], m2[200];
  snprintf(w, sizeof w, "%s/k50", work);
  snprintf(m1, sizeof m1, "models/%s/manifest.json", b1);
  snprintf(m2, sizeof m2, "models/%s/manifest.json", b2);
  fake_reset(LEASE_OK);
  g_f.cfg = NULL;
  TfClient *c = flow_client(w);
  const int r1 = c ? tf_client_prefetch(c, NULL) : -1;
  if (c) tf_client_destroy(c);
  CHECK(r1 == 0 && upd_has(w, "models/current.test.json", b1) && !upd_exists(w, "models/current.json") && upd_has(w, "client.json", "\"key\":\"test\""),
        "section 50: key test installs b1 into its own record (current.test.json); client.json names the key");
  /* the development key's config names b2 (beta): it has no build in use of its own, so b2 is a first install; b1, the
   * other key's build in use, is never its build in use, never leased by it, and stays */
  g_f.cfg = "b2_config";
  upd_forget();
  const int inm0 = g_f.config_inm;
  c = kb_flow_client(w, kDev);
  const int r2 = c ? tf_client_prefetch(c, NULL) : -1;
  CHECK(r2 == 0 && upd_has(w, "models/current.dev-key.json", b2) && upd_has(w, "models/current.test.json", b1) && upd_exists(w, m1) && upd_exists(w, m2) &&
            !upd_leases(0) && upd_leases(1) == 1 && !upd_exists(w, "models/trial.json") && g_f.config_inm == inm0 && upd_has(w, "client.json", "\"key\":\"dev-key\""),
        "section 50: key dev-key (config b2) installs b2 as a first install into its own record, never leases b1 (b1 %d, b2 %d), sends no etag of "
        "key test (%d), b1 stays",
        upd_leases(0), upd_leases(1), g_f.config_inm - inm0);
  TfModel *m = c ? tf_client_model(c, NULL) : NULL;
  CHECK(!m && !upd_leases(0) && upd_has(w, "models/current.dev-key.json", b2), "section 50: key dev-key's open never asks for b1 (the stand-in's engine opens neither)");
  if (m) tf_model_close(m);
  if (c) tf_client_destroy(c);
  /* key test again (config b1): its own b1; b2, dev-key's build in use, neither leased nor pruned */
  g_f.cfg = NULL;
  upd_forget();
  c = kb_flow_client(w, kTest);
  const int r3 = c ? tf_client_prefetch(c, NULL) : -1;
  m = c ? tf_client_model(c, NULL) : NULL;
  CHECK(r3 == 0 && !m && rv_engine_error() && !upd_leases(1) && upd_has(w, "models/current.test.json", b1) && upd_has(w, "models/current.dev-key.json", b2) &&
            upd_has(w, "client.json", "\"key\":\"test\""),
        "section 50: key test again opens its own b1 (to the stand-in's engine), never asks for b2");
  if (m) tf_model_close(m);
  if (c) tf__store_prune(c, b1);
  CHECK(upd_exists(w, m1) && upd_exists(w, m2), "section 50 (50.2 item 4): a prune keeps the other key's build in use");
  if (c) tf_client_destroy(c);

  /* a store from before 4.1.1: current.json (no key), client.json with no key, its token naming key test: key test's */
  snprintf(w, sizeof w, "%s/k50old", work);
  fake_reset(LEASE_OK);
  c = flow_client(w);
  if (c && !tf_client_prefetch(c, NULL)) tf_client_destroy(c);
  else if (c) tf_client_destroy(c);
  char from[1300], to[1300];
  snprintf(from, sizeof from, "%s/models/current.test.json", w);
  snprintf(to, sizeof to, "%s/models/current.json", w);
  rename(from, to);
  kb_old_state(w, "test");
  c = kb_flow_client(w, kTest);
  char ver[24], got[41] = "";
  const int adopted = c && tf__store_current(c, ver, got) && !strcmp(got, b1);
  CHECK(adopted && !upd_exists(w, "models/current.json") && upd_has(w, "models/current.test.json", b1),
        "section 50 (50.2 item 3): a record from before 4.1.1 is adopted by the key its stored token names (key test)");
  if (c) tf_client_destroy(c);
  /* the same store with a token of key dev-key: the record is dev-key's; key test installs its own b1 (the files there) */
  rename(from, to);
  kb_old_state(w, "dev-key");
  upd_forget();
  c = kb_flow_client(w, kTest);
  const int r4 = c ? tf_client_prefetch(c, NULL) : -1;
  /* (a first install fetches the CDN forms again: the folder holds the device forms; the Core's held lease of b1 serves it) */
  CHECK(r4 == 0 && upd_has(w, "models/current.dev-key.json", b1) && upd_has(w, "models/current.test.json", b1) && !upd_exists(w, "models/current.json"),
        "section 50: a record from before 4.1.1 whose token names another key is that key's; key test has no build in use and installs b1 as a first "
        "install (lease requests %d, files asked %d)",
        upd_leases(0), g_f.files);
  if (c) tf_client_destroy(c);
  g_f.cfg = NULL;
}

static int t_update(const char *nowait, const char *work) {
  TfJson *fx = flow_setup(nowait);
  if (!fx) return 2;
  if (!tf_json_get(fx, "b2_build")) {
    fprintf(stderr, "update: the fixture has no update build (make_flow40.py --contexts)\n");
    tf_json_free(fx);
    return 2;
  }
  tf__download_pause_ms = 1;
  upd_hooks_off();
  upd_refused_open(work);
  upd_ios(fx, work);
  upd_switch(fx, work);
  upd_deaths(fx, work);
  upd_refusals(fx, work);
  upd_file(fx, work);
  rv_signed_time(fx, work);
  upd_clock_ahead(fx, work);
  upd_floor(fx, work);
  upd_thread(fx, work);
  upd_open_waits(fx, work);
  rv2_kept_first(fx, work);
  rv2_timer_offline(fx, work);
  rv2_open_no_wait(fx, work);
  rv2_open_vs_trial(fx, work);
  rv2_switch_needs_lease(fx, work);
  rv2_tick_in_window(fx, work);
  rv2_fresh_per_file(fx, work);
  rv2_no_thread_after_destroy(fx, work);
  rv3_pass_releases(fx, work);
  rv3_open_vs_update_request(fx, work);
  rv3_open_during_trial(fx, work, 0);
  rv3_open_during_trial(fx, work, 1);
  rv3_offline_no_lease(fx, work);
  rv3_take_no_backoff(fx, work, 1);
  rv3_take_no_backoff(fx, work, 0);
  rv3_timer_clock_back(fx, work);
  rv3_prefetch_waits_update(fx, work);
  rv3_remove_vs_update(fx, work);
  rv660_unleasable(fx, work);
  rv4_nokeep_restart(fx, work);
  upd_two_keys(fx, work); /* 4.1.1, section 50 */
  rv4_release_floor(fx, work);
  rv4_token_lock(fx, work);
  rv4_open_bound(fx, work);
  rv4_due_open_model(fx, work);
  rv4_remove_bound(fx, work);
  rv4_no_swap_under_trial(fx, work);
  rv5_tklock_bound(fx, work);
  rv5_slow_config(fx, work);
  rv5_empty_token(fx, work);
  rv5_remove_cuts_lease(fx, work);
  rv5_prefetch_not_lost(fx, work);
  rv5_floor_refused_kept(fx, work);
  rv5_keep_during_window(fx, work);
  rv6_keep_cut(fx, work);
  rv6_any_during_window(fx, work);
  rv6_remove_vs_destroy(fx, work);
  rv6_cancel_keeps_hold(fx, work);
  rv5_purge_deadlock(fx, work);
  upd_install_take(fx, work);
  rv_update_fails(fx, work);
  rv_no_lease_left(fx, work);
  rv_tick_keeps(fx, work);
  rv_not_now_waits(fx, work);
  rv_refuse_only_files(fx, work);
  rv_forced_lease_bounded(work);
  rv_owed(fx, work);
  tf__download_pause_ms = 1000;
  tf_json_free(fx);
  return done("update");
}
