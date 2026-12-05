/* SDK 4.0.5, SPLIT_40.md 35.10: the decide of 35.6 (src/tf/tf_split.c) replays vectors/split_40.json (test/data/sdk_4.0.0,
 * the contract's file at b8a4ee4, byte for byte): a decide from each case's `init`, its `events` in order, and the actions
 * after event i compared with the entry [i, actions] (no entry: none), then the process memory with `memory_after`. The
 * test fails when it reads fewer cases than the file holds, or fewer than 25.
 *
 *   tf40_tests split <folder with split_40.json> <work> */

/* a JSON value as compact text, the way the vectors' actions are compared (strings, whole numbers, lists) */
static void split_json_text(TfBuf *b, const TfJson *v) {
  if (!v) {
    tf_buf_puts(b, "null");
  } else if (v->type == TJ_STR) {
    tf_buf_json_str(b, v->str);
  } else if (v->type == TJ_NUM) {
    tf_buf_printf(b, "%lld", (long long)v->num);
  } else if (v->type == TJ_ARR) {
    tf_buf_puts(b, "[");
    for (int i = 0; i < v->n; ++i) {
      if (i) tf_buf_puts(b, ",");
      split_json_text(b, &v->kids[i]);
    }
    tf_buf_puts(b, "]");
  } else if (v->type == TJ_BOOL) {
    tf_buf_puts(b, v->boolean ? "true" : "false");
  } else {
    tf_buf_puts(b, "?");
  }
}
static void split_act_text(TfBuf *b, const TfSplitAct *a) {
  switch (a->type) {
  case TF_SA_START:
    tf_buf_printf(b, "[\"start\",\"%s\",\"%s\",%lld,%lld]", a->id, a->host, a->lo, a->end);
    break;
  case TF_SA_CUT:
    tf_buf_printf(b, "[\"cut\",\"%s\",%lld]", a->id, a->at);
    break;
  case TF_SA_RESUME:
    tf_buf_printf(b, "[\"resume\",%lld,%lld]", a->lo, a->end);
    break;
  case TF_SA_VERDICT:
    tf_buf_printf(b, "[\"verdict\",\"%s\",%lld]", a->what, a->n);
    break;
  case TF_SA_P:
    tf_buf_printf(b, "[\"p\",\"%s\"]", a->host);
    break;
  case TF_SA_COUNT:
    tf_buf_printf(b, "[\"count\",\"%s\",\"%s\",%lld]", a->what, a->host, a->n);
    break;
  case TF_SA_REFUSED:
    tf_buf_puts(b, "[\"refused\"]");
    break;
  case TF_SA_RESTART:
    tf_buf_puts(b, "[\"restart\"]");
    break;
  }
}
static int split_hosts(const TfJson *l, char (*out)[TF_EP_HOST]) {
  int n = 0;
  for (int i = 0; l && l->type == TJ_ARR && i < l->n && n < TF_EP_MAX; ++i)
    if (tf_json_str(&l->kids[i])) snprintf(out[n++], TF_EP_HOST, "%s", l->kids[i].str);
  return n;
}
static void split_mem_from(const TfJson *m, TfSplitMem *mem) {
  memset(mem, 0, sizeof *mem);
  const TfJson *w = tf_json_get(m, "winner"), *pb = tf_json_get(m, "phone_bound_until"), *bad = tf_json_get(m, "bad");
  for (int i = 0; w && w->type == TJ_OBJ && i < w->n && mem->n_winner < TF_SPLIT_MEM_CONN; ++i) {
    snprintf(mem->winner[mem->n_winner].conn, sizeof mem->winner[0].conn, "%s", w->kids[i].key);
    snprintf(mem->winner[mem->n_winner].host, TF_EP_HOST, "%s", w->kids[i].str ? w->kids[i].str : "");
    mem->n_winner++;
  }
  for (int i = 0; pb && pb->type == TJ_OBJ && i < pb->n && mem->n_pb < TF_SPLIT_MEM_CONN; ++i) {
    snprintf(mem->pb[mem->n_pb].conn, sizeof mem->pb[0].conn, "%s", pb->kids[i].key);
    mem->pb[mem->n_pb].until = (long long)pb->kids[i].num;
    mem->n_pb++;
  }
  for (int i = 0; bad && bad->type == TJ_ARR && i < bad->n && mem->n_bad < TF_SPLIT_MEM_BAD; ++i)
    snprintf(mem->bad[mem->n_bad++], TF_EP_HOST, "%s", bad->kids[i].str ? bad->kids[i].str : "");
}
/* the memory as the vectors write it: {"winner": {...}, "phone_bound_until": {...}, "bad": [...]}, keys in their order */
static void split_mem_text(TfBuf *b, const TfSplitMem *m) {
  tf_buf_puts(b, "{\"winner\":{");
  for (int i = 0; i < m->n_winner; ++i) tf_buf_printf(b, "%s\"%s\":\"%s\"", i ? "," : "", m->winner[i].conn, m->winner[i].host);
  tf_buf_puts(b, "},\"phone_bound_until\":{");
  for (int i = 0; i < m->n_pb; ++i) tf_buf_printf(b, "%s\"%s\":%lld", i ? "," : "", m->pb[i].conn, m->pb[i].until);
  tf_buf_puts(b, "},\"bad\":[");
  for (int i = 0; i < m->n_bad; ++i) tf_buf_printf(b, "%s\"%s\"", i ? "," : "", m->bad[i]);
  tf_buf_puts(b, "]}");
}
static void split_mem_json_text(TfBuf *b, const TfJson *m) {
  TfSplitMem x;
  split_mem_from(m, &x);
  split_mem_text(b, &x);
}

