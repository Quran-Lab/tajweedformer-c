/* SDK 4.0.5, API_40.md section 37: the API calls as learners see them (`api`) and the time to a ready model (`ready`).
 *
 *   tf40_tests api <folder with api_40.json> <work>   vectors/api_40.json (test/data/sdk_4.0.0, the contract's file at
 *                                                     b8a4ee4 and 9fa3085, byte for byte): routes, classes, buckets and
 *                                                     sends through this library's code; 37.5's ready on a fake clock
 *   tf40_tests api_net - <work>                       37.8 items 2 and 3 on the real HTTP code (libcurl, WinHTTP) against
 *                                                     keep-alive stand-ins on 127.0.0.1 reached under the api hosts' names
 *
 * C cannot tell offline (37.3, 34.9.1's C column): the class vector whose answer is "offline" is read and not compared. */

/* an answer of the vectors as this library sees it: its response, rc, its 28.3 reading and its class (37.3) */
typedef struct {
  TfHttpResponse r;
  int rc, epcls, cls, offline;
  double ms, connect_ms;
  int conn, proto, whole;
} ApiAns;
static int api_not_taken(void *user, const TfHttpResponse *r) {
  (void)user, (void)r;
  return 0;
}
static void api_answer(const char *route, const TfJson *a, ApiAns *o) {
  memset(o, 0, sizeof o->r);
  memset(o, 0, sizeof *o);
  o->r.content_length = o->r.range_start = o->r.range_end = o->r.range_total = -1;
  o->r.conn_new = -1;
  o->r.connect_ms = o->r.total_ms = -1;
  o->ms = o->connect_ms = -1;
  o->conn = -1;
  const char *err = tf_json_str(tf_json_get(a, "error"));
  TfEpReq er;
  memset(&er, 0, sizeof er);
  er.role = TF_EP_API;
  if (err) {
    /* no status: the platform's code for each (34.9.1's C column) */
#ifdef _WIN32
    static const struct {
      const char *e;
      int kind;
      long code;
    } k[] = {{"dns", TF__FAIL_NETWORK, 12007}, {"connect", TF__FAIL_NETWORK, 12029}, {"tls", TF__FAIL_NETWORK, 12175}, {"timeout", TF__FAIL_TIMEOUT, 12002}};
#else
    static const struct {
      const char *e;
      int kind;
      long code;
    } k[] = {{"dns", TF__FAIL_NETWORK, 6}, {"connect", TF__FAIL_NETWORK, 7}, {"tls", TF__FAIL_NETWORK, 35}, {"timeout", TF__FAIL_TIMEOUT, 28}};
#endif
    int kind = TF__FAIL_NETWORK;
    long code = 0;
    for (size_t i = 0; i < sizeof k / sizeof k[0]; ++i)
      if (!strcmp(err, k[i].e)) {
        kind = k[i].kind;
        code = k[i].code;
      }
    o->offline = !strcmp(err, "offline");
    tf__http_note(kind, "x", code);
    o->rc = -1;
  } else {
    o->r.status = (int)tf_json_get(a, "status")->num;
    const TfJson *je = tf_json_get(a, "json_error"), *cut = tf_json_get(a, "cut"), *na = tf_json_get(a, "not_answer"), *cd = tf_json_get(a, "conditional");
    if (je && je->boolean) {
      o->r.body = (char *)malloc(32);
      if (o->r.body) {
        snprintf(o->r.body, 32, "{\"error\":\"refused\"}");
        o->r.body_n = strlen(o->r.body);
      }
    }
    if (cut && cut->boolean) {
      tf__http_note(TF__FAIL_NETWORK, "x", 18);
      o->rc = -1;
    }
    if (na && na->boolean) er.taken = api_not_taken;
    er.not_modified_ok = cd && cd->boolean && !strcmp(route, "config");
    const TfJson *ms = tf_json_get(a, "ms"), *cms = tf_json_get(a, "connect_ms");
    if (ms) o->ms = ms->num;
    if (cms) o->connect_ms = cms->num;
    const char *conn = tf_json_str(tf_json_get(a, "conn")), *pr = tf_json_str(tf_json_get(a, "proto"));
    o->conn = conn ? !strcmp(conn, "new") ? 1 : !strcmp(conn, "reused") ? 0 : -1 : -1;
    o->proto = pr ? !strcmp(pr, "h1") ? 1 : !strcmp(pr, "h2") ? 2 : !strcmp(pr, "h3") ? 3 : 0 : 0;
  }
  o->epcls = tf__ep_class(&er, o->rc, &o->r);
  o->cls = tf__ep_api_class(o->epcls, o->rc, &o->r);
  o->whole = !o->rc && o->r.status > 0 && o->cls != TF_CLS_HTTP_3XX;
}
static const char *api_reading(int epcls) {
  static const char *const n[4] = {"taken", "refusal", "slow_down", "unreachable"};
  return epcls >= 0 && epcls < 4 ? n[epcls] : "?";
}
static int api_route_ix(const char *route) {
  for (int k = 0; route && k < TF_API_ROUTES; ++k)
    if (!strcmp(route, tf__api_routes[k])) return k;
  return -1;
}
/* one entry of `api`, as compared: every field, a key of fail or proto left out read as 0 */
static void api_entry_text(TfBuf *b, const TfJson *e) {
  tf_buf_printf(b, "%s/%s r%lld fail", S(e, "host"), S(e, "route"), N(e, "requests"));
  const TfJson *f = tf_json_get(e, "fail"), *p = tf_json_get(e, "proto");
  for (int k = 0; k < TF_CLS_N; ++k) tf_buf_printf(b, " %lld", N(f, tf__cls_names[k]));
  tf_buf_puts(b, " total");
  const TfJson *t = tf_json_get(e, "total_ms"), *c = tf_json_get(e, "connect_ms"), *m = tf_json_get(e, "moves");
  for (int k = 0; k < 9; ++k) tf_buf_printf(b, " %lld", t && k < t->n ? (long long)t->kids[k].num : -1);
  tf_buf_printf(b, " new %lld reused %lld connect", N(e, "new_conn"), N(e, "reused"));
  for (int k = 0; k < 9; ++k) tf_buf_printf(b, " %lld", c && k < c->n ? (long long)c->kids[k].num : -1);
  tf_buf_printf(b, " proto %lld %lld %lld moves", N(p, "h1"), N(p, "h2"), N(p, "h3"));
  for (int k = 0; m && k < m->n; ++k) tf_buf_printf(b, " %s:%s:%lld", S(&m->kids[k], "to"), S(&m->kids[k], "why"), N(&m->kids[k], "n"));
  tf_buf_printf(b, " day_first %lld;", N(e, "day_first"));
}
static void api_ready_text(TfBuf *b, const TfJson *r) {
  if (!r) {
    tf_buf_puts(b, "ready none;");
    return;
  }
  tf_buf_puts(b, "ready first");
  const TfJson *f = tf_json_get(r, "first"), *l = tf_json_get(r, "later");
  for (int k = 0; k < 9; ++k) tf_buf_printf(b, " %lld", f && k < f->n ? (long long)f->kids[k].num : -1);
  tf_buf_puts(b, " later");
  for (int k = 0; k < 9; ++k) tf_buf_printf(b, " %lld", l && k < l->n ? (long long)l->kids[k].num : -1);
  tf_buf_printf(b, " not %lld day_first %lld keys %d;", N(r, "not_ready"), N(r, "day_first"), r->n);
}
/* the bodies as compared: those that carry api or ready, their day, entries and ready */
static char *api_bodies_text(const TfJson *bodies) {
  TfBuf b;
  tf_buf_init(&b);
  for (int i = 0; bodies && bodies->type == TJ_ARR && i < bodies->n; ++i) {
    const TfJson *x = &bodies->kids[i], *ap = tf_json_get(x, "api"), *ry = tf_json_get(x, "ready");
    if (!ap && !ry) continue;
    tf_buf_printf(&b, "[%s] ", S(x, "day"));
    for (int k = 0; ap && k < ap->n; ++k) api_entry_text(&b, &ap->kids[k]);
    api_ready_text(&b, ry);
    tf_buf_puts(&b, "\n");
  }
  if (!b.p) tf_buf_puts(&b, "");
  return tf_buf_take(&b);
}

