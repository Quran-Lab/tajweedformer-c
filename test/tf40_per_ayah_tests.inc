/* SDK 4.1.0, ANALYTICS_40.md 22.7: how often each ayah was recited (ayah_counts, ayah_counts_dropped). Included by
 * tf40_tests.c after tf40_update_tests.inc.
 *
 *   tf40_tests per_ayah <test/data/sdk_4.0.0> <work>
 *
 * per_ayah_40.json (test/data/sdk_4.0.0, the contract's vectors/per_ayah_40.json at bee56c8, byte for byte) replayed:
 * each case's takes go through the count step as a take's end hands them over (the detector's range, the app's report,
 * the take id, its UTC day), each seal makes that day's next delta as a send point does, and every delta's recited fields
 * (ayahs, surah_ayahs, app_ayahs, app_surah_ayahs, ayah_counts, ayah_counts_dropped) are compared with the case's
 * expect, as maps (null: no delta, or one without any of them). Every delta is also held to the server's rules (22.7.4:
 * keys of Hafs ayahs, counts 1 to 10,000,000, at most 2,000 keys, the dropped count only with ayah_counts) and to 22.7.2
 * item 7 (the counts add up to ayahs, or with ayahs dropped to at most ayahs less that count). */

static const char *const kPaFields[6] = {"ayahs", "surah_ayahs", "app_ayahs", "app_surah_ayahs", "ayah_counts", "ayah_counts_dropped"};

/* the same value: a number, or a map of numbers (every key of one in the other with the same number) */
static int pa_same(const TfJson *a, const TfJson *b) {
  if (!a || !b) return !a && !b;
  if (a->type == TJ_NUM || b->type == TJ_NUM) return a->type == TJ_NUM && b->type == TJ_NUM && a->num == b->num;
  if (a->type != TJ_OBJ || b->type != TJ_OBJ || a->n != b->n) return 0;
  for (int i = 0; i < a->n; ++i) {
    const TfJson *o = tf_json_get(b, a->kids[i].key);
    if (!o || o->type != TJ_NUM || a->kids[i].type != TJ_NUM || o->num != a->kids[i].num) return 0;
  }
  return 1;
}
/* 22.7.4 and 22.7.2 item 7 on one delta; NULL when it holds, else what does not */
static const char *pa_rules(const TfJson *body) {
  const TfJson *ac = tf_json_get(body, "ayah_counts"), *dr = tf_json_get(body, "ayah_counts_dropped");
  if (!ac) return dr ? "ayah_counts_dropped without ayah_counts" : NULL;
  if (ac->type != TJ_OBJ || ac->n < 1 || ac->n > TF_AYAH_KEYS) return "ayah_counts: 1 to 2,000 keys";
  double sum = 0;
  for (int i = 0; i < ac->n; ++i) {
    int su = 0, ay = 0;
    char back[16];
    if (sscanf(ac->kids[i].key, "%d:%d", &su, &ay) != 2 || ay < 1 || ay > tf__ayah_count(su)) return "a key that is no Hafs ayah";
    snprintf(back, sizeof back, "%d:%d", su, ay);
    if (strcmp(back, ac->kids[i].key)) return "a key not written as <surah>:<ayah> without a leading zero";
    if (ac->kids[i].type != TJ_NUM || ac->kids[i].num < 1 || ac->kids[i].num > 10000000 || ac->kids[i].num != (long long)ac->kids[i].num)
      return "a count outside 1 to 10,000,000";
    sum += ac->kids[i].num;
  }
  if (dr && (dr->type != TJ_NUM || dr->num < 1 || dr->num > TF_AYAHS)) return "ayah_counts_dropped outside 1 to 6,236";
  const double ayahs = (double)N(body, "ayahs"), d = dr ? dr->num : 0;
  if (!dr && sum != ayahs) return "the counts do not add up to ayahs";
  if (dr && sum + d > ayahs) return "the counts and the dropped ayahs are more than ayahs";
  const TfJson *in = tf_json_get(body, "reported");
  for (int i = 0; in && i < in->n; ++i)
    if (tf_json_str(&in->kids[i]) && strstr(in->kids[i].str, "ayah_counts")) return "ayah_counts listed in reported";
  return NULL;
}