/* replays one vectors file's cases; the cases read */
static int split_replay(const TfJson *doc, int *bad_cases) {
  const TfJson *cases = tf_json_get(doc, "cases");
  int n = 0;
  for (int c = 0; cases && cases->type == TJ_ARR && c < cases->n; ++c) {
    const TfJson *k = &cases->kids[c], *init = tf_json_get(k, "init");
    const char *name = tf_json_str(tf_json_get(k, "name"));
    char order[TF_EP_MAX][TF_EP_HOST], nh[TF_EP_MAX][TF_EP_HOST];
    const int no = split_hosts(tf_json_get(init, "order"), order), nn = split_hosts(tf_json_get(init, "no_helper"), nh);
    const TfJson *on = tf_json_get(init, "share_on");
    TfSplitMem mem;
    split_mem_from(tf_json_get(init, "memory"), &mem);
    TfSplit *d = tf__split_new((long long)tf_json_get(init, "size")->num, order, no, nh, nn, !on || on->type != TJ_BOOL || on->boolean, &mem,
                               tf_json_str(tf_json_get(init, "conn")));
    const TfJson *evs = tf_json_get(k, "events"), *want = tf_json_get(k, "actions");
    int bad = 0;
    for (int i = 0; d && evs && i < evs->n && !bad; ++i) {
      const TfJson *e = &evs->kids[i];
      const char *kind = tf_json_str(&e->kids[0]);
      TfSplitEv ev;
      memset(&ev, 0, sizeof ev);
      ev.t = (long long)e->kids[1].num;
      if (!strcmp(kind, "main")) {
        ev.kind = TF_SE_MAIN;
        ev.id = e->kids[2].str;
        ev.host = e->kids[3].str;
        ev.lo = (long long)e->kids[4].num;
      } else if (!strcmp(kind, "req")) {
        ev.kind = TF_SE_REQ;
        ev.id = e->kids[2].str;
        ev.host = e->kids[3].str;
        ev.lo = (long long)e->kids[4].num;
        ev.end = (long long)e->kids[5].num;
      } else if (!strcmp(kind, "host_out")) {
        ev.kind = TF_SE_HOST_OUT;
        ev.host = e->kids[2].str;
        ev.why = e->kids[3].str;
      } else if (!strcmp(kind, "status")) {
        ev.kind = TF_SE_STATUS;
        ev.id = e->kids[2].str;
        ev.why = e->kids[3].str;
      } else if (!strcmp(kind, "bytes")) {
        ev.kind = TF_SE_BYTES;
        ev.id = e->kids[2].str;
        ev.n = (long long)e->kids[3].num;
      } else if (!strcmp(kind, "lane")) {
        ev.kind = TF_SE_LANE;
        ev.host = e->kids[2].str;
        ev.n = (long long)e->kids[3].num;
      } else if (!strcmp(kind, "end")) {
        ev.kind = TF_SE_END;
        ev.id = e->kids[2].str;
        ev.why = e->kids[3].str;
      } else if (!strcmp(kind, "tick")) {
        ev.kind = TF_SE_TICK;
      } else if (!strcmp(kind, "hash")) {
        ev.kind = TF_SE_HASH;
        ev.ok = e->kids[2].type == TJ_BOOL ? e->kids[2].boolean : e->kids[2].num != 0;
      }
      TfSplitAct acts[32];
      const int na = tf__split_event(d, &ev, acts, 32);
      TfBuf got, exp;
      tf_buf_init(&got);
      tf_buf_init(&exp);
      tf_buf_puts(&got, "[");
      for (int a = 0; a < na; ++a) {
        if (a) tf_buf_puts(&got, ",");
        split_act_text(&got, &acts[a]);
      }
      tf_buf_puts(&got, "]");
      const TfJson *w = NULL;
      for (int j = 0; want && j < want->n && !w; ++j)
        if ((long long)want->kids[j].kids[0].num == i) w = &want->kids[j].kids[1];
      if (w) split_json_text(&exp, w);
      else tf_buf_puts(&exp, "[]");
      if (strcmp(got.p ? got.p : "", exp.p ? exp.p : "")) {
        TfBuf et;
        tf_buf_init(&et);
        split_json_text(&et, e);
        CHECK(0, "split %s: event %d %s: got %s, want %s", name, i, et.p, got.p, exp.p);
        tf_buf_free(&et);
        bad = 1;
      }
      tf_buf_free(&got);
      tf_buf_free(&exp);
    }
    if (!bad) {
      TfBuf got, exp;
      tf_buf_init(&got);
      tf_buf_init(&exp);
      split_mem_text(&got, &mem);
      split_mem_json_text(&exp, tf_json_get(k, "memory_after"));
      CHECK(!strcmp(got.p, exp.p), "split %s: memory after %s, want %s", name, got.p, exp.p);
      bad = strcmp(got.p, exp.p) != 0;
      tf_buf_free(&got);
      tf_buf_free(&exp);
    }
    CHECK(d != NULL, "split %s: no decide", name);
    *bad_cases += bad;
    tf__split_free(d);
    n++;
  }
  return n;
}

