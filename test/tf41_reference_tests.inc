/* 4.1.0, contract REFERENCE_FULL.md section 43: the reference pack (tf40_tests reference, reference_pack).
 *
 *   reference       the stand-in's /reference/ route serves the packs make_flow40.py --contexts made from the vector
 *                   table (test/data/sdk_4.0.0/reference_vectors/table.zfx, the contract's file at bee56c8, byte for
 *                   byte): 43.3's checks of the config's object, 43.4.2's fetch (no key or token, a 404 asks the next
 *                   host, a cut transfer is resumed with Range, the bytes checked, the table written, every other pack
 *                   deleted, no request when it is here, kept by tf_client_remove_models), 43.4.1's pack in force,
 *                   43.7's errors and causes, and 43.8 items 1 to 5 on the table's 12 vector ayahs
 *   reference_pack  43.8 items 1 to 3 and 6 on the whole pack (TF_REFERENCE_PACK, a file already on disk: the test makes
 *                   no request): every vector file, index.json's names, and all 6,236 records against all_ayahs */

static int ref_requests, ref_keyed, ref_404_first, ref_cut_once, ref_ranged;
/* the first request answered after ref_slow_ms (a cancel ends it), every later one 503 */
static int ref_slow_ms, ref_fail_later;
static int ref_short; /* a 200 whose body is 10 bytes short of the pack (its length says so) */
static int ref_hedge_404; /* every request after the first is a fast API-shaped 404 */
static int ref_nolen_once; /* the first request a 200 with no Content-Length and half the pack's length of other bytes */
static int ref_nolen_reset; /* and that answer then cut (a reset): the bytes it brought are still no file's */
static char ref_urls[8][200];
static void ref_counts_reset(void) {
  ref_requests = ref_keyed = ref_404_first = ref_cut_once = ref_ranged = 0;
  ref_slow_ms = ref_fail_later = ref_short = ref_hedge_404 = ref_nolen_once = ref_nolen_reset = 0;
  memset(ref_urls, 0, sizeof ref_urls);
}
/* the models hosts' /reference/<riwaya>/<sha256>/expected_tj3.zfx.gz: the fixture's served bytes for that SHA-256 */
static int ref_route(const TfHttpRequest *q, TfHttpResponse *r) {
  tf_mutex_lock(&g_f_lock);
  const int k = ref_requests++;
  ref_keyed += has_header(q, "x-qlab-key") || has_header(q, "authorization");
  if (k < 8) snprintf(ref_urls[k], sizeof ref_urls[0], "%s", q->url);
  ref_ranged += q->range_from > 0;
  const int not_here = ref_404_first && k == 0;
  const int cut = !not_here && ref_cut_once;
  if (cut) ref_cut_once = 0;
  const int slow = k == 0 ? ref_slow_ms : 0, refuse = k > 0 && ref_fail_later;
  tf_mutex_unlock(&g_f_lock);
  for (int waited = 0; waited < slow; waited += 10) {
    if (q->cancel && __atomic_load_n(q->cancel, __ATOMIC_SEQ_CST)) return tf__fail(TF__ERR_NETWORK, "cancelled");
    tf__sleep_ms(10);
  }
  if (refuse) {
    answer(r, 503, "{\"error\":\"unavailable\"}");
    return 0;
  }
  if (k > 0 && ref_hedge_404) {
    answer(r, 404, "{\"error\":\"not_found\"}"); /* a standby without the pack */
    if (q->accept) q->accept(q->bytes_user, r);      /* its status, as the transport hands every answer's head over */
    return 0;
  }
  if (not_here) {
    answer(r, 404, "{\"error\":\"not_found\"}"); /* a standby without the pack yet: an API-shaped 404 */
    return 0;
  }
  const char *p = strstr(q->url, "/reference/hafs/");
  char sha[65] = "";
  if (p && strlen(p) == 16 + 64 + 20 && !strcmp(p + 16 + 64, "/expected_tj3.zfx.gz")) memcpy(sha, p + 16, 64);
  const char *hx = S(tf_json_get(g_f.fx, "ref_packs"), sha);
  if (!*hx || !q->download_file) {
    answer(r, 404, "{}");
    return 0;
  }
  uint8_t *data = NULL;
  const size_t n = unhex(hx, &data);
  if (k == 0 && ref_nolen_once) {
    /* a captive portal's page, say: no length declared, half the pack's length, none of its bytes */
    r->status = 200;
    r->content_length = -1;
    r->range_start = r->range_total = -1;
    if (q->accept && !q->accept(q->bytes_user, r)) {
      free(data);
      return tf__fail(TF__ERR_NETWORK, "refused");
    }
    if (q->on_head) q->on_head(q->bytes_user, r);
    const size_t junk = n / 2;
    uint8_t *z = (uint8_t *)malloc(junk);
    if (z) memset(z, 0x5a, junk);
    FILE *f = z ? fopen(q->download_file, "wb") : NULL;
    if (f) {
      fwrite(z, 1, junk, f);
      fclose(f);
    }
    if (z && q->on_data) q->on_data(q->bytes_user, z, junk);
    if (z && q->on_bytes) q->on_bytes(q->bytes_user, (long long)junk);
    free(z);
    free(data);
    return ref_nolen_reset ? tf__fail(TF__ERR_NETWORK, "connection reset (simulated)") : 0;
  }
  const long long from = q->range_from > 0 ? q->range_from : 0;
  size_t len = n - (size_t)from;
  if (cut) len /= 2;
  if (ref_short && len > 10) len -= 10;
  r->status = from > 0 ? 206 : 200;
  r->content_length = (long long)(n - (size_t)from) - (ref_short ? 10 : 0);
  r->range_start = r->range_total = -1;
  if (from > 0) r->range_start = from, r->range_total = (long long)n;
  snprintf(r->etag, sizeof r->etag, "\"r-%.16s\"", sha);
  if (q->accept && !q->accept(q->bytes_user, r)) len = 0;
  else if (q->on_head) q->on_head(q->bytes_user, r);
  FILE *f = len ? fopen(q->download_file, from > 0 ? "ab" : "wb") : NULL;
  if (f) {
    fwrite(data + from, 1, len, f);
    fclose(f);
  }
  if (len && q->on_data) q->on_data(q->bytes_user, data + from, len);
  if (len && q->on_bytes) q->on_bytes(q->bytes_user, (long long)len);
  free(data);
  return cut ? tf__fail(TF__ERR_NETWORK, "connection reset (simulated)") : 0;
}

