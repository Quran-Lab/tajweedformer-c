/* SDK 4.0.5 (plan A2): the API's kept connections and the connection opened while the Client starts, on the real HTTP
 * code (libcurl, WinHTTP) against a keep-alive stand-in on 127.0.0.1 (tf_loopback.c), which counts the connections it
 * accepts. Before 4.0.5 every API request opened a connection of its own; from 4.0.5 a Client's requests to one host go
 * on one connection (API_40.md 37.8 item 3: new_conn 1 and reused 3 for four calls).
 *
 *   tf40_tests conn - <work>                  the checks (ctest tf40_conn)
 *   tf40_tests conn_bench <origin> <calls>    a measurement, never in ctest: <calls> GETs of <origin>/v1/health (a route
 *                                             that takes no key; nothing of an install is sent) with the 4.0.4 way (no
 *                                             pool) and the 4.0.5 way (the pool), and the time and connections of each */

typedef struct {
  TfMutex lock;
  int health, other;
  int health_auth;  /* a /v1/health request carried a key or a token */
  int delay_ms;     /* every answer waits this long */
  int health_delay_ms;
} ConnLb;
static ConnLb g_conn;
static void conn_handler(void *user, const TfLbRequest *q, TfLbAnswer *a) {
  (void)user;
  char v[256];
  const int health = !strcmp(q->path, "/v1/health");
  tf_mutex_lock(&g_conn.lock);
  if (health) {
    g_conn.health++;
    if (tf_lb_header(q, "authorization", v, sizeof v)[0] || tf_lb_header(q, "x-qlab-key", v, sizeof v)[0]) g_conn.health_auth++;
  } else {
    g_conn.other++;
  }
  const int wait = health && g_conn.health_delay_ms ? g_conn.health_delay_ms : g_conn.delay_ms;
  tf_mutex_unlock(&g_conn.lock);
  if (wait > 0) tf__sleep_ms(wait);
  static const char ok[] = "{\"ok\":true}";
  a->status = 200;
  snprintf(a->headers, sizeof a->headers, "content-type: application/json\r\n");
  a->body = (char *)malloc(sizeof ok);
  if (a->body) memcpy(a->body, ok, sizeof ok);
  a->body_n = a->body ? sizeof ok - 1 : 0;
}
/* one API request through the endpoint set (its pool, as every API request of a Client) */
static int conn_get(TfEndpoints *e, const char *path, TfHttpResponse *r) {
  TfHttpRequest q;
  memset(&q, 0, sizeof q);
  q.method = "GET";
  q.timeout_s = 30;
  TfEpReq er;
  memset(&er, 0, sizeof er);
  er.role = TF_EP_API;
  er.path = path;
  return tf__ep_http(e, &er, &q, r, NULL);
}
typedef struct {
  TfEndpoints *e;
  int rc, status;
} ConnThread;
static void conn_thread(void *arg) {
  ConnThread *t = (ConnThread *)arg;
  TfHttpResponse r;
  t->rc = conn_get(t->e, "/v1/config", &r);
  t->status = t->rc ? 0 : r.status;
  if (!t->rc) tf_http_response_free(&r);
}

