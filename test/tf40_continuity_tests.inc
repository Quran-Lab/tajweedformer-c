/* SDK 4.0.5, CONTINUITY_40.md section 38: downloads that survive the app.
 *
 *   tf40_tests continuity <flow fixture> <folder with continuity_40.json> <work>
 *
 * 1. vectors/continuity_40.json (test/data/sdk_4.0.0, the contract's file at 9fa3085): the cases C has. `leave`'s C case
 *    (no event: nothing), `answer` (9: the first answer of a resumed request), `lease` (12: what a lease answer does to
 *    kept bytes), `record` (9: whether the owed record stays), `telemetry` (11: the server's check of the downloads
 *    entry's fields) and `resume_ms_buckets` (12). `relaunch` has no C case (its cases are Apple's and Android's).
 * 2. 38.10 item 6 on the flow stand-in: a download cut at its weights and the Client destroyed (the process's end), then a
 *    new Client and no call of the app: the resume starts on its own, asks for the weights from the kept byte, and the
 *    build is installed. Item 7: a lease that never comes during a resumed download keeps the kept bytes. */

static int cont_case_count(const TfJson *v, const char *k) {
  const TfJson *l = tf_json_get(v, k);
  return l && l->type == TJ_ARR ? l->n : -1;
}
static long long cont_n(const TfJson *o, const char *k, long long dflt) {
  const TfJson *v = tf_json_get(o, k);
  return v && v->type == TJ_NUM ? (long long)v->num : dflt;
}
/* the build folder's file of the flow fixture's build */
static void cont_path(char *out, size_t n, const char *work, const char *build, const char *rel) {
  snprintf(out, n, "%s/models/%s/%s", work, build, rel);
}
static int cont_installed(const char *work, const char *build) {
  char p[1300], *t = NULL;
  size_t n = 0;
  snprintf(p, sizeof p, "%s/models/%s.install", work, build);
  const int ok = !tf_read_file(p, &t, &n) && t && !strncmp(t, "installed", 9);
  free(t);
  return ok;
}
typedef struct {
  TfClient *c;
  int rc;
} ContPrefetch;
static void cont_prefetch(void *arg) {
  ContPrefetch *p = (ContPrefetch *)arg;
  p->rc = tf_client_prefetch(p->c, NULL);
}
/* 38.5 item 7: what a prefetch that joins the resume reported */
static int g_cont_prog_n;
static long long g_cont_prog_done, g_cont_prog_total;
static void cont_progress(void *user, long long done, long long total) {
  (void)user;
  g_cont_prog_n++;
  g_cont_prog_done = done;
  g_cont_prog_total = total;
}
static int cont_layers_requests(void) {
  int n = 0;
  tf_mutex_lock(&g_f_lock);
  for (int k = 0; k < g_f.n_req; ++k) n += strstr(g_f.req[k], "layers.zfw.qle") != NULL;
  tf_mutex_unlock(&g_f_lock);
  return n;
}