/* ------------------------------------------------------------------ the canonical JSON of 43.5.4, from the C records */
static void cj_ints(TfBuf *b, const int *v, int n) {
  tf_buf_puts(b, "[");
  for (int i = 0; i < n; ++i) tf_buf_printf(b, "%s%d", i ? "," : "", v[i]);
  tf_buf_puts(b, "]");
}
static void cj_form(TfBuf *b, const TfReferenceForm *f) {
  static const char *const modes[] = {"plain", "sukun", "rawm", "ishmam"};
  tf_buf_printf(b, "{\"start\":\"%s\",\"end\":\"%s\",\"mode\":\"%s\",\"crossAyah\":%s,\"wajh\":", f->ibtida ? "ibtida" : "wasl",
                f->waqf ? "waqf" : "wasl", f->mode >= TF_FORM_PLAIN && f->mode <= TF_FORM_ISHMAM ? modes[f->mode] : "?",
                f->cross_ayah ? "true" : "false");
  if (f->wajh) tf_buf_printf(b, "\"%s\"", f->wajh);
  else tf_buf_puts(b, "null");
  tf_buf_puts(b, ",\"units\":");
  cj_ints(b, f->units, f->n_units);
  tf_buf_puts(b, "}");
}
static void cj_forms(TfBuf *b, const TfReferenceForm *f, int n) {
  tf_buf_puts(b, "[");
  for (int i = 0; i < n; ++i) {
    if (i) tf_buf_puts(b, ",");
    cj_form(b, &f[i]);
  }
  tf_buf_puts(b, "]");
}
/* the record of an ayah and one LF, as a vector file holds it; the caller frees */
static char *ref_canonical(int surah, int ayah, const TfReferenceWords *ws, const TfReferenceCrossAyah *x) {
  static const char *const cls[] = {"?", "fixed2", "muttasil", "free", "lazim", "consonant_length"};
  TfBuf b;
  tf_buf_init(&b);
  tf_buf_printf(&b, "{\"surah\":%d,\"ayah\":%d,\"words\":[", surah, ayah);
  for (int w = 0; w < ws->n_words; ++w) {
    const TfReferenceWord *wd = &ws->words[w];
    tf_buf_printf(&b, "%s{\"index\":%d,\"offset\":%d,\"units\":", w ? "," : "", wd->index, wd->offset);
    cj_ints(&b, wd->units, wd->n_units);
    tf_buf_puts(&b, ",\"flags\":[");
    for (int i = 0; i < wd->n_units; ++i) {
      const TfReferenceUnitFlags *f = &wd->flags[i];
      tf_buf_printf(&b, "%s{\"geminate\":%s,\"qalqalahSite\":%s,\"qalqalah\":%d,\"ghunna\":%d,\"tafkheem\":%d}", i ? "," : "",
                    f->geminate ? "true" : "false", f->qalqalah_site ? "true" : "false", f->qalqalah, f->ghunna, f->tafkheem);
    }
    tf_buf_puts(&b, "],\"madd\":[");
    for (int i = 0; i < wd->n_madd; ++i) {
      const TfReferenceMadd *m = &wd->madd[i];
      tf_buf_printf(&b, "%s{\"unit\":%d,\"maddClass\":\"%s\",\"kind\":\"%s\",\"allowed\":", i ? "," : "", m->unit,
                    m->madd_class >= TF_MADD_FIXED2 && m->madd_class <= TF_MADD_CONSONANT_LENGTH ? cls[m->madd_class] : "?",
                    m->kind == TF_MADD_KIND_FREE ? "free" : m->kind == TF_MADD_KIND_FIXED ? "fixed" : "?");
      cj_ints(&b, m->allowed, m->n_allowed);
      tf_buf_puts(&b, ",\"accepted\":");
      cj_ints(&b, m->accepted, m->n_accepted);
      tf_buf_printf(&b, ",\"canonical\":%d,\"maddLetter\":%s}", m->canonical, m->madd_letter ? "true" : "false");
    }
    tf_buf_puts(&b, "],\"forms\":");
    cj_forms(&b, wd->forms, wd->n_forms);
    tf_buf_printf(&b, ",\"stoppableAfter\":%s}", wd->stoppable_after ? "true" : "false");
  }
  tf_buf_puts(&b, "],\"crossAyah\":{\"previous\":");
  cj_forms(&b, x->previous, x->n_previous);
  tf_buf_puts(&b, ",\"next\":");
  cj_forms(&b, x->next, x->n_next);
  tf_buf_puts(&b, "}}\n");
  return tf_buf_take(&b);
}
/* 43.8 items 1 and 2 for one ayah: the records equal the vector file's bytes, and the units are the record's units
 * with a word bar (id 1) between words, each unit of its word and each bar of the word before it */
static void ref_check_ayah(TfReference *r, const char *vectors, int s, int a, const char *what) {
  char name[32], *want = NULL;
  size_t wn = 0;
  snprintf(name, sizeof name, "%d_%d.json", s, a);
  char *p = tf_path_join(vectors, name);
  const int have = p && !tf_read_file(p, &want, &wn);
  free(p);
  TfReferenceWords ws;
  TfReferenceCrossAyah x;
  const int rw = tf_reference_words(r, s, a, &ws), rx = tf_reference_cross_ayah(r, s, a, &x);
  char *got = !rw && !rx ? ref_canonical(s, a, &ws, &x) : NULL;
  CHECK(have && got && strlen(got) == wn && !memcmp(got, want, wn), "%s: %d:%d's records are the vector's bytes (%s; %lu and %lu bytes)", what, s, a,
        rw || rx ? tf_last_error() : "read", got ? (unsigned long)strlen(got) : 0ul, (unsigned long)wn);
  TfUnits u;
  int ok = !rw && !tf_reference_units(r, s, a, &u) && u.n_words == ws.n_words;
  for (int w = 0, k = 0; ok && w < ws.n_words; ++w) {
    const TfReferenceWord *wd = &ws.words[w];
    ok = wd->offset == k;
    for (int i = 0; ok && i < wd->n_units; ++i, ++k) ok = u.ids[k] == wd->units[i] && u.word[k] == w;
    if (ok && w + 1 < ws.n_words) {
      ok = k < u.n && u.ids[k] == 1 && u.word[k] == w; /* the bar after the word */
      ++k;
    }
    if (ok && w + 1 == ws.n_words) ok = k == u.n;
  }
  CHECK(ok, "%s: %d:%d's units are the record's units with a word bar between words", what, s, a);
  free(got);
  free(want);
}

/* the cause of this thread's last error is exactly this one */
static int ref_cause_is(const char *code, const char *stage, const char *reason) {
  TfErrorCause k;
  if (!tf_last_error_cause(&k)) return 0;
  return k.error_code && !strcmp(k.error_code, code) && k.stage && !strcmp(k.stage, stage) && k.reason && !strcmp(k.reason, reason);
}
static const char *ref_cause_text(void) {
  static _Thread_local char t[200];
  TfErrorCause k;
  if (!tf_last_error_cause(&k)) return "no cause";
  snprintf(t, sizeof t, "%s %s/%s %d", k.error_code ? k.error_code : "-", k.stage ? k.stage : "-", k.reason ? k.reason : "-", k.http_status);
  return t;
}
/* the entries of <work>/reference/hafs (pack folders) */
static int ref_packs_here(const char *work) {
  char d[1200];
  snprintf(d, sizeof d, "%s/reference/hafs", work);
  char (*names)[256] = (char (*)[256])malloc(64 * 256);
  const int n = names ? tf__list_dir(d, names, 64) : 0;
  free(names);
  return n;
}
static int ref_pack_is(const char *work, const char *sha, const char *vectors) {
  char p[1300], *a = NULL, *b = NULL;
  size_t an = 0, bn = 0;
  snprintf(p, sizeof p, "%s/reference/hafs/%s/expected_tj3.zfx", work, sha);
  char *t = tf_path_join(vectors, "table.zfx");
  const int same = !tf_read_file(p, &a, &an) && t && !tf_read_file(t, &b, &bn) && an == bn && !memcmp(a, b, an);
  free(a);
  free(b);
  free(t);
  return same;
}
static int ref_file(const char *work, const char *rel) {
  char p[1300];
  snprintf(p, sizeof p, "%s/%s", work, rel);
  return tf_file_exists(p);
}
/* a Client on the work folder (kept: not emptied) whose config is cfg, its model installed, and the Model */
static TfModel *ref_model(const char *w, const char *cfg, TfClient **cp) {
  g_f.cfg = cfg;
  TfClient *c = flow_client_in(w);
  const int pre = c ? tf_client_prefetch(c, NULL) : -1;
  TfModel *m = pre == 0 ? nw_model(c) : NULL;
  if (!m) fprintf(stderr, "reference: no model on %s (%s)\n", cfg ? cfg : "config", tf_last_error());
  *cp = c;
  return m;
}
static int ref_reported(const char *needle1, const char *needle2) {
  for (int i = 0; i < g_f.n_err; ++i)
    if (strstr(g_f.err_bodies[i], needle1) && (!needle2 || strstr(g_f.err_bodies[i], needle2))) return 1;
  return 0;
}