static int t_conn(const char *work) {
#ifndef _WIN32
  unsetenv("http_proxy");
  unsetenv("HTTP_PROXY");
  unsetenv("all_proxy");
  unsetenv("ALL_PROXY");
#endif
  tf_mutex_init(&g_conn.lock);
  tf_http_set_transport(tf_test_net, NULL); /* loopback: the system's transport */
  tf__client_no_timer = 1;
  TfLbServer *s = tf_lb_start_keepalive(conn_handler, NULL);
  if (!s) {
    fprintf(stderr, "no stand-in\n");
    return 2;
  }
  char origin[64];
  snprintf(origin, sizeof origin, "http://127.0.0.1:%d", tf_lb_port(s));
  /* 1. four calls in a row on one endpoint set: one connection (37.8 item 3) */
  {
    TfEndpoints *e = tf__ep_new(origin, NULL);
    int news[4], ok = 0, told = 0;
    for (int i = 0; i < 4; ++i) {
      TfHttpResponse r;
      const int rc = conn_get(e, "/v1/config", &r);
      ok += !rc && r.status == 200;
      news[i] = rc ? -2 : r.conn_new;
      told += !rc && r.conn_new >= 0;
      if (!rc) tf_http_response_free(&r);
    }
    CHECK(ok == 4 && tf_lb_accepts(s) == 1, "1: four calls, %d answered, %d connections (want 4 and 1)", ok, tf_lb_accepts(s));
    /* libcurl says it always; WinHTTP through its status callback, which a system may not deliver (then neither) */
#ifdef _WIN32
    if (told)
#endif
      CHECK(news[0] == 1 && news[1] == 0 && news[2] == 0 && news[3] == 0, "1: new, then reused (conn_new %d %d %d %d)", news[0], news[1], news[2], news[3]);
    printf("  1: four calls on one connection (conn_new %d %d %d %d)\n", news[0], news[1], news[2], news[3]);
    /* 2. the server closed the idle connection: the next call is answered on the same host, on a new connection */
    tf_lb_drop_idle(s);
    tf__sleep_ms(200);
    TfHttpResponse r;
    TfEpOut out;
    TfHttpRequest q;
    memset(&q, 0, sizeof q);
    q.method = "GET";
    q.timeout_s = 30;
    TfEpReq er;
    memset(&er, 0, sizeof er);
    er.role = TF_EP_API;
    er.path = "/v1/config";
    const int rc = tf__ep_http(e, &er, &q, &r, &out);
    CHECK(!rc && r.status == 200 && out.asked == 1 && tf_lb_accepts(s) == 2,
          "2: after the server closed the idle connection: rc %d, status %d, hosts asked %d, connections %d (want 2)", rc, rc ? 0 : r.status, out.asked,
          tf_lb_accepts(s));
    if (!rc) tf_http_response_free(&r);
    /* 3. two calls at once: neither waits for the other's connection; the calls after them find an open one */
    g_conn.delay_ms = 300;
    ConnThread a = {e, -1, 0}, b = {e, -1, 0};
    TfThread ta, tb;
    const int sa = tf_thread_start(&ta, conn_thread, &a), sb = tf_thread_start(&tb, conn_thread, &b);
    if (!sa) tf_thread_join(ta);
    if (!sb) tf_thread_join(tb);
    g_conn.delay_ms = 0;
    const int before = tf_lb_accepts(s);
    for (int i = 0; i < 3; ++i)
      if (!conn_get(e, "/v1/config", &r)) tf_http_response_free(&r);
    CHECK(!sa && !sb && a.status == 200 && b.status == 200 && before <= 3 && tf_lb_accepts(s) == before,
          "3: two at once (%d, %d), connections %d then %d", a.status, b.status, before, tf_lb_accepts(s));
    tf__ep_free(e);
  }
  /* 4. the Client opens the connection as it starts: one GET /v1/health to the api host, nothing of the install with it,
   * the start does not wait for it, and the first call goes on it */
  {
    char w[1100];
    snprintf(w, sizeof w, "%s/preconnect", work);
    tf__ep_preconnect_on = 1;
    const int acc0 = tf_lb_accepts(s);
    g_conn.health = g_conn.other = g_conn.health_auth = 0;
    g_conn.health_delay_ms = 1500; /* the answer is held: the start must not wait for it */
    TfClientConfig o = tf__client_default_config();
    o.key = "qlk_v1_test_aaaaaaaaaaaaaaaaaaaaaa";
    o.app_id = "com.example.recite";
    o.storage_dir = w;
    o.api_url = origin;
    const double t0 = tf__now_s();
    TfClient *c = tf__client_open(&o);
    const double took = tf__now_s() - t0;
    for (int i = 0; i < 300 && g_conn.health == 0; ++i) tf__sleep_ms(10);
    CHECK(c && took < 1.0 && g_conn.health == 1 && g_conn.health_auth == 0, "4: the start took %.2f s, health requests %d, with a key or token %d", took,
          g_conn.health, g_conn.health_auth);
    tf__sleep_ms(1700); /* its answer came: the connection is idle in the Client's pool */
    const int acc1 = tf_lb_accepts(s);
    TfHttpResponse r;
    const int rc = c ? conn_get(tf__client_endpoints(c), "/v1/config", &r) : -1;
    /* the start's request opened at most one connection (WinHTTP may find one of an earlier session open: none), and the
     * first call opened none */
    CHECK(!rc && r.status == 200 && acc1 - acc0 <= 1 && tf_lb_accepts(s) == acc1 && (r.conn_new == 0 || r.conn_new == -1),
          "4: the first call went on the connection opened at the start (the start opened %d, the call %d; conn_new %d)", acc1 - acc0,
          tf_lb_accepts(s) - acc1, rc ? -2 : r.conn_new);
    if (!rc) tf_http_response_free(&r);
    if (c) tf__client_close(c);
    /* 5. the endpoint set (a Client's, at its end) that ends while its opening request waits does not wait for it (the
     * Client's own end also has its send point, which this single-threaded stand-in would hold) */
    g_conn.health_delay_ms = 4000;
    TfEndpoints *e5 = tf__ep_new(origin, NULL);
    tf__ep_preconnect(e5);
    tf__sleep_ms(300);
    const double t1 = tf__now_s();
    tf__ep_free(e5);
    const double close_s = tf__now_s() - t1;
    CHECK(close_s < 2.5, "5: the endpoint set ended %.2f s after its end (want under 2.5)", close_s);
    /* 6. a Client without a key opens nothing */
    g_conn.health_delay_ms = 0;
    tf__sleep_ms(4200); /* the stand-in answers the held request of 5 first */
    g_conn.health = 0;
    snprintf(w, sizeof w, "%s/preconnect_nokey", work);
    o.storage_dir = w;
    o.key = NULL;
    c = tf__client_open(&o);
    tf__sleep_ms(300);
    CHECK(c && g_conn.health == 0, "6: a Client without a key: %d health requests", g_conn.health);
    if (c) tf__client_close(c);
    tf__ep_preconnect_on = 0;
  }
  tf_lb_stop(s);
  return done("conn");
}

