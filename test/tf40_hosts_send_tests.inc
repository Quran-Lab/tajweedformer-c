/* SDK 4.0.5, STEERING_40.md 34.9.6: steering_40.json `hosts_send` (8 cases) replayed against this library's telemetry
 * store, and its `telemetry` bodies (36: 34.6's, 34.9's and 34.9.7's) through the server's check.
 *
 *   tf40_tests hosts_send <folder with steering_40.json> <work>
 *
 * A case is one install's steps: counts on a host, a download's end (the send after a download, 34.9.2), an ordinary send
 * point, midnight, a restart between a seal and its send, telemetry turned off by the signed config. The stand-in API
 * answers each POST /v1/events as the step says (202; 503; lost: counted by the server, no answer; none: not sent). The
 * bodies the SDK sealed, each once by its report id in the order it first went out, are compared with the case's `sealed`
 * (their hosts: every field, a key of fail or proto left out read as 0). */

typedef struct {
  TfMutex lock;
  char *bodies[64];
  int n;
  char answers[16][16];
  int na, at;
} HsFake;
static HsFake g_hs;
static int hs_fake(const TfHttpRequest *q, TfHttpResponse *r, void *user) {
  (void)user;
  const char *path = strstr(q->url, "://");
  path = path ? strchr(path + 3, '/') : NULL;
  if (!path) return tf__fail(TF__ERR_NETWORK, "no path");
  const char *body = "{}";
  int status = 200;
  if (!strcmp(path, "/v1/attest")) {
    body = "{\"token\":\"t0k3n\",\"expires_in\":86400}";
  } else if (!strcmp(path, "/v1/events")) {
    tf_mutex_lock(&g_hs.lock);
    const char *a = g_hs.at < g_hs.na ? g_hs.answers[g_hs.at++] : "202";
    const int sent = strcmp(a, "none") && strcmp(a, "not sent");
    if (sent && g_hs.n < 64) {
      g_hs.bodies[g_hs.n] = (char *)malloc(q->body_n + 1);
      if (g_hs.bodies[g_hs.n]) {
        memcpy(g_hs.bodies[g_hs.n], q->body, q->body_n);
        g_hs.bodies[g_hs.n][q->body_n] = 0;
        g_hs.n++;
      }
    }
    tf_mutex_unlock(&g_hs.lock);
    if (!sent || !strcmp(a, "lost")) return tf__fail(TF__ERR_NETWORK, "no answer");
    status = atoi(a);
    body = status == 202 ? "{\"ok\":true}" : "{\"error\":\"storage_unavailable\"}";
  } else if (!strcmp(path, "/v1/issues")) {
    status = 202;
  } else {
    return tf__fail(TF__ERR_NETWORK, "the stand-in answers telemetry only");
  }
  r->status = status;
  r->body_n = strlen(body);
  r->body = (char *)malloc(r->body_n + 1);
  if (r->body) memcpy(r->body, body, r->body_n + 1);
  return 0;
}
static void hs_answers(const TfJson *step) {
  tf_mutex_lock(&g_hs.lock);
  g_hs.na = g_hs.at = 0;
  const TfJson *a = tf_json_get(step, "answers");
  for (int i = 0; a && a->type == TJ_ARR && i < a->n && i < 16; ++i) {
    if (a->kids[i].type == TJ_NUM) snprintf(g_hs.answers[g_hs.na++], 16, "%d", (int)a->kids[i].num);
    else if (tf_json_str(&a->kids[i])) snprintf(g_hs.answers[g_hs.na++], 16, "%s", a->kids[i].str);
  }
  tf_mutex_unlock(&g_hs.lock);
}
static long long hs_epoch(const char *day, int sec) {
  return (long long)tf__day_num(day) * 86400 + sec;
}
/* one host entry against the expected one; a fail or proto key left out is 0 */
static int hs_entry_same(const TfJson *got, const TfJson *want, char *why, size_t n) {
  static const char *const scal[] = {"role", "host"};
  for (int i = 0; i < 2; ++i)
    if (strcmp(S(got, scal[i]), S(want, scal[i]))) return snprintf(why, n, "%s", scal[i]), 0;
  static const char *const nums[] = {"files", "bytes", "requests", "unreachable", "hedged", "slow_switches", "day_first"};
  for (int i = 0; i < 7; ++i) {
    const TfJson *g = tf_json_get(got, nums[i]), *w = tf_json_get(want, nums[i]);
    if (!g || !w || g->num != w->num) return snprintf(why, n, "%s %g, want %g", nums[i], g ? g->num : -1, w ? w->num : -1), 0;
  }
  static const char *const lists[] = {"ttfb_ms", "kbps"};
  for (int i = 0; i < 2; ++i) {
    const TfJson *g = tf_json_get(got, lists[i]), *w = tf_json_get(want, lists[i]);
    if (!g || !w || g->n != w->n) return snprintf(why, n, "%s", lists[i]), 0;
    for (int k = 0; k < g->n; ++k)
      if (g->kids[k].num != w->kids[k].num) return snprintf(why, n, "%s[%d]", lists[i], k), 0;
  }
  static const char *const objs[] = {"fail", "proto"};
  for (int i = 0; i < 2; ++i) {
    const TfJson *g = tf_json_get(got, objs[i]), *w = tf_json_get(want, objs[i]);
    if (!g || g->type != TJ_OBJ) return snprintf(why, n, "%s missing", objs[i]), 0;
    for (int pass = 0; pass < 2; ++pass) {
      const TfJson *a = pass ? w : g, *b = pass ? g : w;
      for (int k = 0; a && k < a->n; ++k) {
        const TfJson *o = tf_json_get(b, a->kids[k].key);
        if ((o ? o->num : 0) != a->kids[k].num) return snprintf(why, n, "%s.%s", objs[i], a->kids[k].key), 0;
      }
    }
  }
  return 1;
}