/* a member of the object being written, left out when val is NULL */
static void ref_field(TfBuf *b, int *first, const char *name, const char *val) {
  if (!val) return;
  tf_buf_printf(b, "%s\"%s\":%s", *first ? "" : ",", name, val);
  *first = 0;
}
/* 43.3: the config's object is used only when every field is there and well formed */
static void ref_config_checks(void) {
  const char *sha = "4e17b776b3b88b4d6d45f39ebf49654aa9593501ce7053b18152e57f1271cdc6";
  const char *gz = "bfb40e817aaece513b2700a14ab26943b135288948eec7677e11ca9baa82cf53";
  const char *tok = "66fe6eb81b15506270f9e3c6efb0724cda757cd54326f26ca4bcd6be4f3b2aa4";
  struct {
    const char *riwaya, *path, *sha, *size, *gz, *gz_size, *tok, *extra;
    int want;
    const char *what;
  } k[] = {
      {"\"hafs\"", NULL, NULL, "5489848", NULL, "1001765", NULL, "", 1, "the pack of 43.2"},
      {"\"hafs\"", NULL, NULL, "5489848", NULL, "1001765", NULL, ",\"later\":{\"x\":1}", 1, "a field added later is ignored"},
      {"\"hafs\"", NULL, NULL, "67108864", NULL, "1", NULL, "", 1, "sizes of 1 and 64 MiB"},
      {"\"warsh\"", NULL, NULL, "5489848", NULL, "1001765", NULL, "", 0, "another riwaya"},
      {"\"hafs\"", NULL, NULL, "0", NULL, "1001765", NULL, "", 0, "size 0"},
      {"\"hafs\"", NULL, NULL, "67108865", NULL, "1001765", NULL, "", 0, "size over 64 MiB"},
      {"\"hafs\"", NULL, NULL, "5489848.5", NULL, "1001765", NULL, "", 0, "size not an integer"},
      {"\"hafs\"", NULL, NULL, "\"5489848\"", NULL, "1001765", NULL, "", 0, "size a string"},
      {"\"hafs\"", NULL, NULL, "5489848", NULL, "-1", NULL, "", 0, "gz_size below 1"},
      {"\"hafs\"", NULL, "\"4E17B776B3B88B4D6D45F39EBF49654AA9593501CE7053B18152E57F1271CDC6\"", "5489848", NULL, "1001765", NULL, "", 0,
       "sha256 in capitals"},
      {"\"hafs\"", NULL, NULL, "5489848", "\"bfb40e81\"", "1001765", NULL, "", 0, "gz_sha256 short"},
      {"\"hafs\"", NULL, NULL, "5489848", NULL, "1001765", "7", "", 0, "tokens_sha256 not a string"},
      {"\"hafs\"", "\"/reference/hafs/4e17b776b3b88b4d6d45f39ebf49654aa9593501ce7053b18152e57f1271cdc6/expected_tj3.zfx\"", NULL, "5489848", NULL,
       "1001765", NULL, "", 0, "a path that is not the pack's"},
      {"\"hafs\"", "\"https://cdn.quranlab.ai/reference/hafs/4e17b776b3b88b4d6d45f39ebf49654aa9593501ce7053b18152e57f1271cdc6/expected_tj3.zfx.gz\"",
       NULL, "5489848", NULL, "1001765", NULL, "", 0, "a URL for the path"},
      {NULL, NULL, NULL, "5489848", NULL, "1001765", NULL, "", 0, "no riwaya"},
      {"\"hafs\"", NULL, NULL, NULL, NULL, "1001765", NULL, "", 0, "no size"},
  };
  for (size_t i = 0; i < sizeof k / sizeof k[0]; ++i) {
    TfBuf b;
    tf_buf_init(&b);
    tf_buf_puts(&b, "{\"v\":1,\"reference\":{");
    int first = 1;
    char path[200], s[80], g[80], t[80];
    snprintf(path, sizeof path, "\"/reference/hafs/%s/expected_tj3.zfx.gz\"", sha);
    snprintf(s, sizeof s, "\"%s\"", sha);
    snprintf(g, sizeof g, "\"%s\"", gz);
    snprintf(t, sizeof t, "\"%s\"", tok);
    ref_field(&b, &first, "riwaya", k[i].riwaya);
    ref_field(&b, &first, "path", k[i].path ? k[i].path : path);
    ref_field(&b, &first, "sha256", k[i].sha ? k[i].sha : s);
    ref_field(&b, &first, "size", k[i].size);
    ref_field(&b, &first, "gz_sha256", k[i].gz ? k[i].gz : g);
    ref_field(&b, &first, "gz_size", k[i].gz_size);
    ref_field(&b, &first, "tokens_sha256", k[i].tok ? k[i].tok : t);
    tf_buf_printf(&b, "%s}}", k[i].extra);
    TfRefPack p;
    const int got = tf__reference_config_pack(b.p, &p);
    CHECK(got == k[i].want, "reference 43.3: %s: %s", k[i].what, got ? "a pack" : "no pack");
    if (got && k[i].want && i == 0)
      CHECK(!strcmp(p.sha256, sha) && p.size == 5489848 && p.gz_size == 1001765 && !strcmp(p.tokens_sha256, tok) && !strcmp(p.riwaya, "hafs"),
            "reference 43.3: the pack's fields read");
    tf_buf_free(&b);
  }
  TfRefPack p;
  CHECK(!tf__reference_config_pack("{\"v\":1,\"reference\":[1]}", &p) && !tf__reference_config_pack("{\"v\":1}", &p) &&
            !tf__reference_config_pack(NULL, &p),
        "reference 43.3: no object, no pack");
}