/* conn_bench: the 4.0.4 way against the 4.0.5 way on a real host, for the report (never in ctest) */
static int t_conn_bench(const char *origin, int calls, const char *which) {
  tf_http_set_transport(NULL, NULL); /* the system's transport, to that host: GET /v1/health only, no key */
  /* which: old (4.0.4), new (4.0.5) or both; one way per process gives each its own cold start (WinHTTP keeps a process's
   * connections across its sessions) */
  for (int mode = !strcmp(which, "new") ? 1 : 0; mode < (!strcmp(which, "old") ? 1 : 2); ++mode) {
    TfHttpPool *pool = mode ? tf__http_pool_new() : NULL;
    double sum = 0, first = 0;
    int news = 0, told = 0, ok = 0;
    char proto[12] = "";
    printf("%s:", mode ? "4.0.5 (kept)" : "4.0.4 (a connection per call)");
    for (int i = 0; i < calls; ++i) {
      char url[400];
      snprintf(url, sizeof url, "%s/v1/health", origin);
      TfHttpRequest q;
      memset(&q, 0, sizeof q);
      q.method = "GET";
      q.url = url;
      q.timeout_s = 30;
      q.head_ms = TF_EP_HEAD_MS;
      q.pool = pool;
      TfHttpResponse r;
      const double t0 = tf__now_s();
      const int rc = tf_http(&q, &r);
      const double ms = (tf__now_s() - t0) * 1000.0;
      if (!rc) {
        ok += r.status == 200;
        news += r.conn_new == 1;
        told += r.conn_new >= 0;
        snprintf(proto, sizeof proto, "%s", r.protocol);
        tf_http_response_free(&r);
      }
      if (i == 0) first = ms;
      sum += ms;
      printf(" %.0f", ms);
    }
    printf(" ms\n  answered %d/%d, new connections %d of %d told, first %.0f ms, mean of the rest %.0f ms, mean %.0f ms, %s\n", ok, calls, news, told,
           first, calls > 1 ? (sum - first) / (calls - 1) : 0.0, sum / calls, proto[0] ? proto : "-");
    tf__http_pool_free(pool);
  }
  return 0;
}