static int t_continuity(const char *fixture, const char *vec, const char *work) {
  TfJson *v = load_json(vec, "continuity_40.json");
  if (!v) return 2;
  /* ---- 1. the vectors */
  int read = 0;
  const TfJson *lv = tf_json_get(v, "leave");
  for (int i = 0; lv && i < lv->n; ++i)
    if (!strcmp(S(tf_json_get(&lv->kids[i], "state"), "platform"), "c")) {
      const TfJson *acts = tf_json_get(&lv->kids[i], "actions");
      CHECK(acts && acts->n == 0, "38.4 leave, C: no event, nothing to do (%d actions)", acts ? acts->n : -1);
      read++;
    }
  CHECK(read == 1, "38.4: the leave case of C (%d)", read);
  const TfJson *an = tf_json_get(v, "answer");
  int na = 0;
  static const char *const acts[4] = {"go_on", "failed_attempt", "beside", "restart"};
  for (int i = 0; an && i < an->n; ++i, ++na) {
    const TfJson *c = &an->kids[i], *f = tf_json_get(c, "file"), *a = tf_json_get(c, "answer");
    const char *why = NULL;
    const int got = tf__cont_first_answer(cont_n(f, "size", 0), cont_n(f, "from", 0), tf_json_get(f, "if_range") && tf_json_get(f, "if_range")->boolean,
                                          tf_json_get(f, "single") && tf_json_get(f, "single")->boolean, (int)cont_n(a, "status", 0), cont_n(a, "start", -1),
                                          cont_n(a, "end", -1), cont_n(a, "total", -1), cont_n(a, "length", -1), &why);
    const char *want = tf_json_str(&tf_json_get(c, "action")->kids[0]), *want_why = tf_json_str(tf_json_get(c, "restarted"));
    CHECK(!strcmp(acts[got], want) && ((!why && !want_why) || (why && want_why && !strcmp(why, want_why))), "38.6 answer %s: %s (%s), want %s (%s)",
          S(c, "name"), acts[got], why ? why : "-", want, want_why ? want_why : "-");
  }
  CHECK(na == cont_case_count(v, "answer") && na >= 9, "38.6: %d answer cases", na);
  const TfJson *ls = tf_json_get(v, "lease");
  int nl = 0;
  for (int i = 0; ls && i < ls->n; ++i, ++nl) {
    const TfJson *c = &ls->kids[i], *w = tf_json_get(c, "actions");
    const int got = tf__cont_lease(tf_json_get(c, "confirmed")->boolean, S(c, "answer"));
    int want = 0;
    for (int k = 0; w && k < w->n; ++k) {
      const char *x = w->kids[k].str;
      want |= !strcmp(x, "confirm") ? TF_LEASE_CONFIRM : !strcmp(x, "keep") ? TF_LEASE_KEEP : !strcmp(x, "drop_unconfirmed") ? TF_LEASE_DROP
              : !strcmp(x, "refetch_from_answer")                            ? TF_LEASE_REFETCH
              : !strcmp(x, "remove_models")                                  ? TF_LEASE_REMOVE
                                                                             : 64;
    }
    CHECK(got == want, "38.6 lease (confirmed %d, %s): %d, want %d", tf_json_get(c, "confirmed")->boolean, S(c, "answer"), got, want);
  }
  CHECK(nl == cont_case_count(v, "lease") && nl >= 12, "38.6: %d lease cases", nl);
  const TfJson *rc = tf_json_get(v, "record");
  int nr = 0;
  for (int i = 0; rc && i < rc->n; ++i, ++nr)
    CHECK(tf__cont_record_keep(S(&rc->kids[i], "stopped_by")) == !strcmp(S(&rc->kids[i], "owed_record"), "keep"), "38.3 record %s",
          S(&rc->kids[i], "stopped_by"));
  CHECK(nr == cont_case_count(v, "record") && nr >= 9, "38.3: %d record cases", nr);
  const TfJson *tl = tf_json_get(v, "telemetry");
  int nt = 0;
  for (int i = 0; tl && i < tl->n; ++i, ++nt) {
    const char *got = tf__downloads_problem(tf_json_get(&tl->kids[i], "entry")), *want = tf_json_str(tf_json_get(&tl->kids[i], "refused"));
    CHECK((!got && !want) || (got && want && !strcmp(got, want)), "38.8 telemetry %d: %s, want %s", i, got ? got : "taken", want ? want : "taken");
  }
  CHECK(nt == cont_case_count(v, "telemetry") && nt >= 11, "38.8: %d telemetry cases", nt);
  const TfJson *rb = tf_json_get(v, "resume_ms_buckets");
  int nb = 0;
  for (int i = 0; rb && i < rb->n; ++i, ++nb)
    CHECK(tf__resume_bucket(cont_n(&rb->kids[i], "ms", -1)) == cont_n(&rb->kids[i], "bucket", -2), "38.8 resume_ms %lld", cont_n(&rb->kids[i], "ms", -1));
  CHECK(nb == cont_case_count(v, "resume_ms_buckets") && nb >= 12, "38.8: %d bucket cases", nb);
  CHECK(cont_case_count(v, "relaunch") >= 23, "38.5: the relaunch cases are read (%d; none is C's)", cont_case_count(v, "relaunch"));
  tf_json_free(v);

  /* ---- 2. 38.10 items 6 and 7 on the flow stand-in */
  TfJson *fx = flow_setup(fixture);
  if (!fx) return 2;
  const int hedge0 = tf__hedge_ms;
  tf__hedge_ms = 0; /* the stand-in holds the weights on purpose: no second request */
  tf__download_pause_ms = 1;
  const char *build = S(fx, "build");
  char w[1100], part[1400], owed[1400];
  char *cpu_owed = NULL;
  for (int round = 0; round < 2; ++round) {
    snprintf(w, sizeof w, "%s/%s", work, round ? "lease_fails" : "resume");
    fake_reset(LEASE_HOST_BASE);
    /* the weights' first answer ends at 40 %, and the pause before their resume is long: the process ends during it */
    g_f.cut_url = "layers.zfw.qle", g_f.cut_n = 1, g_f.cut_pct = 40;
    tf__download_pause_ms = 20000;
    TfClient *c = flow_client(w);
    ContPrefetch pf = {c, -1};
    TfThread th;
    const int started = c && !tf_thread_start(&th, cont_prefetch, &pf);
    cont_path(part, sizeof part, w, build, "cdn/layers.zfw.qle.part");
    long long kept = 0;
    for (int i = 0; i < 500 && kept <= 0; ++i) {
      tf__sleep_ms(10);
      FILE *f = fopen(part, "rb");
      if (f) {
        fseek(f, 0, SEEK_END);
        kept = ftell(f);
        fclose(f);
      }
    }
    tf__sleep_ms(200);
    if (c) tf_client_destroy(c); /* the process ends: its download is cancelled, its kept bytes stay (16.3) */
    if (started) tf_thread_join(th);
    snprintf(owed, sizeof owed, "%s/models/%s.owed", w, build);
    FILE *f = fopen(part, "rb");
    if (f) {
      fseek(f, 0, SEEK_END);
      kept = ftell(f);
      fclose(f);
    }
    CHECK(pf.rc != 0 && kept > 0 && tf_file_exists(owed), "38.%s: the cut download kept %lld bytes and its owed record (%s)", round ? "6" : "5", kept,
          tf_file_exists(owed) ? "there" : "gone");
    /* the CPU set's owed record as the process left it (round 0: the model of a context's record, below) */
    if (!round) {
      size_t on = 0;
      free(cpu_owed);
      cpu_owed = NULL;
      if (tf_read_file(owed, &cpu_owed, &on)) cpu_owed = NULL;
    }
    /* the next start */
    g_f.cut_url = NULL;
    tf__download_pause_ms = 1;
    if (round) {
      /* the lease's answer never comes (unreachable), and the lease the cut download got is gone (it expired), so the
       * resume must ask for one beside its files */
      g_f.fail_url = "/v1/model-key", g_f.fail_status = 503;
      char lp[1300];
      snprintf(lp, sizeof lp, "%s/install/lease.json", w);
      remove(lp);
    }
    tf_mutex_lock(&g_f_lock);
    g_f.n_req = 0;
    tf_mutex_unlock(&g_f_lock);
    tf__client_resume_on = 1;
    if (!round) g_f.hold_url = "layers.zfw.qle", g_f.hold_ms = 800; /* the resume's weights take a moment: the prefetch joins */
    const double t0 = tf__now_s();
    c = flow_client_in(w);
    double first_file = -1;
    long long range_from = -1;
    for (int i = 0; i < 1000 && first_file < 0; ++i) {
      tf_mutex_lock(&g_f_lock);
      for (int k = 0; k < g_f.n_req && first_file < 0; ++k)
        if (strstr(g_f.req[k], "layers.zfw.qle")) {
          first_file = tf__now_s() - t0;
          range_from = g_f.req_from[k];
        }
      tf_mutex_unlock(&g_f_lock);
      if (first_file < 0) tf__sleep_ms(5);
    }
    if (!round) {
      /* 38.5 item 7: a prefetch made meanwhile joins the resume: it reports the resume's progress, and no byte is asked for
       * twice */
      TfPrefetchOptions po;
      memset(&po, 0, sizeof po);
      po.on_progress = cont_progress;
      g_cont_prog_n = 0;
      const int prc = c ? tf_client_prefetch(c, &po) : -1;
      g_f.hold_url = NULL;
      CHECK(prc == 0 && g_cont_prog_n >= 1 && g_cont_prog_total > 0 && g_cont_prog_done > 0 && cont_layers_requests() == 1,
            "38.5 item 7: the joining prefetch: rc %d, %d progress calls (last %lld of %lld), the weights asked %d time(s)", prc, g_cont_prog_n,
            g_cont_prog_done, g_cont_prog_total, cont_layers_requests());
      int done = 0;
      for (int i = 0; i < 600 && !done; ++i) {
        done = cont_installed(w, build);
        if (!done) tf__sleep_ms(50);
      }
      /* 38.10 item 6: no call of the app; the resume asked for the weights from the kept byte, and the build is in place */
      CHECK(c && first_file >= 0 && range_from == kept && done && !tf_file_exists(owed),
            "38.5: the resume at the start: the weights asked %.2f s after the Client's creation from byte %lld (kept %lld), installed %d, owed "
            "record %s",
            first_file, range_from, kept, done, tf_file_exists(owed) ? "left" : "removed");
      printf("  38.5: the weights asked again %.0f ms after the Client's creation, from byte %lld of %lld kept; the build installed with no call\n",
             first_file * 1000.0, range_from, kept);
      /* 38.8, 38.9: the start's continuation is counted; a delta carries it only from an SDK that says 4.0.5 or later */
      tf__sdk_version_test = "4.0.3";
      char *d403 = c ? tf__client_day_body(c) : NULL;
      tf__sdk_version_test = "4.0.5";
      char *d405 = c ? tf__client_day_body(c) : NULL;
      tf__sdk_version_test = NULL;
      CHECK(d403 && d405 && !strstr(d403, "\"continued\"") && strstr(d405, "\"continued\":{\"start\":1}") && strstr(d405, "\"resumed_kb\""),
            "38.8: continued and resumed_kb in a 4.0.5 delta only (4.0.3: %s; 4.0.5: %s)", d403 && strstr(d403, "continued") ? "has" : "none",
            d405 && strstr(d405, "continued") ? "has" : "none");
      free(d403);
      free(d405);
    } else {
      /* item 7: the lease never answers; the resume ends, and the kept bytes and the owed record stay */
      if (c) tf_client_destroy(c);
      c = NULL;
      long long after = -1;
      f = fopen(part, "rb");
      if (f) {
        fseek(f, 0, SEEK_END);
        after = ftell(f);
        fclose(f);
      }
      /* the weights' CDN form may be whole by now (the resume fetched beside the lease): kept too, never installed */
      char whole[1400];
      cont_path(whole, sizeof whole, w, build, "cdn/layers.zfw.qle");
      const int complete = tf_file_exists(whole);
      CHECK((after >= kept || complete) && kept > 0 && tf_file_exists(owed) && !cont_installed(w, build),
            "38.6: a lease that never came kept the bytes (%lld, were %lld; whole %d) and the owed record", after, kept, complete);
    }
    tf__client_resume_on = 0;
    g_f.fail_url = NULL;
    if (c) tf_client_destroy(c);
  }
  /* 38.3, 38.5: another context's files are an owed download too. The installed build of round 0 misses one file of its
   * context and holds that context's owed record (the CPU set's record, made a context's): a new Client fetches the file at
   * its start, with no call of the app, and removes the record */
  {
    snprintf(w, sizeof w, "%s/resume", work);
    char ctx_owed[1400], frames[1400];
    snprintf(ctx_owed, sizeof ctx_owed, "%s/models/%s.context.c16_l64.owed", w, build);
    cont_path(frames, sizeof frames, w, build, "dev/c16_l64/frames.zfw.qld");
    int setup = 0;
    const char *k = cpu_owed ? strstr(cpu_owed, "\"kind\":\"first_install\"") : NULL;
    if (k) {
      TfBuf b;
      tf_buf_init(&b);
      tf_buf_printf(&b, "%.*s\"kind\":\"context\"%s", (int)(k - cpu_owed), cpu_owed, k + strlen("\"kind\":\"first_install\""));
      setup = b.p && !tf_write_file(ctx_owed, b.p, b.n) && !remove(frames);
      tf_buf_free(&b);
    }
    fake_reset(LEASE_HOST_BASE);
    tf__client_resume_on = 1;
    TfClient *c = flow_client_in(w);
    int back = 0;
    for (int i = 0; i < 300 && !back; ++i) {
      back = tf_file_exists(frames) && !tf_file_exists(ctx_owed);
      if (!back) tf__sleep_ms(50);
    }
    CHECK(setup && back && cont_installed(w, build), "38.5: another context's owed download resumed at the start (set up %d, file back and record gone %d)",
          setup, back);
    if (!back) {
      printf("    record %s, file %s, installed %d; the stand-in's requests:\n", tf_file_exists(ctx_owed) ? "left" : "gone",
             tf_file_exists(frames) ? "back" : "missing", cont_installed(w, build));
      tf_mutex_lock(&g_f_lock);
      for (int k = 0; k < g_f.n_req; ++k) printf("      %s (from %lld)\n", g_f.req[k], g_f.req_from[k]);
      tf_mutex_unlock(&g_f_lock);
    }
    tf__client_resume_on = 0;
    if (c) tf_client_destroy(c);
  }
  free(cpu_owed);
  tf__hedge_ms = hedge0;
  tf__download_pause_ms = 1000;
  tf_http_set_transport(tf_test_net, NULL);
  tf_json_free(fx);
  return done("continuity");
}