/* 43.4.2, 43.4.3, 43.8 items 1 to 5 on the table's vector ayahs */
static void ref_fetch_and_read(const char *vectors, const char *work) {
  const TfJson *fx = g_f.fx;
  char w[1100];
  snprintf(w, sizeof w, "%s/r1", work);
  rmrf(w);
  fake_reset(LEASE_OK);
  ref_counts_reset();
  TfClient *c = NULL;
  TfModel *m = ref_model(w, "ref_config", &c);
  TfReference *r = m ? tf_model_reference(m) : NULL;
  CHECK(r != NULL, "reference: the Model has reference data");
  if (!r) {
    if (m) tf_model_close(m);
    if (c) tf_client_destroy(c);
    return;
  }
  const char *sha = S(fx, "ref_table_sha256");
  /* before the fetch: pack_download, verify, missing; a surah or ayah the Quran does not have is checked first */
  TfReferenceWords ws;
  TfReferenceCrossAyah x;
  const char *const *names = NULL;
  int count = 0;
  CHECK(!tf_reference_is_downloaded(r), "reference: not downloaded before the fetch");
  /* units() of a build whose own table is not here, with no pack usable, keeps 4.0's error exactly (43.4.3); asked first,
   * so the error report's sample (its last occurrence of the same signature) is the pack's below */
  TfUnits u;
  int rc = tf_reference_units(r, 1, 1, &u);
  CHECK(rc == TF_ERR_REFERENCE_MISSING && !ref_cause_is("pack_download", "verify", "missing"), "reference: units before any fetch keeps 4.0's error (%s, %s)",
        tf_error_name(rc), ref_cause_text());
  rc = tf_reference_words(r, 1, 1, &ws);
  CHECK(rc == TF_ERR_REFERENCE_MISSING && ref_cause_is("pack_download", "verify", "missing"), "reference: words before the fetch: %s (%s)",
        tf_error_name(rc), ref_cause_text());
  rc = tf_reference_cross_ayah(r, 1, 1, &x);
  const int rn = tf_reference_names(r, &names, &count);
  CHECK(rc == TF_ERR_REFERENCE_MISSING && rn == TF_ERR_REFERENCE_MISSING && ref_cause_is("pack_download", "verify", "missing"),
        "reference: cross_ayah and names before the fetch: %s, %s", tf_error_name(rc), tf_error_name(rn));
  CHECK(tf_reference_words(r, 2, 287, &ws) == TF_ERR_INVALID_ARGUMENT && tf_reference_cross_ayah(r, 115, 1, &x) == TF_ERR_INVALID_ARGUMENT &&
            tf_reference_words(r, 0, 1, &ws) == TF_ERR_INVALID_ARGUMENT,
        "reference: words(2, 287) is invalid_argument");
  CHECK(ref_requests == 0, "reference: nothing fetches the pack by itself (%d requests)", ref_requests);
  /* the fetch: one request, no key and no token, the table stored, no other file left */
  rc = tf_reference_fetch(r);
  char gzrel[200];
  snprintf(gzrel, sizeof gzrel, "reference/hafs/%s/expected_tj3.zfx.gz", sha);
  CHECK(rc == 0 && ref_requests == 1 && !ref_keyed && strstr(ref_urls[0], "https://cdn.quranlab.ai/reference/hafs/") == ref_urls[0],
        "reference: fetched in one request with no key or token (%s; %d requests, %d keyed, %s)", rc ? tf_last_error() : "ok", ref_requests, ref_keyed,
        ref_urls[0]);
  CHECK(ref_pack_is(w, sha, vectors) && !ref_file(w, gzrel) && ref_packs_here(w) == 1, "reference: the plain table stored at reference/hafs/<sha256>, the gzip gone");
  CHECK(tf_reference_is_downloaded(r), "reference: downloaded after the fetch");
  /* 43.8 items 1 to 3 on the table's 12 vector ayahs */
  TfJson *idx = load_json(vectors, "index.json");
  const TfJson *va = tf_json_get(tf_json_get(idx, "table"), "vector_ayahs");
  CHECK(va && va->type == TJ_ARR && va->n == 12, "reference: index.json names the table's 12 vector ayahs");
  for (int i = 0; va && i < va->n; ++i) ref_check_ayah(r, vectors, (int)va->kids[i].kids[0].num, (int)va->kids[i].kids[1].num, "reference table");
  rc = tf_reference_names(r, &names, &count);
  CHECK(rc == 0 && count == 2 && !strcmp(names[0], "taamanna_ikhtilas") && !strcmp(names[1], "nakhluqkum_naqis"),
        "reference: names are the table's (its rows use two of the pack's seven)");
  TfReferenceWords again;
  CHECK(!tf_reference_words(r, 2, 1, &ws) && !tf_reference_words(r, 2, 1, &again) && ws.words == again.words, "reference: a record is kept, not made again");
  CHECK(tf_reference_words(r, 3, 5, &ws) == TF_ERR_INVALID_ARGUMENT, "reference: an ayah the table does not have is invalid_argument");
  /* 43.8 item 5: a second fetch makes no request; tf_client_remove_models leaves the pack */
  rc = tf_reference_fetch(r);
  CHECK(rc == 0 && ref_requests == 1, "reference: a second fetch makes no request (%d)", ref_requests);
  tf_model_close(m);
  m = NULL;
  rc = tf_client_remove_models(c);
  CHECK(rc == 0 && ref_pack_is(w, sha, vectors), "reference: remove_models leaves the pack (%s)", rc ? tf_last_error() : "ok");
  tf_client_destroy(c); /* a send point: the error reports go */
  CHECK(ref_reported("\"code\":\"reference_missing\"", "\"error_code\":\"pack_download\""), "reference: the failure the app saw was reported with its cause");
  m = ref_model(w, "ref_config", &c);
  r = m ? tf_model_reference(m) : NULL;
  rc = r ? tf_reference_fetch(r) : -1;
  CHECK(rc == 0 && ref_requests == 1 && r && !tf_reference_words(r, 1, 1, &ws), "reference: after remove_models the fetch makes no request (%d)", ref_requests);
  if (m) tf_model_close(m);
  if (c) tf_client_destroy(c);
  /* step 6: another pack named and fetched: the earlier one's folder goes */
  const char *sha2 = S(fx, "ref_table2_sha256");
  m = ref_model(w, "ref_config2", &c);
  r = m ? tf_model_reference(m) : NULL;
  rc = r ? tf_reference_fetch(r) : -1;
  char rel1[200], rel2[200];
  snprintf(rel1, sizeof rel1, "reference/hafs/%s/expected_tj3.zfx", sha);
  snprintf(rel2, sizeof rel2, "reference/hafs/%s/expected_tj3.zfx", sha2);
  CHECK(rc == 0 && ref_requests == 2 && ref_file(w, rel2) && !ref_file(w, rel1) && ref_packs_here(w) == 1,
        "reference: a newly named pack fetched, every other pack folder deleted (%s)", rc ? tf_last_error() : "ok");
  if (m) tf_model_close(m);
  if (c) tf_client_destroy(c);
  /* 43.4.1: a config that names no pack: the stored pack for the model's tokens is in force, offline, no request */
  m = ref_model(w, NULL, &c);
  r = m ? tf_model_reference(m) : NULL;
  /* contract 7040f8e (43.4.1): isDownloaded follows the pack in force, here the stored pack for the model's tokens */
  CHECK(r && tf_reference_is_downloaded(r), "reference: a config in force naming no pack, the stored pack for the model's tokens in force: downloaded");
  if (r) ref_check_ayah(r, vectors, 1, 7, "reference stored pack");
  CHECK(ref_requests == 2, "reference: the stored pack read with no request");
  /* contract 76d62c7 (43.4.2): fetch() with the pack in force stored makes no request, also when the config names no pack
   * and the build ships its own table (fetch() and isDownloaded agree) */
  const int asks0 = g_f.model_asks;
  rc = r ? tf_reference_fetch(r) : -1;
  CHECK(rc == 0 && g_f.model_asks == asks0 && ref_requests == 2 && r && tf_reference_is_downloaded(r),
        "reference 76d62c7: a config naming no pack, the stored pack in force: fetch makes no request (%s; %d model request(s), %d pack request(s))",
        rc ? tf_error_name(rc) : "ok", g_f.model_asks - asks0, ref_requests - 2);
  if (m) tf_model_close(m);
  /* and with no pack stored: pack_mismatch, verify, missing */
  char d2[1300];
  snprintf(d2, sizeof d2, "%s/reference/hafs/%s", w, sha2);
  rmrf(d2);
  m = c ? nw_model(c) : NULL;
  r = m ? tf_model_reference(m) : NULL;
  rc = r ? tf_reference_words(r, 1, 1, &ws) : -1;
  CHECK(rc == TF_ERR_REFERENCE_MISSING && ref_cause_is("pack_mismatch", "verify", "missing"), "reference: no pack named and none stored: %s (%s)",
        tf_error_name(rc), ref_cause_text());
  if (m) tf_model_close(m);
  if (c) tf_client_destroy(c);
  tf_json_free(idx);
}

/* contract 7040f8e (43.4.1, 43.4.2): the config names a pack for another build's tokens (a new build pending under section
 * 44, its pack named) while this model's pack is stored. The stored pack is in force: words() reads it, isDownloaded says
 * so, fetch() fetches nothing ({stored}, no request). With none stored, fetch() is pack_mismatch verify/incompatible, no
 * request */
static void ref_other_build(const char *vectors, const char *work) {
  const char *sha = S(g_f.fx, "ref_table_sha256");
  char w[1100], d1[1300];
  snprintf(w, sizeof w, "%s/other", work);
  rmrf(w);
  fake_reset(LEASE_OK);
  ref_counts_reset();
  TfClient *c = NULL;
  TfModel *m = ref_model(w, "ref_config", &c);
  TfReference *r = m ? tf_model_reference(m) : NULL;
  const int f1 = r ? tf_reference_fetch(r) : -1; /* this model's pack stored */
  if (m) tf_model_close(m);
  g_f.cfg = "ref_config_other"; /* the next open's config names the other build's pack */
  m = c ? nw_model(c) : NULL;
  r = m ? tf_model_reference(m) : NULL;
  const int req0 = ref_requests;
  TfReferenceWords ws;
  const int down = r && tf_reference_is_downloaded(r);
  const int wrc = r ? tf_reference_words(r, 1, 1, &ws) : -1;
  const int frc = r ? tf_reference_fetch(r) : -1;
  const char *why = frc ? ref_cause_text() : "ok";
  CHECK(f1 == 0 && r && down && wrc == 0 && frc == 0 && ref_requests == req0 && ref_pack_is(w, sha, vectors),
        "7040f8e: a config naming another build's pack, this model's stored: downloaded %d (want 1), words %s, fetch %s with %d request(s) (want ok, 0)",
        down, tf_error_name(wrc), why, ref_requests - req0);
  if (m) tf_model_close(m);
  /* none stored for this model's tokens */
  snprintf(d1, sizeof d1, "%s/reference/hafs/%s", w, sha);
  rmrf(d1);
  m = c ? nw_model(c) : NULL;
  r = m ? tf_model_reference(m) : NULL;
  const int down2 = r && tf_reference_is_downloaded(r);
  const int frc2 = r ? tf_reference_fetch(r) : -1;
  CHECK(r && !down2 && frc2 == TF_ERR_REFERENCE_MISSING && ref_cause_is("pack_mismatch", "verify", "incompatible") && ref_requests == req0,
        "7040f8e: a config naming another build's pack, none stored for this model: not downloaded, fetch pack_mismatch verify/incompatible (%s), no request",
        ref_cause_text());
  if (m) tf_model_close(m);
  if (c) tf_client_destroy(c);
  g_f.cfg = NULL;
}

/* contract 7040f8e (43.4.2 step 6): the fetch keeps a pack whose tokens are those of a build still on the device (the build
 * in use's, while a new build is pending), and deletes it once no build on the device has its tokens */