static int t_hosts_send(const char *vec, const char *work) {
  TfJson *v = load_json(vec, "steering_40.json");
  if (!v) return 2;
  tf_mutex_init(&g_hs.lock);
  /* the server's check of `hosts` (34.6, 34.9.1, 34.9.7): taken where the vectors are taken */
  const TfJson *tel = tf_json_get(v, "telemetry"), *tc = tf_json_get(tel, "cases");
  int ok = 0;
  for (int i = 0; tc && i < tc->n; ++i) {
    const TfJson *k = &tc->kids[i];
    const int accepted = tf_json_get(k, "accepted")->boolean, got = tf__hosts_problem(tf_json_get(k, "hosts")) == NULL;
    CHECK(got == accepted, "telemetry '%s': %s, want %s (%s)", S(k, "name"), got ? "taken" : "refused", accepted ? "taken" : "refused",
          tf__hosts_problem(tf_json_get(k, "hosts")) ? tf__hosts_problem(tf_json_get(k, "hosts")) : "-");
    ok += got == accepted;
  }
  CHECK(tc && ok == tc->n && tc->n >= 36, "steering_40.json telemetry: %d of %d (at least 36)", ok, tc ? tc->n : 0);
  const TfJson *fk = tf_json_get(tel, "fail_keys"), *pk = tf_json_get(tel, "proto_keys");
  int keys_ok = fk && fk->n == TF_CLS_N && pk && pk->n == 3;
  for (int i = 0; keys_ok && i < TF_CLS_N; ++i) keys_ok = !strcmp(fk->kids[i].str, tf__cls_names[i]);
  CHECK(keys_ok, "34.9.1: the classes in the server's order");
  /* the wire body of 34.9.2 passes the check */
  const TfJson *hs = tf_json_get(v, "hosts_send");
  CHECK(tf__hosts_problem(tf_json_get(tf_json_get(hs, "wire_body"), "hosts")) == NULL, "34.9.2: the wire body's hosts pass");
  /* hosts_send */
  const TfJson *days = tf_json_get(hs, "days"), *cases = tf_json_get(hs, "cases");
  const int dl_max = (int)tf_json_get(hs, "dl_sends")->num;
  CHECK(dl_max == tf__dl_sends_max, "34.9.3 item 5: DL_SENDS %d, the SDK's %d", dl_max, tf__dl_sends_max);
  tf__client_no_timer = 1;
  tf__telemetry_hosts = 1;
  tf__telemetry_hosts49 = 1;
  int nc = 0;
  for (int ci = 0; cases && ci < cases->n; ++ci, ++nc) {
    const TfJson *cs = &cases->kids[ci], *steps = tf_json_get(cs, "steps");
    char w[1100];
    snprintf(w, sizeof w, "%s/case%d", work, ci);
    tf_mutex_lock(&g_hs.lock);
    for (int i = 0; i < g_hs.n; ++i) free(g_hs.bodies[i]);
    g_hs.n = g_hs.na = g_hs.at = 0;
    tf_mutex_unlock(&g_hs.lock);
    tf_http_set_transport(hs_fake, NULL);
    tf__now_override = hs_epoch(days->kids[0].str, 12 * 3600);
    TfClientConfig o = tf__client_default_config();
    o.key = "qlk_v1_test_aaaaaaaaaaaaaaaaaaaaaa";
    o.app_id = "com.example.recite";
    o.storage_dir = w;
    o.api_url = "https://api.quranlab.ai";
    TfClient *c = tf__client_open(&o);
    for (int si = 0; c && steps && si < steps->n; ++si) {
      const TfJson *st = &steps->kids[si];
      const char *d = S(st, "do");
      hs_answers(st);
      if (!strcmp(d, "count")) {
        tf__client_hosts_add_test(c, S(st, "host"), tf_json_get(st, "add"));
      } else if (!strcmp(d, "download_end")) {
        tf__client_download_end(c, 1);
      } else if (!strcmp(d, "send_point")) {
        tf__client_flush(c, 1);
      } else if (!strcmp(d, "midnight")) {
        tf__now_override = hs_epoch(days->kids[1].str, 1);
      } else if (!strcmp(d, "restart")) {
        tf__client_test_kill = 1;
        tf__client_close(c);
        tf__client_test_kill = 0;
        c = tf__client_open(&o);
        hs_answers(st);
        if (c) tf__client_flush(c, 1); /* the launch: a send point */
      } else if (!strcmp(d, "analytics_off")) {
        tf__client_test_config(c, "{\"flags\":{\"analytics\":false}}");
      }
    }
    /* the sealed bodies, each once, in the order they first went out; those that carry hosts */
    const TfJson *want = tf_json_get(cs, "sealed");
    char ids[64][33];
    int nid = 0, bad = 0;
    char why[200] = "";
    tf_mutex_lock(&g_hs.lock);
    for (int i = 0; i < g_hs.n && !bad; ++i) {
      TfJson *b = tf_json_parse(g_hs.bodies[i], strlen(g_hs.bodies[i]), NULL);
      const char *rid = tf_json_str(tf_json_get(b, "report_id"));
      const TfJson *bh = tf_json_get(b, "hosts");
      int seen = 0;
      for (int k = 0; rid && k < nid && !seen; ++k) seen = !strcmp(ids[k], rid);
      if (rid && !seen && bh && nid < 64) {
        snprintf(ids[nid], 33, "%s", rid);
        const TfJson *wk = want && nid < want->n ? &want->kids[nid] : NULL;
        const TfJson *wh = tf_json_get(wk, "hosts");
        if (!wk || strcmp(S(b, "day"), S(wk, "day")) || !wh || wh->n != bh->n) {
          snprintf(why, sizeof why, "body %d: day %s (want %s), %d hosts (want %d)", nid, S(b, "day"), wk ? S(wk, "day") : "-", bh->n, wh ? wh->n : -1);
          bad = 1;
        }
        for (int h = 0; !bad && h < bh->n; ++h)
          if (!hs_entry_same(&bh->kids[h], &wh->kids[h], why, sizeof why)) {
            char tmp[200];
            snprintf(tmp, sizeof tmp, "body %d host %d: %s", nid, h, why);
            snprintf(why, sizeof why, "%s", tmp);
            bad = 1;
          }
        if (!bad && tf__hosts_problem(bh)) snprintf(why, sizeof why, "body %d: %s", nid, tf__hosts_problem(bh)), bad = 1;
        nid++;
      }
      tf_json_free(b);
    }
    tf_mutex_unlock(&g_hs.lock);
    if (!bad && want && nid != want->n) snprintf(why, sizeof why, "%d bodies sealed, want %d", nid, want->n), bad = 1;
    CHECK(!bad, "hosts_send '%s': %s", S(cs, "name"), why);
    if (c) {
      tf__client_test_kill = 1; /* nothing more goes out */
      tf__client_close(c);
      tf__client_test_kill = 0;
    }
  }
  CHECK(cases && nc == cases->n && nc >= 8, "hosts_send: %d cases of %d (at least 8)", nc, cases ? cases->n : 0);
  tf__now_override = 0;
  tf_http_set_transport(tf_test_net, NULL);
  tf_json_free(v);
  return done("hosts_send");
}