static int t_split(const char *vec, const char *work) {
  (void)work;
  TfJson *doc = load_json(vec, "split_40.json");
  if (!doc) return 2;
  const TfJson *cases = tf_json_get(doc, "cases");
  /* 35.4: the constants are the file's */
  const TfJson *k = tf_json_get(doc, "constants");
  CHECK(k && (long long)tf_json_get(k, "TICK_MS")->num == tf__split_c.tick_ms && (long long)tf_json_get(k, "WARMUP_MS")->num == tf__split_c.warmup_ms &&
            (long long)tf_json_get(k, "WINDOW_MS")->num == tf__split_c.window_ms && (long long)tf_json_get(k, "ETA_MIN_MS")->num == tf__split_c.eta_min_ms &&
            (long long)tf_json_get(k, "LEFT_MIN")->num == tf__split_c.left_min && (long long)tf_json_get(k, "STALL_MS")->num == tf__split_c.stall_ms &&
            (long long)tf_json_get(k, "FLOOR_BPS")->num == tf__split_c.floor_bps &&
            (long long)tf_json_get(k, "GAIN_MIN_X100")->num == tf__split_c.gain_min_x100 &&
            (long long)tf_json_get(k, "STEAL_MIN")->num == tf__split_c.steal_min &&
            (long long)tf_json_get(k, "STEAL_ETA_MIN_MS")->num == tf__split_c.steal_eta_min_ms &&
            (long long)tf_json_get(k, "MAX_STEALS")->num == tf__split_c.max_steals && (long long)tf_json_get(k, "MAX_HOSTS")->num == tf__split_c.max_hosts &&
            (long long)tf_json_get(k, "MAX_HOST_CHANGES")->num == tf__split_c.max_host_changes &&
            (long long)tf_json_get(k, "ALIGN")->num == tf__split_c.align && (long long)tf_json_get(k, "PHONE_BOUND_MS")->num == tf__split_c.phone_bound_ms,
        "35.4: the constants are the vectors'");
  const TfJson *gb = tf_json_get(doc, "gain_buckets_x100");
  CHECK(gb && gb->n == 5 && tf__split_gain_bucket(109) == 0 && tf__split_gain_bucket(110) == 1 && tf__split_gain_bucket(400) == 5, "the gain buckets");
  int bad = 0;
  const int n = split_replay(doc, &bad);
  CHECK(cases && n == cases->n && n >= 25, "split_40.json: %d cases read of %d (at least 25)", n, cases ? cases->n : 0);
  printf("  split_40.json: %d cases replayed, %d differ\n", n, bad);
  tf_json_free(doc);
  /* 35.2: the switch. share 0 to 100, anything else 0; no_helper allow-listed, lower case, each once */
  {
    static const struct {
      const char *json;
      int share, n;
      const char *first;
    } sw[] = {
        {"{\"share\":25,\"no_helper\":[\"cdn3.quranlab.ai\",\"CDN-G.tajweedformer.com\",\"evil.example.com\",\"cdn3.quranlab.ai\",7]}", 25, 2, "cdn3.quranlab.ai"},
        {"{\"share\":100}", 100, 0, NULL},
        {"{\"share\":0}", 0, 0, NULL},
        {"{\"share\":101,\"no_helper\":[\"cdn-g.tajweedformer.com\"]}", 0, 1, "cdn-g.tajweedformer.com"},
        {"{\"share\":-1}", 0, 0, NULL},
        {"{\"share\":12.5}", 0, 0, NULL},
        {"{\"share\":\"25\"}", 0, 0, NULL},
        {"{\"share\":true}", 0, 0, NULL},
        {"[25]", 0, 0, NULL},
        {"25", 0, 0, NULL},
        {"{\"no_helper\":\"cdn3.quranlab.ai\"}", 0, 0, NULL},
    };
    for (size_t i = 0; i < sizeof sw / sizeof sw[0]; ++i) {
      TfJson *j = tf_json_parse(sw[i].json, strlen(sw[i].json), NULL);
      TfSplitSwitch s;
      tf__split_switch_parse(j, &s);
      CHECK(s.share == sw[i].share && s.n_no_helper == sw[i].n && (!sw[i].first || !strcmp(s.no_helper[0], sw[i].first)),
            "35.2 switch %s: share %d, %d hosts", sw[i].json, s.share, s.n_no_helper);
      if (i == 0) CHECK(s.n_no_helper == 2 && !strcmp(s.no_helper[1], "cdn-g.tajweedformer.com"), "35.2: lower case");
      tf_json_free(j);
    }
    TfSplitSwitch none;
    tf__split_switch_parse(NULL, &none);
    CHECK(none.share == 0 && none.n_no_helper == 0, "35.2: no switch is share 0");
  }
  /* 35.2: the daily draw, SHA-256(seed, day)[0] < share * 256 / 100 (first bytes 49, 184, 125: Python's hashlib) */
  {
    uint8_t z[16], c[16], f[16];
    for (int i = 0; i < 16; ++i) {
      z[i] = 0;
      c[i] = (uint8_t)i;
      f[i] = 0xff;
    }
    static const int shares[] = {0, 1, 10, 25, 50, 99, 100};
    static const int want[3][7] = {{0, 0, 0, 1, 1, 1, 1}, {0, 0, 0, 0, 0, 1, 1}, {0, 0, 0, 0, 1, 1, 1}};
    const uint8_t *seeds[3] = {z, c, f};
    static const char *const days[3] = {"2026-11-23", "2026-11-24", "2027-01-01"};
    for (int k = 0; k < 3; ++k)
      for (int i = 0; i < 7; ++i)
        CHECK(tf__split_in_share(shares[i], seeds[k], days[k]) == want[k][i], "35.2 draw: seed %d, %s, share %d", k, days[k], shares[i]);
  }
  /* 34.4: steering_40.json `hedge` (7 cases): the second request at HEDGE_S when the first has no status, and the first
   * status that decides, replayed through the state machine the downloader runs (the statuses fed in time order) */
  {
    TfJson *st = load_json(vec, "steering_40.json");
    const TfJson *hg = tf_json_get(st, "hedge"), *hc = tf_json_get(hg, "cases");
    const double hs = tf_json_get(hg, "hedge_s") ? tf_json_get(hg, "hedge_s")->num : 0;
    CHECK(hs * 1000.0 == tf__hedge_ms, "34.4: HEDGE_S %.1f s, the SDK's %d ms", hs, tf__hedge_ms);
    int nh = 0;
    for (int i = 0; hc && i < hc->n; ++i, ++nh) {
      const TfJson *c = &hc->kids[i], *f = tf_json_get(c, "first"), *se = tf_json_get(c, "second");
      static const char *const cls[4] = {"taken", "refused", "slow_down", "unreachable"};
      double at[2] = {-1, -1};
      int k[2] = {3, 3};
      for (int side = 0; side < 2; ++side) {
        const TfJson *a = side ? se : f;
        if (!a || a->type != TJ_ARR) continue;
        at[side] = a->kids[0].num + (side ? hs : 0);
        for (int j = 0; j < 4; ++j)
          if (!strcmp(a->kids[1].str, cls[j])) k[side] = j;
      }
      TfHedgeState h;
      tf__hedge_init(&h);
      const int second_sent = !(at[0] >= 0 && at[0] < hs);
      if (!second_sent) at[1] = -1;
      double when = -1;
      for (int n = 0; n < 2; ++n) { /* in time order */
        int side = -1;
        for (int j = 0; j < 2; ++j)
          if (at[j] >= 0 && (side < 0 || at[j] < at[side])) side = j;
        if (side < 0) break;
        if (tf__hedge_status(&h, side, k[side])) when = at[side];
        if (h.decided < 0) when = at[side];
        at[side] = -1;
      }
      const char *by = tf_json_str(tf_json_get(c, "decided_by")), *out = tf_json_str(tf_json_get(c, "outcome"));
      const TfJson *sent = tf_json_get(c, "second_sent_at"), *wat = tf_json_get(c, "at");
      const int by_ok = by ? (h.decided == (strcmp(by, "first") ? 1 : 0)) : h.decided < 0;
      CHECK(by_ok && !strcmp(out, cls[h.decided >= 0 ? h.outcome : 3]) && (sent->type == TJ_NULL) == !second_sent && fabs(when - wat->num) < 1e-9,
            "34.4 hedge %s: decided by %d, outcome %s, at %.1f", tf_json_str(tf_json_get(c, "name")), h.decided, cls[h.decided >= 0 ? h.outcome : 3], when);
    }
    CHECK(hc && nh == hc->n && nh >= 7, "34.4: %d hedge cases of %d", nh, hc ? hc->n : 0);
    tf_json_free(st);
  }
  return done("split");
}