static void ref_step6_keeps(const char *vectors, const char *work) {
  (void)vectors;
  const char *sha = S(g_f.fx, "ref_table_sha256"), *sha2 = S(g_f.fx, "ref_table2_sha256");
  char w[1100], fake_build[1300], kept[1300], rel_kept[200], rel1[200];
  snprintf(w, sizeof w, "%s/step6", work);
  rmrf(w);
  fake_reset(LEASE_OK);
  ref_counts_reset();
  TfClient *c = NULL;
  TfModel *m = ref_model(w, "ref_config", &c);
  TfReference *r = m ? tf_model_reference(m) : NULL;
  const int f1 = r ? tf_reference_fetch(r) : -1;
  if (m) tf_model_close(m);
  g_f.cfg = "ref_config2"; /* another pack for this model's tokens */
  m = c ? nw_model(c) : NULL;
  r = m ? tf_model_reference(m) : NULL;
  /* another build on the device with other tokens (its signed manifest's tokens_sha256), and a pack stored for them */
  const char *other_tok = "abababababababababababababababababababababababababababababababab";
  const char *other_sha = "ef01ef01ef01ef01ef01ef01ef01ef01ef01ef01ef01ef01ef01ef01ef01ef01";
  snprintf(fake_build, sizeof fake_build, "%s/models/0123456789abcdef0123456789abcdef01234567", w);
  tf_mkdirs(fake_build);
  char mf[1400], body[200];
  snprintf(mf, sizeof mf, "%s/manifest.json", fake_build);
  const int bn = snprintf(body, sizeof body, "{\"tokens_sha256\":\"%s\"}", other_tok);
  tf_write_file(mf, body, (size_t)bn);
  char *tbl = NULL, *tp = tf_path_join(vectors, "table.zfx");
  size_t tn = 0;
  const int have = tp && !tf_read_file(tp, &tbl, &tn) && tn > 104;
  if (have) memset(tbl + 72, 0xab, 32);
  snprintf(kept, sizeof kept, "%s/reference/hafs/%s", w, other_sha);
  tf_mkdirs(kept);
  snprintf(kept, sizeof kept, "%s/reference/hafs/%s/expected_tj3.zfx", w, other_sha);
  if (have) tf_write_file(kept, tbl, tn);
  free(tbl);
  free(tp);
  const int f2 = r ? tf_reference_fetch(r) : -1;
  snprintf(rel_kept, sizeof rel_kept, "reference/hafs/%s/expected_tj3.zfx", other_sha);
  snprintf(rel1, sizeof rel1, "reference/hafs/%s/expected_tj3.zfx", sha);
  CHECK(f1 == 0 && have && f2 == 0 && ref_file(w, rel_kept) && !ref_file(w, rel1),
        "7040f8e step 6: the other build's pack kept (%s), the replaced pack for this model's tokens gone (%s)", ref_file(w, rel_kept) ? "yes" : "no",
        ref_file(w, rel1) ? "still here" : "gone");
  if (m) tf_model_close(m);
  /* that build gone: the next fetch's step 6 deletes its pack */
  rmrf(fake_build);
  g_f.cfg = "ref_config";
  m = c ? nw_model(c) : NULL;
  r = m ? tf_model_reference(m) : NULL;
  const int f3 = r ? tf_reference_fetch(r) : -1;
  CHECK(f3 == 0 && !ref_file(w, rel_kept) && ref_packs_here(w) == 1, "7040f8e step 6: no build with its tokens, the other pack goes (%s, %d pack(s) here)",
        f3 ? ref_cause_text() : "ok", ref_packs_here(w));
  (void)sha2;
  if (m) tf_model_close(m);
  if (c) tf_client_destroy(c);
  g_f.cfg = NULL;
}

/* step 6 deletes only a pack positively known to be for no build on the device and not the fetched one. A pack
 * whose table cannot be read, and every pack while a build's manifest cannot be read, stay */
static void ref_step6_read_errors(const char *vectors, const char *work) {
  char w[1100], d[1300], f[1400];
  snprintf(w, sizeof w, "%s/step6e", work);
  rmrf(w);
  fake_reset(LEASE_OK);
  ref_counts_reset();
  TfClient *c = NULL;
  TfModel *m = ref_model(w, "ref_config", &c);
  TfReference *r = m ? tf_model_reference(m) : NULL;
  const int f1 = r ? tf_reference_fetch(r) : -1;
  if (m) tf_model_close(m);
  g_f.cfg = "ref_config2";
  m = c ? nw_model(c) : NULL;
  r = m ? tf_model_reference(m) : NULL;
  /* a pack whose table is cut short (its header cannot be read) */
  const char *cut = "cd01cd01cd01cd01cd01cd01cd01cd01cd01cd01cd01cd01cd01cd01cd01cd01";
  snprintf(d, sizeof d, "%s/reference/hafs/%s", w, cut);
  tf_mkdirs(d);
  snprintf(f, sizeof f, "%s/expected_tj3.zfx", d);
  tf_write_file(f, "ZFTJEXP1 short", 14);
  /* a pack for other tokens, and a build whose manifest cannot be read */
  const char *other = "ef02ef02ef02ef02ef02ef02ef02ef02ef02ef02ef02ef02ef02ef02ef02ef02";
  char *tbl = NULL, *tp = tf_path_join(vectors, "table.zfx");
  size_t tn = 0;
  const int have = tp && !tf_read_file(tp, &tbl, &tn) && tn > 104;
  if (have) memset(tbl + 72, 0xab, 32);
  snprintf(d, sizeof d, "%s/reference/hafs/%s", w, other);
  tf_mkdirs(d);
  snprintf(f, sizeof f, "%s/expected_tj3.zfx", d);
  if (have) tf_write_file(f, tbl, tn);
  free(tbl);
  free(tp);
  snprintf(d, sizeof d, "%s/models/89abcdef0123456789abcdef0123456789abcdef", w);
  tf_mkdirs(d);
  snprintf(f, sizeof f, "%s/manifest.json", d);
  tf_write_file(f, "{not json", 9);
  const int f2 = r ? tf_reference_fetch(r) : -1;
  char rc1[200], rc2[200];
  snprintf(rc1, sizeof rc1, "reference/hafs/%s/expected_tj3.zfx", cut);
  snprintf(rc2, sizeof rc2, "reference/hafs/%s/expected_tj3.zfx", other);
  CHECK(f1 == 0 && have && f2 == 0 && ref_file(w, rc1) && ref_file(w, rc2),
        "reference: step 6 keeps a pack it cannot read (%s) and every pack while a build's manifest cannot be read (%s)",
        ref_file(w, rc1) ? "kept" : "deleted", ref_file(w, rc2) ? "kept" : "deleted");
  if (m) tf_model_close(m);
  if (c) tf_client_destroy(c);
  g_f.cfg = NULL;
}

/* a 200 with no declared length (and none of the pack's bytes) is never resumed from: the pack comes whole
 * from the next host, no Range, no download/hash signal */
static void ref_nolen(const char *vectors, const char *work) {
  char w[1100];
  snprintf(w, sizeof w, "%s/nolen%d", work, ref_nolen_reset);
  rmrf(w);
  fake_reset(LEASE_OK);
  const int reset = ref_nolen_reset;
  ref_counts_reset();
  ref_nolen_reset = reset;
  TfClient *c = NULL;
  TfModel *m = ref_model(w, "ref_config", &c);
  TfReference *r = m ? tf_model_reference(m) : NULL;
  const int err0 = g_f.n_err;
  ref_nolen_once = 1;
  const int rc = r ? tf_reference_fetch(r) : -1;
  const char *why = rc ? ref_cause_text() : "ok";
  const int ranged = ref_ranged;
  ref_nolen_once = 0;
  int rc2 = rc;
  if (rc && r) rc2 = tf_reference_fetch(r); /* a fetch of its own may come after: it asks the whole pack too */
  if (m) tf_model_close(m);
  if (c) tf_client_destroy(c);
  int signal = 0;
  for (int i = err0; i < g_f.n_err && i < 8; ++i) signal += strstr(g_f.err_bodies[i], "\"stage\":\"download\",\"reason\":\"hash\"") != NULL;
  CHECK(rc2 == 0 && ranged == 0 && ref_ranged == 0 && signal == 0 && ref_pack_is(w, S(g_f.fx, "ref_table_sha256"), vectors),
        "reference: a 200 with no length of other bytes: never resumed from (%d Range request(s)), no hash signal (%d), the pack stored (%s)",
        ref_ranged, signal, why);
}

/* a named pack that does not check: reference_missing with 43.7's cause, and nothing stored */
static void ref_bad(const char *work, const char *cfg, const char *code, const char *stage, const char *reason, int status, int requests) {
  char w[1100];
  snprintf(w, sizeof w, "%s/%s", work, cfg);
  rmrf(w);
  ref_counts_reset();
  TfClient *c = NULL;
  TfModel *m = ref_model(w, cfg, &c);
  TfReference *r = m ? tf_model_reference(m) : NULL;
  const int rc = r ? tf_reference_fetch(r) : -1;
  TfErrorCause k;
  const int st = tf_last_error_cause(&k) ? k.http_status : -1;
  CHECK(rc == TF_ERR_REFERENCE_MISSING && ref_cause_is(code, stage, reason) && st == status, "reference %s: %s %s/%s %d (%s, %s)", cfg, code, stage,
        reason, status, tf_error_name(rc), ref_cause_text());
  CHECK(ref_packs_here(w) == 0, "reference %s: nothing stored", cfg);
  CHECK(requests < 0 ? ref_requests > 0 : ref_requests == requests, "reference %s: %d requests", cfg, ref_requests);
  CHECK(!r || !tf_reference_is_downloaded(r), "reference %s: not downloaded", cfg);
  if (m) tf_model_close(m);
  if (c) tf_client_destroy(c);
  char want[80];
  snprintf(want, sizeof want, "\"stage\":\"%s\",\"reason\":\"%s\"", stage, reason);
  CHECK(ref_reported(want, code), "reference %s: reported with its cause (a hash on download is the security signal of 24.9)", cfg);
}