/* 37.8 item 6's stand-in: section D's capture, with the app token of the live server (24 hours: a token less than an hour
 * from its end is asked again, and that ask is content of another route) */
static int idle_capture(const TfHttpRequest *q, TfHttpResponse *r, void *u) {
  if (!strstr(q->url, "/v1/attest")) return capture(q, r, u);
  memset(r, 0, sizeof *r);
  answer(r, 200, "{\"token\":\"qlt_v1.test\",\"expires_in\":86400,\"attested\":false}");
  return 0;
}
/* 37.7 (37.4): a seal or midnight marked `other` is a delta that carries something besides api and ready: here a lease's
 * request (PLATFORM_CLIENT 6's lease_ok), counted before it */
static int api_step_other(const TfJson *st) {
  for (int i = 1; st && i < st->n; ++i)
    if (tf_json_str(&st->kids[i]) && !strcmp(st->kids[i].str, "other")) return 1;
  return 0;
}
/* what the Client seals now, as compared, added to `all` */
static void api_collect(TfClient *c, TfBuf *all) {
  char *t = tf__client_take_reports(c);
  TfJson *got = t ? tf_json_parse(t, strlen(t), NULL) : NULL;
  char *gt = api_bodies_text(got);
  tf_buf_puts(all, gt ? gt : "");
  free(gt);
  tf_json_free(got);
  free(t);
}
static int t_api(const char *vec, const char *work) {
  TfJson *v = load_json(vec, "api_40.json");
  if (!v) return 2;
  tf__client_no_timer = 1;
  /* 37.2: the routes */
  const TfJson *routes = tf_json_get(v, "routes");
  int nr = 0;
  for (int i = 0; routes && i < routes->n; ++i, ++nr) {
    const TfJson *k = &routes->kids[i];
    const int got = tf__api_route(S(k, "method"), S(k, "path"));
    const char *want = tf_json_str(tf_json_get(k, "route"));
    CHECK(got == api_route_ix(want), "37.2 route %s %s: %s, want %s", S(k, "method"), S(k, "path"), got >= 0 ? tf__api_routes[got] : "none",
          want ? want : "none");
  }
  CHECK(routes && nr == routes->n && nr >= 18, "37.2: %d route cases of %d", nr, routes ? routes->n : 0);
  /* 37.3: an answer, its 28.3 reading and its class */
  const TfJson *classes = tf_json_get(v, "classes");
  int nc = 0, skipped = 0;
  for (int i = 0; classes && i < classes->n; ++i, ++nc) {
    const TfJson *k = &classes->kids[i];
    ApiAns a;
    api_answer(S(k, "route"), tf_json_get(k, "answer"), &a);
    const char *want = tf_json_str(tf_json_get(k, "class"));
    if (a.offline) { /* C cannot tell offline */
      skipped++;
      tf_http_response_free(&a.r);
      continue;
    }
    CHECK(!strcmp(api_reading(a.epcls), S(k, "reading")) && (want ? a.cls >= 0 && !strcmp(tf__cls_names[a.cls], want) : a.cls < 0),
          "37.3 class '%s': %s %s, want %s %s", S(k, "name"), api_reading(a.epcls), a.cls >= 0 ? tf__cls_names[a.cls] : "none", S(k, "reading"),
          want ? want : "none");
    tf_http_response_free(&a.r);
  }
  CHECK(classes && nc == classes->n && nc >= 21 && skipped == 1, "37.3: %d class cases of %d (%d not for C)", nc, classes ? classes->n : 0, skipped);
  /* 37.3 item 3, 37.5 item 4: the buckets */
  const TfJson *bk = tf_json_get(v, "buckets"), *ms = tf_json_get(bk, "ms"), *sec = tf_json_get(bk, "s"), *tb = tf_json_get(bk, "total_ms_bounds"),
               *rb = tf_json_get(bk, "ready_s_bounds");
  int nb = 0;
  for (int i = 0; ms && i < ms->n; ++i, ++nb)
    CHECK(tf__api_bucket_ms(tf_json_get(&ms->kids[i], "ms")->num) == N(&ms->kids[i], "bucket"), "37.3 bucket of %.1f ms", tf_json_get(&ms->kids[i], "ms")->num);
  for (int i = 0; sec && i < sec->n; ++i, ++nb)
    CHECK(tf__api_bucket_s(tf_json_get(&sec->kids[i], "s")->num) == N(&sec->kids[i], "bucket"), "37.5 bucket of %.2f s", tf_json_get(&sec->kids[i], "s")->num);
  CHECK(tb && tb->n == 8 && rb && rb->n == 8 && nb >= 24, "the buckets: %d cases", nb);
  for (int i = 0; tb && i < tb->n; ++i) CHECK(tf__api_bucket_ms(tb->kids[i].num) == i + 1 && tf__api_bucket_ms(tb->kids[i].num - 0.001) == i, "a bound in the bucket above");
  /* 37.7 sends: one install's steps through this library's counter, the bodies it seals compared */
  const TfJson *sends = tf_json_get(v, "sends");
  int ns = 0;
  for (int i = 0; sends && i < sends->n; ++i, ++ns) {
    const TfJson *k = &sends->kids[i], *steps = tf_json_get(k, "steps");
    char w[1100];
    snprintf(w, sizeof w, "%s/sends_%d", work, i);
    tf__remove_tree(w);
    tf__now_override = 1795482000LL; /* 2026-11-24 01:00 UTC (DAY0 of the vectors) */
    TfBuf all;
    tf_buf_init(&all);
    tf__telemetry_test_off = 0;
    TfClient *c = test_client(w, NULL);
    char *first = c ? tf__client_take_reports(c) : NULL; /* the launch's own counts go into a body of their own */
    free(first);
    for (int s = 0; c && steps && s < steps->n; ++s) {
      const TfJson *st = &steps->kids[s];
      const char *what = tf_json_str(&st->kids[0]);
      if (!strcmp(what, "call")) {
        const char *route = tf_json_str(&st->kids[1]);
        const int rix = api_route_ix(route);
        const TfJson *hosts = &st->kids[2], *answers = &st->kids[3];
        for (int h = 0; h < answers->n; ++h) {
          ApiAns a;
          api_answer(route, &answers->kids[h], &a);
          const char *host = hosts->kids[h].str;
          /* the next host's move first, as tf__ep_http counts it when that host is asked */
          tf__client_count_api(c, host, rix, a.cls, a.whole ? a.ms : -1.0, a.r.status > 0 ? a.conn : -1, a.connect_ms, a.r.status > 0 ? a.proto : 0);
          tf_http_response_free(&a.r);
          if (a.epcls != TF_EP_UNREACHABLE) break;
          if (h + 1 < answers->n) tf__client_count_api_move(c, host, rix, hosts->kids[h + 1].str, a.cls);
        }
      } else if (!strcmp(what, "ready")) {
        const char *kind = tf_json_str(&st->kids[1]);
        tf__client_count_ready_kind(c, !strcmp(kind, "first") ? 0 : !strcmp(kind, "later") ? 1 : 2, st->n > 2 ? st->kids[2].num : 0);
      } else if (!strcmp(what, "seal")) {
        if (api_step_other(st)) tf__client_count_lease(c, 0);
        api_collect(c, &all);
      } else if (!strcmp(what, "midnight")) {
        /* the day's counts are sealed with its last delta (34.9.3 item 4), then the next day */
        if (api_step_other(st)) tf__client_count_lease(c, 0);
        tf__now_override += 86400;
        api_collect(c, &all);
      } else if (!strcmp(what, "off")) {
        tf__telemetry_test_off = 1;
        char *t = tf__client_take_reports(c); /* the pending counts are dropped */
        free(t);
      }
    }
    char *got = tf_buf_take(&all);
    char *want = api_bodies_text(tf_json_get(k, "bodies"));
    CHECK(c && !strcmp(got ? got : "", want ? want : ""), "37.7 sends '%s':\n got  %s\n want %s", S(k, "name"), got ? got : "(none)", want ? want : "");
    free(got);
    free(want);
    tf__telemetry_test_off = 0;
    if (c) tf__client_close(c);
  }
  tf__now_override = 0;
  CHECK(sends && ns == sends->n && ns >= 14, "37.7: %d send cases of %d", ns, sends ? sends->n : 0);
  /* 37.8 item 6: a Client left open with no take, on a fake clock. After the first sends that follow its start, no POST
   * /v1/events for an hour of send points; then one take, and the next send point posts it with the held events counts */
  {
    char w[1100];
    snprintf(w, sizeof w, "%s/idle", work);
    tf__remove_tree(w);
    tf__now_override = 1795482000LL;
    tf_http_set_transport(idle_capture, NULL);
    g_nb = 0;
    TfClient *c = test_client(w, NULL);
    int early = 0, idle = 0;
    for (int s = 0; c && s < 3; ++s) { /* the start's sends: the launch, then what its own first send counted */
      tf__now_override += 900;
      const int before = g_nb;
      tf__client_flush(c, 1);
      early += g_nb > before;
    }
    for (int s = 0; c && s < 4; ++s) { /* an hour of send points */
      tf__now_override += 900;
      const int before = g_nb;
      tf__client_flush(c, 1);
      idle += g_nb - before;
    }
    if (c) a_take(c, 5.0, -1, 0, -1, 0);
    tf__now_override += 900;
    const int before = g_nb;
    if (c) tf__client_flush(c, 1);
    const int after = g_nb - before;
    TfJson *b = after == 1 ? tf_json_parse(g_bodies[g_nb - 1], strlen(g_bodies[g_nb - 1]), NULL) : NULL;
    const TfJson *ev = NULL, *ap = tf_json_get(b, "api");
    for (int k = 0; ap && k < ap->n; ++k)
      if (!strcmp(S(&ap->kids[k], "route"), "events")) ev = &ap->kids[k];
    CHECK(c && early >= 1 && idle == 0 && after == 1 && ev && N(ev, "requests") >= 1 && tf_json_get(b, "cohorts") && tf_json_get(b, "cohorts")->n == 1,
          "37.8 item 6: %d post(s) at the start, %d in an idle hour (want 0), %d after a take (want 1), its events entry %lld request(s)", early, idle,
          after, ev ? N(ev, "requests") : -1);
    printf("  37.8 item 6: %d post(s) at the start's send points, none in an idle hour, then the take's with %lld held events request(s)\n", early,
           ev ? N(ev, "requests") : -1);
    tf_json_free(b);
    if (c) tf__client_close(c);
    tf_http_set_transport(tf_test_net, NULL);
    tf__now_override = 0;
  }
  /* 37.8 item 4, 37.5: on a fake clock. The first ask of the process is timed; a later one is not; a failed one is not_ready
   * only; a ready one of 0.8 s is in later's first bucket (under 1 s), one of a first launch in first */
  {
    char w[1100];
    snprintf(w, sizeof w, "%s/ready", work);
    tf__remove_tree(w);
    TfClientOptions o;
    memset(&o, 0, sizeof o);
    o.key = "qlk_v1_test_aaaaaaaaaaaaaaaaaaaaaa";
    o.app_id = "com.example.recite";
    o.storage = w;
    TfClient *c = tf_client_create(&o); /* the app's Client: its asks are the app's */
    char *t0 = c ? tf__client_take_reports(c) : NULL;
    free(t0);
    tf__ready_reset();
    /* a prefetch with no network (the test transport reaches no host): failed, not_ready; the next ask counts nothing */
    const int rc1 = c ? tf_client_prefetch(c, NULL) : 0, rc2 = c ? tf_client_prefetch(c, NULL) : 0;
    tf__client_count_ready_kind(c, 1, 0.8);
    tf__client_count_ready_kind(c, 0, 41.5);
    char *t = c ? tf__client_take_reports(c) : NULL;
    TfJson *got = t ? tf_json_parse(t, strlen(t), NULL) : NULL;
    const TfJson *ry = NULL;
    for (int i = 0; got && i < got->n && !ry; ++i) ry = tf_json_get(&got->kids[i], "ready");
    const TfJson *lt = tf_json_get(ry, "later"), *fi = tf_json_get(ry, "first");
    CHECK(rc1 != 0 && rc2 != 0 && ry && N(ry, "not_ready") == 1 && lt && lt->kids[0].num == 1 && fi && fi->kids[5].num == 1 && N(ry, "day_first") == 1,
          "37.5: the failed first ask not_ready 1 (the second not counted), 0.8 s in later[0], 41.5 s in first[5]: %s", t ? t : "");
    tf_json_free(got);
    free(t);
    if (c) tf_client_destroy(c);
  }
  tf_json_free(v);
  return done("api");
}