/* ------------------------------------------------------------------ 35.11 on the real HTTP code */
/* tf40_tests split_net <work>, run by test/split_standin.py with the contract's tools/throttle_server.py serving two models
 * hosts on 127.0.0.1 (TF_SPLIT_A, TF_SPLIT_B: their ports; TF_SPLIT_FILE, TF_SPLIT_SIZE, TF_SPLIT_SHA: the file). The
 * built-in models hosts cdn.quranlab.ai and cdn-b.tajweedformer.com are reached at the two; the other two refuse. */
static char g_sn_a[64], g_sn_b[64], g_sn_none[64];
static const char *split_net_origin(const char *host) {
  if (!strcmp(host, "cdn.quranlab.ai")) return g_sn_a;
  if (!strcmp(host, "cdn-b.tajweedformer.com")) return g_sn_b;
  return g_sn_none;
}
/* POST /_ctl to the stand-in */
static void split_ctl(const char *json) {
  char url[96];
  snprintf(url, sizeof url, "%s/_ctl", g_sn_a);
  const char *hdr[] = {"content-type: application/json", NULL};
  TfHttpRequest q;
  memset(&q, 0, sizeof q);
  q.method = "POST";
  q.url = url;
  q.headers = hdr;
  q.body = json;
  q.body_n = strlen(json);
  q.timeout_s = 10;
  TfHttpResponse r;
  if (!tf_http(&q, &r)) tf_http_response_free(&r);
}
/* the requests a host of the stand-in saw that asked a Range, and the first one's Range */
static int split_log_ranges(const char *origin, char first[64]) {
  char url[96];
  snprintf(url, sizeof url, "%s/_log", origin);
  TfHttpRequest q;
  memset(&q, 0, sizeof q);
  q.method = "GET";
  q.url = url;
  q.timeout_s = 10;
  TfHttpResponse r;
  first[0] = 0;
  if (tf_http(&q, &r)) return -1;
  TfJson *j = tf_json_parse(r.body, r.body_n, NULL);
  int n = 0;
  const TfJson *l = j && j->type == TJ_ARR ? j : tf_json_get(j, "log");
  for (int i = 0; l && l->type == TJ_ARR && i < l->n; ++i) {
    const char *rg = tf_json_str(tf_json_get(&l->kids[i], "range"));
    const char *path = tf_json_str(tf_json_get(&l->kids[i], "path"));
    if (!rg || !*rg || !path || !strstr(path, "/models/")) continue;
    if (!n) snprintf(first, 64, "%s", rg);
    n++;
  }
  tf_json_free(j);
  tf_http_response_free(&r);
  return n;
}
static volatile int g_sn_cancel;
static void split_cancel_later(void *arg) {
  tf__sleep_ms(*(int *)arg);
  tf__http_cancel(&g_sn_cancel);
}
static int t_split_net(const char *work) {
#ifndef _WIN32
  unsetenv("http_proxy");
  unsetenv("HTTP_PROXY");
  unsetenv("all_proxy");
  unsetenv("ALL_PROXY");
#endif
  const char *pa = getenv("TF_SPLIT_A"), *pb = getenv("TF_SPLIT_B"), *file = getenv("TF_SPLIT_FILE"), *sha = getenv("TF_SPLIT_SHA"),
             *sz = getenv("TF_SPLIT_SIZE");
  if (!pa || !pb || !file || !sha || !sz) {
    fprintf(stderr, "split_net runs under test/split_standin.py\n");
    return 2;
  }
  const long long size = atoll(sz);
  snprintf(g_sn_a, sizeof g_sn_a, "http://127.0.0.1:%s", pa);
  snprintf(g_sn_b, sizeof g_sn_b, "http://127.0.0.1:%s", pb);
  snprintf(g_sn_none, sizeof g_sn_none, "http://127.0.0.1:%d", tf_lb_closed_port());
  tf_http_set_transport(tf_test_net, NULL);
  tf__ep_test_origin = split_net_origin;
  TfSplitSwitch sw;
  memset(&sw, 0, sizeof sw);
  sw.share = 100;
  tf__split_test_switch = &sw;
  tf__split_test_in_share = 1;
  char to[1200], p_host[TF_EP_HOST], rg[64];
  const char *path = "/models/split/";
  /* 1. 35.11 item 2: the first host at 200 kB/s, the second unlimited: B's range after A's warm-up and window, a
   * server-bound verdict, the file within the second host's time plus 15 s, its SHA-256 right, P the second host */
  {
    tf__split_mem_reset();
    split_ctl("{\"reset_log\":true}");
    split_ctl("{\"host\":\"a\",\"rate\":200000,\"ttfb_ms\":0,\"corrupt\":[]}");
    split_ctl("{\"host\":\"b\",\"rate\":0,\"ttfb_ms\":0,\"corrupt\":[]}");
    snprintf(to, sizeof to, "%s/net1.bin", work);
    TfEndpoints *e = tf__ep_new(NULL, NULL);
    const double t0 = tf__now_s();
    const int rc = tf__download_file_test(e, path, file, size, sha, to);
    const double took = tf__now_s() - t0;
    tf__ep_preferred(e, TF_EP_MODELS, p_host);
    const int nb = split_log_ranges(g_sn_b, rg);
    TfSplitMem m;
    tf__split_mem_get(&m);
    CHECK(rc == 0 && took < 20.0 && nb >= 1 && !strcmp(p_host, "cdn-b.tajweedformer.com") && m.n_winner == 1 && !strcmp(m.winner[0].host, "cdn-b.tajweedformer.com"),
          "split_net 1: rc %d (%s), %.1f s, %d ranges on B (first %s), P %s, winner %s", rc, tf_last_error() ? tf_last_error() : "", took, nb, rg,
          p_host, m.n_winner ? m.winner[0].host : "-");
    printf("  1: throttled A (200 kB/s), unlimited B: %.1f s (one host alone: %.0f s), %d ranges on B (first %s), P %s\n", took, size / 200000.0, nb, rg,
           p_host);
    tf__ep_free(e);
  }
  /* 2. 35.11 item 4: B corrupts a byte of its range: the file is put right from the other host, B marked bad */
  {
    tf__split_mem_reset();
    char ctl[200];
    snprintf(ctl, sizeof ctl, "{\"host\":\"b\",\"rate\":0,\"corrupt\":[[%lld,%lld]]}", size - 1000, size - 999);
    split_ctl(ctl);
    /* A at 200 kB/s for 15 s, then unlimited: the file that starts again from byte 0 without B comes at once */
    split_ctl("{\"host\":\"a\",\"rate\":[200000,200000,200000,200000,200000,200000,200000,200000,200000,200000,200000,200000,200000,200000,200000,0]}");
    split_ctl("{\"time_zero\":true}");
    snprintf(to, sizeof to, "%s/net2.bin", work);
    TfEndpoints *e = tf__ep_new(NULL, NULL);
    const int rc = tf__download_file_test(e, path, file, size, sha, to);
    TfSplitMem m;
    tf__split_mem_get(&m);
    int b_bad = 0;
    for (int i = 0; i < m.n_bad; ++i) b_bad |= !strcmp(m.bad[i], "cdn-b.tajweedformer.com");
    CHECK(rc == 0 && b_bad, "split_net 2: a corrupted range on B: rc %d (%s), B bad %d", rc, tf_last_error() ? tf_last_error() : "", b_bad);
    tf__ep_free(e);
    split_ctl("{\"host\":\"b\",\"corrupt\":[]}");
  }
  /* 3. 34.4: the first host answers after 3 s: a second request to the next host at 1.5 s, taken; the file from it (no
   * split: the switch's share is 0) */
  {
    tf__split_mem_reset();
    sw.share = 0;
    tf__split_test_in_share = 0;
    split_ctl("{\"reset_log\":true}");
    split_ctl("{\"host\":\"a\",\"rate\":0,\"ttfb_ms\":3000}");
    split_ctl("{\"host\":\"b\",\"rate\":0,\"ttfb_ms\":0}");
    snprintf(to, sizeof to, "%s/net3.bin", work);
    TfEndpoints *e = tf__ep_new(NULL, NULL);
    const double t0 = tf__now_s();
    const int rc = tf__download_file_test(e, path, file, size, sha, to);
    const double took = tf__now_s() - t0;
    tf__ep_preferred(e, TF_EP_MODELS, p_host);
    /* P the second host proves its status decided; the time is the transport's to cancel the first (Windows and libcurl
     * at once, 1.7 s here; wine's WinHTTP only when the first answers, at 3 s) */
    CHECK(rc == 0 && took < 3.5 && !strcmp(p_host, "cdn-b.tajweedformer.com"), "split_net 3: the hedge: rc %d, %.1f s, P %s", rc, took, p_host);
    printf("  3: the first host silent for 3 s: the second request at 1.5 s, done in %.1f s, P %s\n", took, p_host);
    tf__ep_free(e);
    split_ctl("{\"host\":\"a\",\"ttfb_ms\":0}");
  }
  /* 4. 35.8, 35.11 item 6: a download that ends with two ranges partial keeps its written ranges, and the next call resumes
   * each missing range and finishes the file */
  {
    tf__split_mem_reset();
    sw.share = 100;
    tf__split_test_in_share = 1;
    split_ctl("{\"host\":\"a\",\"rate\":200000}");
    split_ctl("{\"host\":\"b\",\"rate\":400000}");
    snprintf(to, sizeof to, "%s/net4.bin", work);
    TfEndpoints *e = tf__ep_new(NULL, NULL);
    g_sn_cancel = 0;
    tf__download_test_cancel = &g_sn_cancel;
    int after = 8000;
    TfThread th;
    const int started = !tf_thread_start(&th, split_cancel_later, &after);
    const int rc1 = tf__download_file_test(e, path, file, size, sha, to);
    if (started) tf_thread_join(th);
    tf__download_test_cancel = NULL;
    char mp[1300];
    snprintf(mp, sizeof mp, "%s.part.ranges", to);
    const int kept = tf_file_exists(mp);
    split_ctl("{\"host\":\"a\",\"rate\":0}");
    split_ctl("{\"host\":\"b\",\"rate\":0}");
    split_ctl("{\"reset_log\":true}");
    const int rc2 = tf__download_file_test(e, path, file, size, sha, to);
    const int na = split_log_ranges(g_sn_a, rg), nb = split_log_ranges(g_sn_b, rg);
    CHECK(rc1 != 0 && kept && rc2 == 0 && !tf_file_exists(mp) && na + nb >= 1,
          "split_net 4: cancelled %d, ranges kept %d, resumed %d (%s), %d Range requests", rc1, kept, rc2, tf_last_error() ? tf_last_error() : "", na + nb);
    tf__ep_free(e);
  }
  tf__split_test_switch = NULL;
  tf__ep_test_origin = NULL;
  return done("split_net");
}