static int t_per_ayah(const char *data, const char *work) {
  TfJson *v = load_json(data, "per_ayah_40.json");
  if (!v) return 2;
  const TfJson *cases = tf_json_get(v, "cases");
  rmrf(work);
  tf_mkdirs(work);
  days_key(1);
  int replayed = 0, deltas = 0;
  for (int ci = 0; cases && ci < cases->n; ++ci) {
    const TfJson *k = &cases->kids[ci], *events = tf_json_get(k, "events"), *expect = tf_json_get(k, "expect");
    char w[1100];
    snprintf(w, sizeof w, "%s/case%02d", work, ci);
    rmrf(w);
    tf_mkdirs(w);
    TfClient *c = test_client(w, NULL);
    if (!c) {
      CHECK(0, "per_ayah %d: a Client", ci);
      continue;
    }
    /* the case's switches, as the signed config's flags (analytics on unless the case says otherwise) */
    TfBuf cfg;
    tf_buf_init(&cfg);
    tf_buf_puts(&cfg, "{\"v\":1,\"flags\":");
    const TfJson *fl = tf_json_get(k, "flags");
    if (fl && fl->n) tf_json_write(&cfg, fl);
    else tf_buf_puts(&cfg, "{}");
    tf_buf_puts(&cfg, "}");
    tf__client_test_config(c, cfg.p);
    tf_buf_free(&cfg);
    int seals = 0, ok = 1;
    for (int ei = 0; events && ei < events->n; ++ei) {
      const TfJson *e = &events->kids[ei];
      const char *ev = S(e, "event"), *day = S(e, "day");
      if (!strcmp(ev, "take")) {
        /* as tf__recited_finish hands a take over: the detector's result (found or not) and the app's report */
        qlc_recited_result res;
        memset(&res, 0, sizeof res);
        const TfJson *fd = tf_json_get(e, "found"), *cx = tf_json_get(e, "context");
        res.found = fd && fd->type == TJ_BOOL && fd->boolean;
        res.surah = (int)N(e, "surah"), res.first = (int)N(e, "first"), res.last = (int)N(e, "last");
        res.ties = (int)N(e, "ties");
        res.context = cx && cx->type == TJ_BOOL && cx->boolean;
        const TfJson *rp = tf_json_get(e, "report");
        TfRecited app;
        memset(&app, 0, sizeof app);
        if (rp && rp->type == TJ_OBJ) app.surah = (int)N(rp, "surah"), app.ayah_from = (int)N(rp, "from"), app.ayah_to = (int)N(rp, "to");
        tf__recited_count_test(c, (uint64_t)N(e, "id"), day, &res, app.surah ? &app : NULL);
      } else if (!strcmp(ev, "seal")) {
        char *body = tf__client_test_seal(c, day);
        TfJson *bj = body ? tf_json_parse(body, strlen(body), NULL) : NULL;
        const TfJson *want = expect && seals < expect->n ? &expect->kids[seals] : NULL;
        const int want_none = !want || want->type == TJ_NULL;
        for (int f = 0; f < 6; ++f) {
          const TfJson *got = tf_json_get(bj, kPaFields[f]), *exp = want_none ? NULL : tf_json_get(want, kPaFields[f]);
          if (!pa_same(got, exp)) {
            ok = 0;
            CHECK(0, "per_ayah %d (%s), delta %d: %s differs (want %s)", ci, S(k, "name"), seals, kPaFields[f], exp ? "a value" : "none");
          }
        }
        const char *bad = bj ? pa_rules(bj) : NULL;
        CHECK(!bad, "per_ayah %d (%s), delta %d: %s", ci, S(k, "name"), seals, bad ? bad : "");
        if (bj) deltas++;
        tf_json_free(bj);
        free(body);
        seals++;
      }
    }
    CHECK(expect && seals == expect->n, "per_ayah %d (%s): %d deltas, the vector's %d", ci, S(k, "name"), seals, expect ? expect->n : -1);
    CHECK(ok, "per_ayah %d (%s): every delta's recited fields as expect", ci, S(k, "name"));
    tf__client_close(c);
    replayed++;
  }
  printf("  per_ayah: %d cases replayed, %d deltas\n", replayed, deltas);
  CHECK(replayed == 18 && cases && cases->n == 18, "per_ayah: the vectors' 18 cases (%d)", replayed);
  days_key(0);
  tf_json_free(v);
  return done("per_ayah");
}