/* 43.2: a host without the pack (404) sends the fetch to the next; a cut transfer is resumed with Range */
static void ref_hosts(const char *vectors, const char *work) {
  const char *sha = S(g_f.fx, "ref_table_sha256");
  for (int k = 0; k < 2; ++k) {
    char w[1100];
    snprintf(w, sizeof w, "%s/hosts%d", work, k);
    rmrf(w);
    fake_reset(LEASE_OK);
    ref_counts_reset();
    TfClient *c = NULL;
    TfModel *m = ref_model(w, "ref_config", &c);
    TfReference *r = m ? tf_model_reference(m) : NULL;
    if (k == 0) ref_404_first = 1;
    else ref_cut_once = 1;
    const int rc = r ? tf_reference_fetch(r) : -1;
    const char *h0 = ref_urls[0] + 8, *h1 = ref_urls[1] + 8;
    const int other_host = ref_requests == 2 && strncmp(h0, h1, (size_t)(strchr(h0, '/') - h0 + 1));
    if (k == 0)
      CHECK(rc == 0 && other_host && ref_pack_is(w, sha, vectors), "reference: a 404 asks the next host (%s; %d requests: %s then %s)",
            rc ? tf_last_error() : "ok", ref_requests, ref_urls[0], ref_urls[1]);
    else
      CHECK(rc == 0 && ref_requests == 2 && ref_ranged == 1 && ref_pack_is(w, sha, vectors), "reference: a cut transfer resumed with Range (%s; %d, %d ranged)",
            rc ? tf_last_error() : "ok", ref_requests, ref_ranged);
    if (m) tf_model_close(m);
    if (c) tf_client_destroy(c);
  }
}

/* ------------------------------------------------------------------ the pack's fetch: cancels, races, links and causes */
/* 6: tf_client_destroy ends a pack download in flight (the Client's cancel reaches its request) */
static TfReference *g_rf_r;
static volatile int g_rf_rc, g_rf_done;
static void ref_fetch_thread(void *arg) {
  (void)arg;
  g_rf_rc = tf_reference_fetch(g_rf_r);
  __atomic_store_n(&g_rf_done, 1, __ATOMIC_SEQ_CST);
}
static void ref_destroy_cancels(const char *work) {
  char w[1100];
  snprintf(w, sizeof w, "%s/cancel", work);
  rmrf(w);
  fake_reset(LEASE_OK);
  ref_counts_reset();
  TfClient *c = NULL;
  TfModel *m = ref_model(w, "ref_config", &c);
  g_rf_r = m ? tf_model_reference(m) : NULL;
  if (c && m) tf__client_test_model(c, m, 1); /* the Client's Model: its destroy leaves it to the app */
  g_f.hold_url = "/reference/", g_f.hold_ms = 4000, g_f.holding = 0;
  g_rf_done = 0;
  TfThread th;
  const int started = g_rf_r && !tf_thread_start(&th, ref_fetch_thread, NULL);
  for (int i = 0; started && i < 1000 && __atomic_load_n(&g_f.holding, __ATOMIC_SEQ_CST) != 1; ++i) tf__sleep_ms(5);
  const double t0 = tf__now_s();
  if (c) tf_client_destroy(c);
  const double dt = tf__now_s() - t0;
  if (started) tf_thread_join(th);
  g_f.hold_url = NULL, g_f.hold_ms = 0;
  CHECK(started && dt < 3.0 && g_rf_rc != 0, "reference: the destroy ended the pack's download in %.2f s (want under 3; %s)", dt, tf_error_name(g_rf_rc));
  if (m) tf_model_close(m);
}

/* 11: two fetches at once of one pack: one download (the other waits and finds it stored), the pack stored and good,
 * though every request after the first is refused */
static TfReference *g_rf2;
static volatile int g_rf2_rc;
static void ref_fetch_thread2(void *arg) {
  (void)arg;
  g_rf2_rc = tf_reference_fetch(g_rf2);
}
static void ref_two_fetches(const char *vectors, const char *work) {
  char w[1100];
  snprintf(w, sizeof w, "%s/twice", work);
  rmrf(w);
  fake_reset(LEASE_OK);
  ref_counts_reset();
  TfClient *c = NULL;
  TfModel *m = ref_model(w, "ref_config", &c);
  TfModel *m2 = c ? nw_model(c) : NULL;
  TfReference *r = m ? tf_model_reference(m) : NULL;
  g_rf2 = m2 ? tf_model_reference(m2) : NULL;
  ref_slow_ms = 800, ref_fail_later = 1;
  g_rf2_rc = -1;
  TfThread th;
  const int started = r && g_rf2 && !tf_thread_start(&th, ref_fetch_thread2, NULL);
  for (int i = 0; started && i < 1000 && !ref_requests; ++i) tf__sleep_ms(2);
  const int rc = started ? tf_reference_fetch(r) : -1;
  if (started) tf_thread_join(th);
  const char *sha = S(g_f.fx, "ref_table_sha256");
  CHECK(started && rc == 0 && g_rf2_rc == 0 && ref_requests == 1 && ref_pack_is(w, sha, vectors),
        "reference: two fetches at once: %s and %s, %d request(s) (want one), the pack stored and good: %s", tf_error_name(g_rf2_rc), tf_error_name(rc),
        ref_requests, ref_pack_is(w, sha, vectors) ? "yes" : "no");
  ref_slow_ms = ref_fail_later = 0;
  if (m2) tf_model_close(m2);
  if (m) tf_model_close(m);
  if (c) tf_client_destroy(c);
}

/* 15: the other packs' removal never follows a link (a symbolic link, a junction on Windows): what it points at stays */
static int ref_link(const char *link, const char *target) {
#ifdef _WIN32
  char cmd[2600], a[1200], b[1200];
  snprintf(a, sizeof a, "%s", link);
  snprintf(b, sizeof b, "%s", target);
  for (char *p = a; *p; ++p)
    if (*p == '/') *p = '\\';
  for (char *p = b; *p; ++p)
    if (*p == '/') *p = '\\';
  snprintf(cmd, sizeof cmd, "mklink /J \"%s\" \"%s\" >NUL 2>&1", a, b);
  return system(cmd);
#else
  return symlink(target, link);
#endif
}
static void ref_no_link_followed(const char *vectors, const char *work) {
  char w[1100], out[1200], keep[1300], hafs[1300], link[1400];
  snprintf(w, sizeof w, "%s/link", work);
  snprintf(out, sizeof out, "%s/link_outside", work);
  rmrf(w);
  rmrf(out);
  tf_mkdirs(out);
  snprintf(keep, sizeof keep, "%s/keep.txt", out);
  tf_write_file(keep, "keep", 4);
  snprintf(hafs, sizeof hafs, "%s/reference/hafs", w);
  tf_mkdirs(hafs);
  snprintf(link, sizeof link, "%s/aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa", hafs);
  const int linked = ref_link(link, out) == 0;
  fake_reset(LEASE_OK);
  ref_counts_reset();
  TfClient *c = NULL;
  TfModel *m = ref_model(w, "ref_config", &c);
  TfReference *r = m ? tf_model_reference(m) : NULL;
  const int rc = r ? tf_reference_fetch(r) : -1;
  CHECK(linked && rc == 0 && tf_file_exists(keep) && ref_packs_here(w) == 1 && ref_pack_is(w, S(g_f.fx, "ref_table_sha256"), vectors),
        "reference: another pack's folder that is a link goes, and what it points at stays (%s)", tf_file_exists(keep) ? "kept" : "deleted");
  if (m) tf_model_close(m);
  if (c) tf_client_destroy(c);
  rmrf(out);
}

/* 13: out of memory in tf_reference_units fails that call only: the records words(), cross_ayah() and names() gave stay
 * valid until the Model closes (43.6) */