/* ------------------------------------------------------------------ 37.8 items 2 and 3 on the real HTTP code */
typedef struct {
  int status;     /* the answer's status */
  int cut;        /* the body cut after 2 bytes */
} ApiLbMode;
static ApiLbMode g_api_lb;
static void api_lb_handler(void *user, const TfLbRequest *q, TfLbAnswer *a) {
  (void)user, (void)q;
  static const char ok[] = "{\"ok\":true,\"padding\":\"0123456789\"}";
  a->status = g_api_lb.status ? g_api_lb.status : 200;
  snprintf(a->headers, sizeof a->headers, "content-type: application/json\r\n");
  if (a->status != 304) {
    a->body = (char *)malloc(sizeof ok);
    if (a->body) memcpy(a->body, ok, sizeof ok);
    a->body_n = a->body ? sizeof ok - 1 : 0;
  }
  if (g_api_lb.cut) a->cut = 2;
}
static char g_api_a[64], g_api_b[64];
static const char *api_net_origin(const char *host) {
  if (!strcmp(host, "api.quranlab.ai")) return g_api_a;
  if (!strcmp(host, "api-b.tajweedformer.com")) return g_api_b;
  return "http://127.0.0.1:1";
}
static int api_ep(TfClient *c, const char *method, const char *path, int not_modified_ok, TfHttpResponse *r) {
  TfHttpRequest q;
  memset(&q, 0, sizeof q);
  q.method = method;
  if (strcmp(method, "GET")) {
    q.body = "{}";
    q.body_n = 2;
  }
  q.timeout_s = 10;
  TfEpReq er;
  memset(&er, 0, sizeof er);
  er.role = TF_EP_API;
  er.path = path;
  er.not_modified_ok = not_modified_ok;
  const int rc = tf__ep_http(tf__client_endpoints(c), &er, &q, r, NULL);
  return rc;
}
static const TfJson *api_entry_of(const TfJson *bodies, const char *host, const char *route) {
  for (int i = 0; bodies && i < bodies->n; ++i) {
    const TfJson *ap = tf_json_get(&bodies->kids[i], "api");
    for (int k = 0; ap && k < ap->n; ++k)
      if (!strcmp(S(&ap->kids[k], "host"), host) && !strcmp(S(&ap->kids[k], "route"), route)) return &ap->kids[k];
  }
  return NULL;
}
static int t_api_net(const char *work) {
#ifndef _WIN32
  unsetenv("http_proxy");
  unsetenv("HTTP_PROXY");
  unsetenv("all_proxy");
  unsetenv("ALL_PROXY");
#endif
  tf_http_set_transport(tf_test_net, NULL);
  tf__client_no_timer = 1;
  TfLbServer *sa = tf_lb_start_keepalive(api_lb_handler, NULL), *sb = tf_lb_start_keepalive(api_lb_handler, NULL);
  if (!sa || !sb) return 2;
  snprintf(g_api_a, sizeof g_api_a, "http://127.0.0.1:%d", tf_lb_port(sa));
  snprintf(g_api_b, sizeof g_api_b, "http://127.0.0.1:%d", tf_lb_port(sb));
  tf__ep_test_origin = api_net_origin;
  char w[1100];
  snprintf(w, sizeof w, "%s/net", work);
  tf__remove_tree(w);
  TfClient *c = test_client(w, NULL);
  char *t0 = c ? tf__client_take_reports(c) : NULL;
  free(t0);
  TfHttpResponse r;
  /* 3. four calls at a Client's start: new_conn 1 and reused at least 3 (37.8 item 3); their times, h1 */
  memset(&g_api_lb, 0, sizeof g_api_lb);
  int ok4 = 0;
  for (int i = 0; c && i < 4; ++i)
    if (!api_ep(c, "GET", "/v1/config?key=x", 0, &r)) {
      ok4 += r.status == 200;
      tf_http_response_free(&r);
    }
  /* 2. a 304 to a conditional config: taken, with its time */
  g_api_lb.status = 304;
  const int rc304 = c ? api_ep(c, "GET", "/v1/config?key=x", 1, &r) : -1;
  if (!rc304) tf_http_response_free(&r);
  /* a 429: http_429 and no move */
  g_api_lb.status = 429;
  const int rc429 = c ? api_ep(c, "POST", "/v1/register", 0, &r) : -1;
  if (!rc429) tf_http_response_free(&r);
  /* a cut body: cut, no time */
  g_api_lb.status = 200;
  g_api_lb.cut = 1;
  if (c && !api_ep(c, "POST", "/v1/events", 0, &r)) tf_http_response_free(&r);
  g_api_lb.cut = 0;
  char *t = c ? tf__client_take_reports(c) : NULL;
  TfJson *got = t ? tf_json_parse(t, strlen(t), NULL) : NULL;
  const TfJson *cfg = api_entry_of(got, "api.quranlab.ai", "config"), *reg = api_entry_of(got, "api.quranlab.ai", "register"),
               *ev = api_entry_of(got, "api.quranlab.ai", "events");
  long long tsum = 0;
  for (int k = 0; cfg && k < 9; ++k) tsum += (long long)tf_json_get(cfg, "total_ms")->kids[k].num;
  CHECK(ok4 == 4 && cfg && N(cfg, "requests") == 5 && N(cfg, "new_conn") == 1 && N(cfg, "reused") >= 3 && tsum == 5 && N(tf_json_get(cfg, "proto"), "h1") == 5 &&
            N(cfg, "day_first") == 1,
        "37.8 item 3: four calls and a 304: requests %lld, new_conn %lld, reused %lld, times %lld, h1 %lld", cfg ? N(cfg, "requests") : -1,
        cfg ? N(cfg, "new_conn") : -1, cfg ? N(cfg, "reused") : -1, tsum, cfg ? N(tf_json_get(cfg, "proto"), "h1") : -1);
  CHECK(reg && N(tf_json_get(reg, "fail"), "http_429") == 1 && tf_json_get(reg, "moves")->n == 0 && !api_entry_of(got, "api-b.tajweedformer.com", "register"),
        "37.8 item 2: a 429 is http_429, no move, no other host");
  long long esum = 0;
  for (int k = 0; ev && k < 9; ++k) esum += (long long)tf_json_get(ev, "total_ms")->kids[k].num;
  CHECK(ev && N(tf_json_get(ev, "fail"), "cut") == 1 && esum == 0, "37.8 item 2: a cut body is cut, with no time");
  printf("  four calls: new_conn %lld, reused %lld\n", cfg ? N(cfg, "new_conn") : -1, cfg ? N(cfg, "reused") : -1);
  tf_json_free(got);
  free(t);
  /* 2. a first host that refuses the connection, a second that answers: connect 1 and a move on the first, day_first 1 on
   * the first entry of the route only */
  snprintf(g_api_a, sizeof g_api_a, "http://127.0.0.1:%d", tf_lb_closed_port());
  if (c) {
    char w2[1100];
    snprintf(w2, sizeof w2, "%s/net_refused", work);
    tf__remove_tree(w2);
    tf__client_close(c);
    c = test_client(w2, NULL);
    char *t1 = c ? tf__client_take_reports(c) : NULL;
    free(t1);
  }
  const int rcr = c ? api_ep(c, "GET", "/v1/attest/challenge", 0, &r) : -1;
  if (!rcr) tf_http_response_free(&r);
  t = c ? tf__client_take_reports(c) : NULL;
  got = t ? tf_json_parse(t, strlen(t), NULL) : NULL;
  const TfJson *ea = api_entry_of(got, "api.quranlab.ai", "challenge"), *eb = api_entry_of(got, "api-b.tajweedformer.com", "challenge");
  const TfJson *mv = tf_json_get(ea, "moves");
  CHECK(!rcr && ea && eb && N(tf_json_get(ea, "fail"), "connect") == 1 && N(ea, "new_conn") == 0 && N(ea, "reused") == 0 && mv && mv->n == 1 &&
            !strcmp(S(&mv->kids[0], "to"), "api-b.tajweedformer.com") && !strcmp(S(&mv->kids[0], "why"), "connect") && N(ea, "day_first") == 1 &&
            N(eb, "day_first") == 0 && N(eb, "requests") == 1,
        "37.8 item 2: a refused first host: %s", t ? t : "");
  tf_json_free(got);
  free(t);
  if (c) tf__client_close(c);
  tf__ep_test_origin = NULL;
  tf_lb_stop(sa);
  tf_lb_stop(sb);
  return done("api_net");
}