static void ref_nomem_keeps_records(const char *vectors, const char *work) {
  char w[1100];
  snprintf(w, sizeof w, "%s/nomem", work);
  rmrf(w);
  fake_reset(LEASE_OK);
  ref_counts_reset();
  TfClient *c = NULL;
  TfModel *m = ref_model(w, "ref_config", &c);
  TfReference *r = m ? tf_model_reference(m) : NULL;
  TfReferenceWords ws;
  TfReferenceCrossAyah x;
  const char *const *names = NULL;
  int nn = 0;
  const int ok = r && !tf_reference_fetch(r) && !tf_reference_words(r, 1, 1, &ws) && !tf_reference_cross_ayah(r, 1, 1, &x) &&
                 !tf_reference_names(r, &names, &nn);
  char *before = ok ? ref_canonical(1, 1, &ws, &x) : NULL;
  TfUnits u;
  tf__reference_nomem_test = 1;
  const int urc = r ? tf_reference_units(r, 1, 1, &u) : -1;
  tf__reference_nomem_test = 0;
  TfReferenceWords ws2;
  const char *const *names2 = NULL;
  int nn2 = 0;
  const int again = r && !tf_reference_words(r, 1, 1, &ws2) && !tf_reference_names(r, &names2, &nn2);
  char *after = ok ? ref_canonical(1, 1, &ws, &x) : NULL;
  CHECK(ok && urc == TF_ERR_ENGINE_FAILED && again && ws2.words == ws.words && names2 == names && before && after && !strcmp(before, after),
        "reference: out of memory in units fails it alone (%s); the records given before stay the same and valid", tf_error_name(urc));
  free(before);
  free(after);
  (void)vectors;
  if (m) tf_model_close(m);
  if (c) tf_client_destroy(c);
}

/* 14: 43.7's causes only; a stored pack that cannot be read is pack_mismatch, verify, invalid, never verify/missing (no
 * pack named or stored). A 200 whose length is not the pack's (a captive portal's page) is no
 * bytes that did not check: the fetch could not get its bytes, pack_download, download, http with the answer's status, and
 * no security signal (24.9's checksum_mismatch is for bytes of the pinned length that do not check). 7: nothing of that
 * answer is kept: the next fetch asks for the whole file, no Range */
static void ref_causes(const char *vectors, const char *work) {
  (void)vectors;
  char w[1100];
  snprintf(w, sizeof w, "%s/short", work);
  rmrf(w);
  fake_reset(LEASE_OK);
  ref_counts_reset();
  TfClient *c = NULL;
  TfModel *m = ref_model(w, "ref_config", &c);
  TfReference *r = m ? tf_model_reference(m) : NULL;
  const int err0 = g_f.n_err;
  ref_short = 1;
  const int rc = r ? tf_reference_fetch(r) : -1;
  ref_short = 0;
  TfErrorCause k;
  memset(&k, 0, sizeof k);
  const int has = tf_last_error_cause(&k);
  CHECK(rc == TF_ERR_REFERENCE_MISSING && ref_cause_is("pack_download", "download", "http") && has && k.http_status == 200 && ref_packs_here(w) == 0,
        "reference: a 200 of the wrong length: pack_download download/http 200, nothing stored (%s)", ref_cause_text());
  /* the pack fetched, then its bytes cannot be read */
  const int ranged0 = ref_ranged;
  const int fetched = r && !tf_reference_fetch(r);
  CHECK(fetched && ref_ranged == ranged0 && ref_pack_is(w, S(g_f.fx, "ref_table_sha256"), vectors),
        "reference: after a 200 of the wrong length the next fetch asks for the whole pack (%d Range request(s), want 0) and stores it",
        ref_ranged - ranged0);
  if (m) tf_model_close(m);
  m = c ? nw_model(c) : NULL;
  r = m ? tf_model_reference(m) : NULL;
  TfReferenceWords ws;
  tf__reference_read_fail_test = 1;
  const int wrc = r ? tf_reference_words(r, 1, 1, &ws) : -1;
  tf__reference_read_fail_test = 0;
  CHECK(fetched && wrc == TF_ERR_REFERENCE_MISSING && ref_cause_is("pack_mismatch", "verify", "invalid"),
        "reference: a stored pack that cannot be read: pack_mismatch verify/invalid (%s)", ref_cause_text());
  if (m) tf_model_close(m);
  if (c) tf_client_destroy(c); /* a send point: the error reports go */
  int signal = 0, sent = 0;
  for (int i = err0; i < g_f.n_err && i < 8; ++i) {
    sent++;
    /* 24.9's signal: a download's hash (the server reads checksum_mismatch from stage download, reason hash) */
    signal += strstr(g_f.err_bodies[i], "\"stage\":\"download\",\"reason\":\"hash\"") != NULL;
  }
  CHECK(sent > 0 && signal == 0, "reference: the wrong length's error report is no download/hash signal (%d of %d report(s) were)", signal, sent);
}

/* 9: the second request of a slow first one (34.4's hedge, 1.5 s on) gets a fast 404 from a host without the pack: "not here"
 * (43.2), so the first host's answer is waited for and taken; the 404 never ends the race */
static void ref_hedge_not_here(const char *vectors, const char *work) {
  char w[1100];
  snprintf(w, sizeof w, "%s/hedge", work);
  rmrf(w);
  fake_reset(LEASE_OK);
  ref_counts_reset();
  TfClient *c = NULL;
  TfModel *m = ref_model(w, "ref_config", &c);
  TfReference *r = m ? tf_model_reference(m) : NULL;
  ref_slow_ms = 2500, ref_hedge_404 = 1;
  const int rc = r ? tf_reference_fetch(r) : -1;
  const int asked = ref_requests;
  ref_slow_ms = ref_hedge_404 = 0;
  CHECK(rc == 0 && asked >= 2 && ref_pack_is(w, S(g_f.fx, "ref_table_sha256"), vectors),
        "reference: a slow first host and a fast 404 from the hedged second: the first host's pack taken (%s, %d requests)",
        rc ? ref_cause_text() : "ok", asked);
  if (m) tf_model_close(m);
  if (c) tf_client_destroy(c);
}

/* on Windows only a name surrogate (a symbolic link, a mount point or junction) is a link. A file whose reparse
 * point is another tag (OneDrive's Files-On-Demand, deduplication: here a third-party tag) is a file: counted and removed as
 * one */
#ifdef _WIN32
#include <winioctl.h>
static int ref_tag_file(const char *path, const char *data, DWORD n) {
  HANDLE h = CreateFileA(path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
  if (h == INVALID_HANDLE_VALUE) return -1;
  DWORD wrote = 0;
  WriteFile(h, data, n, &wrote, NULL);
  /* REPARSE_GUID_DATA_BUFFER with a tag no filter owns (bit 31 clear: not Microsoft's) */
  struct {
    DWORD tag;
    WORD len, reserved;
    GUID guid;
    BYTE data[8];
  } rp;
  memset(&rp, 0, sizeof rp);
  rp.tag = 0x00000234;
  rp.len = sizeof rp.data;
  rp.guid.Data1 = 0x7e3a1c55;
  DWORD got = 0;
  const BOOL ok = DeviceIoControl(h, FSCTL_SET_REPARSE_POINT, &rp, (DWORD)sizeof rp, NULL, 0, &got, NULL);
  CloseHandle(h);
  return ok ? 0 : (int)GetLastError();
}
static void ref_reparse_not_link(const char *work) {
  char d[1100], plain[1200], tagged[1200];
  snprintf(d, sizeof d, "%s/reparse", work);
  rmrf(d);
  tf_mkdirs(d);
  snprintf(plain, sizeof plain, "%s/plain.txt", d);
  snprintf(tagged, sizeof tagged, "%s/tagged.bin", d);
  tf_write_file(plain, "four", 4);
  const int tag = ref_tag_file(tagged, "ten bytes!", 10);
  const DWORD a = GetFileAttributesA(tagged);
  const long long bytes = tf__dir_bytes(d);
  const int gone = tf__remove_tree(d) == 0;
  CHECK(tag == 0 && a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_REPARSE_POINT) && bytes == 14 && gone,
        "reference: a file with another reparse tag is a file: counted (%lld of 14 bytes) and removed (%s) (tag set: %d)", bytes, gone ? "yes" : "no", tag);
}
#endif

#ifdef _WIN32
/* IsReparseTagNameSurrogate: a tag that names another file (bit 29: symbolic links, mount points, WSL's symbolic links)
 * is a link, never followed; here WSL's symbolic link tag set on a file */
static void ref_surrogate_is_link(const char *work) {
  char d[1100], plain[1200], tagged[1200];
  snprintf(d, sizeof d, "%s/surrogate", work);
  rmrf(d);
  tf_mkdirs(d);
  snprintf(plain, sizeof plain, "%s/plain.txt", d);
  snprintf(tagged, sizeof tagged, "%s/lx.bin", d);
  tf_write_file(plain, "four", 4);
  HANDLE h = CreateFileA(tagged, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
  BOOL ok = FALSE;
  if (h != INVALID_HANDLE_VALUE) {
    DWORD wrote = 0;
    WriteFile(h, "ten bytes!", 10, &wrote, NULL);
    struct {
      DWORD tag;
      WORD len, reserved;
      BYTE data[8];
    } rp;
    memset(&rp, 0, sizeof rp);
    rp.tag = 0xA000001D; /* IO_REPARSE_TAG_LX_SYMLINK */
    rp.len = sizeof rp.data;
    rp.data[0] = 2; /* its version */
    DWORD got = 0;
    ok = DeviceIoControl(h, FSCTL_SET_REPARSE_POINT, &rp, (DWORD)sizeof rp, NULL, 0, &got, NULL);
    CloseHandle(h);
  }
  if (!ok) {
    printf("  links: this file system refused the tag (%lu): not checked\n", (unsigned long)GetLastError());
    rmrf(d);
    return;
  }
  const long long bytes = tf__dir_bytes(d);
  const int gone = tf__remove_tree(d) == 0;
  CHECK(bytes == 4 && gone, "reference: a name surrogate tag is a link: not counted (%lld of 4 bytes) and removed itself (%s)", bytes, gone ? "yes" : "no");
}
#endif

static int t_reference(const char *nowait, const char *vectors, const char *work) {
  TfJson *fx = flow_setup(nowait);
  if (!fx) return 2;
  if (!tf_json_get(fx, "ref_packs")) {
    fprintf(stderr, "reference: the fixture has no reference packs (make_flow40.py --contexts)\n");
    tf_json_free(fx);
    return 2;
  }
  g_ref_route = ref_route;
  tf__download_pause_ms = 1;
  ref_config_checks();
  ref_fetch_and_read(vectors, work);
  ref_bad(work, "ref_config_gzsha", "pack_mismatch", "download", "hash", 0, -1);
  ref_bad(work, "ref_config_sha", "pack_mismatch", "download", "hash", 0, -1);
  ref_bad(work, "ref_config_size", "pack_mismatch", "download", "hash", 0, -1);
  ref_bad(work, "ref_config_tokens", "pack_mismatch", "verify", "incompatible", 0, 0);
  ref_bad(work, "ref_config_hdr", "pack_mismatch", "verify", "incompatible", 0, -1);
  ref_bad(work, "ref_config_magic", "pack_mismatch", "verify", "invalid", 0, -1);
  /* every host refuses: pack_download with the download's reason and status */
  fake_reset(LEASE_OK);
  g_f.fail_url = "/reference/";
  g_f.fail_status = 503;
  ref_bad(work, "ref_config", "pack_download", "download", "http", 503, 0);
  fake_reset(LEASE_OK);
  /* a `reference` that is not well formed names no pack: words() has none (config names none, none stored) */
  {
    char w[1100];
    snprintf(w, sizeof w, "%s/warsh", work);
    rmrf(w);
    ref_counts_reset();
    TfClient *c = NULL;
    TfModel *m = ref_model(w, "ref_config_warsh", &c);
    TfReference *r = m ? tf_model_reference(m) : NULL;
    TfReferenceWords ws;
    const int rc = r ? tf_reference_words(r, 1, 1, &ws) : -1;
    CHECK(rc == TF_ERR_REFERENCE_MISSING && ref_cause_is("pack_mismatch", "verify", "missing") && ref_requests == 0,
          "reference: a reference object that is not well formed names no pack (%s, %s)", tf_error_name(rc), ref_cause_text());
    if (m) tf_model_close(m);
    if (c) tf_client_destroy(c);
  }
  ref_hosts(vectors, work);
  ref_destroy_cancels(work);
  ref_two_fetches(vectors, work);
  ref_no_link_followed(vectors, work);
  ref_nomem_keeps_records(vectors, work);
  ref_causes(vectors, work);
  ref_hedge_not_here(vectors, work);
  ref_other_build(vectors, work);
  ref_step6_keeps(vectors, work);
  ref_step6_read_errors(vectors, work);
  ref_nolen(vectors, work);
  ref_nolen_reset = 1;
  ref_nolen(vectors, work); /* the same answer cut by a reset */
  ref_nolen_reset = 0;
#ifdef _WIN32
  ref_reparse_not_link(work);
  ref_surrogate_is_link(work);
#endif
  tf__download_pause_ms = 1000;
  g_ref_route = NULL;
  g_f.cfg = NULL;
  tf_json_free(fx);
  return done("reference");
}

/* 43.8 items 1 to 3 and 6 on the whole pack (a file on disk, no request) */
static int t_reference_pack(const char *nowait, const char *pack, const char *vectors, const char *work) {
  TfJson *fx = flow_setup(nowait);
  TfJson *idx = load_json(vectors, "index.json");
  if (!fx || !idx) return 2;
  const TfJson *pk = tf_json_get(idx, "pack");
  char *bytes = NULL;
  size_t n = 0;
  uint8_t h[32];
  char hx[65] = "";
  if (!tf_read_file(pack, &bytes, &n)) {
    tf_sha256(bytes, n, h);
    tf_hex_encode(h, 32, hx);
  }
  CHECK(bytes && (long long)n == N(pk, "size") && !strcmp(hx, S(pk, "sha256")), "reference pack: %s is the pack of 43.2 (%s)", pack, hx);
  char w[1100], d[1300], f[1400];
  snprintf(w, sizeof w, "%s/full", work);
  rmrf(w);
  fake_reset(LEASE_OK);
  g_f.cfg = NULL; /* a config that names no pack: the stored pack for the model's tokens is in force */
  TfClient *c = NULL;
  TfModel *m = NULL;
  snprintf(d, sizeof d, "%s/reference/hafs/%s", w, hx);
  snprintf(f, sizeof f, "%s/expected_tj3.zfx", d);
  if (bytes && !tf_mkdirs(d) && !tf_write_file(f, bytes, n)) m = ref_model(w, NULL, &c);
  free(bytes);
  TfReference *r = m ? tf_model_reference(m) : NULL;
  CHECK(r != NULL, "reference pack: the Model has reference data");
  const TfJson *vec = tf_json_get(idx, "vectors");
  for (int i = 0; r && vec && i < vec->n; ++i) ref_check_ayah(r, vectors, (int)N(&vec->kids[i], "surah"), (int)N(&vec->kids[i], "ayah"), "reference pack");
  CHECK(vec && vec->n == 41, "reference pack: 41 vector files (%d)", vec ? vec->n : 0);
  const char *const *names = NULL;
  int count = 0;
  const TfJson *want = tf_json_get(idx, "names");
  int ok = r && !tf_reference_names(r, &names, &count) && want && count == want->n;
  for (int i = 0; ok && i < count; ++i) ok = !strcmp(names[i], tf_json_str(&want->kids[i]));
  CHECK(ok, "reference pack: names are index.json's (%d)", count);
  /* item 6: every ayah's record, in reading order, each with its LF */
  TfSha256 sc;
  tf_sha256_init(&sc);
  unsigned long long fnv = 1469598103934665603ULL;
  long long total = 0;
  int read = 0;
  for (int s = 1; r && s <= 114; ++s)
    for (int a = 1; a <= tf__ayah_count(s); ++a) {
      TfReferenceWords ws;
      TfReferenceCrossAyah x;
      if (tf_reference_words(r, s, a, &ws) || tf_reference_cross_ayah(r, s, a, &x)) continue;
      char *j = ref_canonical(s, a, &ws, &x);
      const size_t jn = strlen(j);
      tf_sha256_update(&sc, j, jn);
      for (size_t k = 0; k < jn; ++k) fnv = (fnv ^ (unsigned char)j[k]) * 1099511628211ULL;
      total += (long long)jn;
      free(j);
      read++;
    }
  tf_sha256_final(&sc, h);
  tf_hex_encode(h, 32, hx);
  char fx16[17];
  snprintf(fx16, sizeof fx16, "%016llx", fnv);
  const TfJson *all = tf_json_get(idx, "all_ayahs");
  CHECK(read == 6236 && total == N(all, "bytes") && !strcmp(hx, S(all, "sha256")) && !strcmp(fx16, S(all, "fnv1a64")),
        "reference pack: all %d records are all_ayahs (%lld bytes, %s, %s)", read, total, hx, fx16);
  if (m) tf_model_close(m);
  if (c) tf_client_destroy(c);
  tf_json_free(idx);
  tf_json_free(fx);
  return done("reference_pack");
}
