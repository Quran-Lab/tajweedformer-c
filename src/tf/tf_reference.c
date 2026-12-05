/* Reference data (SPEC 13.7): the expected units of each ayah, as DATA. An optional file of the build (manifest role
 * `reference`), downloaded only when the app asks. The accessor is a lookup: surah and ayah in, the unit ids and
 * their words out. The SDK never aligns them, never compares them with a take and never reads them itself.
 *
 * SDK 4.0: the file is encrypted like the weights. tf_reference_fetch downloads its CDN form and the Core installs it.
 * The Core installs beside an open model, except a file that model reads now or later (qlcore.h qlc_install, spec fix
 * 16): the reference data of the open model's own build is one, so the Model's engine is closed for the fetch and
 * opened again at the next read, which is when the Core sees the file. 4.1.0: while a take runs the download goes on
 * all the same; only the install waits, and is done at the take's end (the call says TF_ERR_SESSION_OPEN, "not now":
 * never a failed download, never an error report). tf_reference_units asks the Core (qlc_reference_expected, R3), which reads the table at
 * its first ask with the lease (as SDK 3.x read it on first use) from the open engine; that first ask can need a
 * connection (no valid lease) or find the file refused (a changed byte), and a later ask tries again. The units and
 * the word of each unit are 3.x's (a word bar belongs to the word before it), kept per ayah until the Model closes.
 *
 * 4.1.0: the whole table as one public file, the reference pack. The signed
 * config names it (`reference`, 43.3); tf_reference_fetch downloads it once for the install from the models hosts, with
 * no key and no token (16.x's resumes, 28.4's failover, a 404 asks the next host), checks the served bytes, inflates
 * them into the open reader of the engine (src/reader/reference.c, vendored) with every section kept, checks the plain
 * bytes and the header's tokens, and writes the table to <storage>/reference/<riwaya>/<sha256>/expected_tj3.zfx; every
 * other pack folder of the riwaya goes (43.4.2). tf_client_remove_models and the evictions of model builds never touch
 * <storage>/reference. The pack in force (43.4.1, contract 7040f8e) is the one the config in force names when it is stored
 * and names the model's tokens, else a stored pack for the model's tokens (checked against a signed config when it was
 * stored, so trusted offline; it serves the build in use while the config names a pending new build's pack). The records of
 * tf_reference_words, tf_reference_cross_ayah and tf_reference_names come from the pack in force only, read at their
 * first call with ZF_TAJWEED_REFERENCE_ALL and kept until the Model closes (43.4.3); tf_reference_units reads the
 * build's own table when it is on the device, else the pack (opened without the option). */
#ifndef _CRT_SECURE_NO_WARNINGS
#define _CRT_SECURE_NO_WARNINGS
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "tf_internal.h"
#include "tf_thread.h"
#include "zf_tajweed.h"

#define QURAN_AYAHS 6236
#define PACK_FILE "expected_tj3.zfx"
#define PACK_MAX (64LL * 1024 * 1024) /* 43.3: a size above 64 MiB names no pack */

static const TfJson *entry(const TfReference *r) { return r ? tf__model_role_entry(r->m, "reference") : NULL; }
/* the build's own table (its device form) is on this device */
static int own_downloaded(const TfReference *r) { return r && tf__model_entry_installed(r->m, entry(r)); }

/* ------------------------------------------------------------------ 43.3: the config's `reference` */
static int hex64(const char *s) {
  if (!s || strlen(s) != 64) return 0;
  for (const char *p = s; *p; ++p)
    if (!((*p >= '0' && *p <= '9') || (*p >= 'a' && *p <= 'f'))) return 0;
  return 1;
}
static int size_of(const TfJson *v, long long *out) {
  if (!v || v->type != TJ_NUM || v->num < 1 || v->num > (double)PACK_MAX || v->num != (double)(long long)v->num) return 0;
  *out = (long long)v->num;
  return 1;
}
int tf__reference_config_pack(const char *config_json, TfRefPack *out) {
  memset(out, 0, sizeof *out);
  TfJson *j = config_json ? tf_json_parse(config_json, strlen(config_json), NULL) : NULL;
  const TfJson *r = tf_json_get(j, "reference");
  int ok = r && r->type == TJ_OBJ;
  const char *riwaya = ok ? tf_json_str(tf_json_get(r, "riwaya")) : NULL, *path = ok ? tf_json_str(tf_json_get(r, "path")) : NULL;
  const char *sha = ok ? tf_json_str(tf_json_get(r, "sha256")) : NULL, *gz = ok ? tf_json_str(tf_json_get(r, "gz_sha256")) : NULL;
  const char *tok = ok ? tf_json_str(tf_json_get(r, "tokens_sha256")) : NULL;
  ok = ok && riwaya && !strcmp(riwaya, "hafs") && hex64(sha) && hex64(gz) && hex64(tok) && path && size_of(tf_json_get(r, "size"), &out->size) &&
       size_of(tf_json_get(r, "gz_size"), &out->gz_size);
  if (ok) {
    snprintf(out->path, sizeof out->path, "/reference/%s/%s/" PACK_FILE ".gz", riwaya, sha);
    ok = !strcmp(path, out->path); /* exactly /reference/<riwaya>/<sha256>/expected_tj3.zfx.gz with those values */
  }
  if (ok) {
    snprintf(out->riwaya, sizeof out->riwaya, "%s", riwaya);
    snprintf(out->sha256, sizeof out->sha256, "%s", sha);
    snprintf(out->gz_sha256, sizeof out->gz_sha256, "%s", gz);
    snprintf(out->tokens_sha256, sizeof out->tokens_sha256, "%s", tok);
  } else {
    memset(out, 0, sizeof *out);
  }
  tf_json_free(j);
  return ok;
}

/* ------------------------------------------------------------------ the stored packs */
/* the model's tokens: the signed manifest's tokens_sha256, as 32 bytes; 0, or -1 when it has none */
static int model_tokens(TfModel *m, uint8_t out[32]) {
  const char *t = tf_json_str(tf_json_get(tf__model_manifest(m), "tokens_sha256"));
  char low[65];
  if (!t || strlen(t) != 64) return -1;
  for (int i = 0; i < 65; ++i) low[i] = (char)(t[i] >= 'A' && t[i] <= 'F' ? t[i] - 'A' + 'a' : t[i]);
  return tf_hex_decode(low, out, 32) ? -1 : 0;
}
static int tokens_are(const char *hex, const uint8_t tok[32]) {
  uint8_t b[32];
  return hex64(hex) && !tf_hex_decode(hex, b, 32) && !memcmp(b, tok, 32);
}
/* <storage>/reference/<riwaya>[/<sha256>[/expected_tj3.zfx]]; the caller frees */
static char *pack_path(TfClient *c, const char *riwaya, const char *sha, int file) {
  const char *d = tf__client_dir(c);
  if (!d) return NULL;
  const size_t n = strlen(d) + 200;
  char *p = (char *)malloc(n);
  if (!p) return NULL;
  if (!sha) snprintf(p, n, "%s/reference/%s", d, riwaya);
  else snprintf(p, n, "%s/reference/%s/%s%s", d, riwaya, sha, file ? "/" PACK_FILE : "");
  return p;
}
static long long size_at(const char *path) {
  FILE *f = path ? fopen(path, "rb") : NULL;
  if (!f) return -1;
  long long n = -1;
  if (!fseek(f, 0, SEEK_END)) n = (long long)ftell(f);
  fclose(f);
  return n;
}
/* the named pack is stored (its table, at its size) */
static int named_stored(TfClient *c, const TfRefPack *p) {
  char *f = pack_path(c, p->riwaya, p->sha256, 1);
  const int yes = f && size_at(f) == p->size;
  free(f);
  return yes;
}
/* a stored pack whose header names these tokens (bytes 72 to 103 of the table): 1 and its SHA-256 (the folder's name) */
static int stored_for(TfClient *c, const uint8_t tok[32], char sha[65]) {
  char *dir = pack_path(c, "hafs", NULL, 0);
  char (*names)[256] = dir ? (char (*)[256])malloc(64 * 256) : NULL;
  const int n = names ? tf__list_dir(dir, names, 64) : 0;
  int found = 0;
  for (int i = 0; i < n && !found; ++i) {
    if (!hex64(names[i])) continue;
    char *f = pack_path(c, "hafs", names[i], 1);
    FILE *fp = f ? fopen(f, "rb") : NULL;
    unsigned char h[104];
    if (fp && fread(h, 1, sizeof h, fp) == sizeof h && !memcmp(h + 72, tok, 32)) {
      snprintf(sha, 65, "%s", names[i]);
      found = 1;
    }
    if (fp) fclose(fp);
    free(f);
  }
  free(names);
  free(dir);
  return found;
}

/* ------------------------------------------------------------------ 43.7: the errors */
/* TF_ERR_REFERENCE_MISSING with the cause of 43.7 (error_code pack_download or pack_mismatch) */
static int pack_error(const char *code, const char *stage, const char *reason, int status, const char *detail) {
  const int rc = tf__fail(TF_ERR_REFERENCE_MISSING, "%s", detail);
  tf__cause_now(rc, stage, reason, status, NULL, code);
  return rc;
}
static int no_pack(void) {
  return pack_error("pack_mismatch", "verify", "missing", 0, "the signed config names no reference pack and none is on this device");
}

/* The pack in force for the Model (43.4.1): 0 and its table's path (the caller frees) and SHA-256, else the error of
 * 43.7 (not raised). */
static int in_force(TfReference *r, char **file, char sha[65]) {
  *file = NULL;
  uint8_t tok[32];
  TfClient *c = tf__model_client_hold(r->m);
  if (!c || model_tokens(r->m, tok)) {
    tf__client_unhold(c);
    return no_pack(); /* a folder opened by hand: no storage of an install */
  }
  TfRefPack p;
  const int named = tf__client_reference_pack(c, &p) == 1;
  int rc = 0;
  /* contract 7040f8e: the named pack only when it names the model's tokens; else the stored pack with the model's tokens
   * (a new build pending under section 44 has its own pack named, the build in use keeps its own) */
  if (named && tokens_are(p.tokens_sha256, tok) && named_stored(c, &p)) {
    *file = pack_path(c, p.riwaya, p.sha256, 1);
    snprintf(sha, 65, "%s", p.sha256);
  } else if (stored_for(c, tok, sha)) {
    *file = pack_path(c, "hafs", sha, 1);
  } else if (named && tokens_are(p.tokens_sha256, tok)) {
    rc = pack_error("pack_download", "verify", "missing", 0, "the reference pack is not on this device: call tf_reference_fetch first");
  } else if (named) {
    rc = pack_error("pack_mismatch", "verify", "incompatible", 0, "the reference pack the config names is for other tokens than this model's");
  } else {
    rc = no_pack();
  }
  tf__client_unhold(c);
  if (!rc && !*file) rc = tf__fail(TF_ERR_ENGINE_FAILED, "out of memory");
  return rc;
}

/* 43.4.1: a pack names the Model's tokens (the config in force names one, or one is stored) */
int tf__reference_present(TfModel *m) {
  uint8_t tok[32];
  TfClient *c = tf__model_client_hold(m);
  int yes = 0;
  if (c && !model_tokens(m, tok)) {
    TfRefPack p;
    char sha[65];
    yes = (tf__client_reference_pack(c, &p) == 1 && tokens_are(p.tokens_sha256, tok)) || stored_for(c, tok, sha);
  }
  tf__client_unhold(c);
  return yes;
}

/* 43.4.1: the pack in force for the model is stored (the named pack when it names the model's tokens,
 * else a stored pack with the model's tokens), so this and tf_reference_fetch agree; or the config names no pack and the
 * build's own table is here */
int tf_reference_is_downloaded(const TfReference *r) {
  if (!r) return 0;
  TfClient *c = tf__model_client_hold(r->m);
  if (!c) return own_downloaded(r);
  TfRefPack p;
  const int named = tf__client_reference_pack(c, &p);
  uint8_t tok[32];
  char sha[65];
  const int have_tok = !model_tokens(r->m, tok);
  int yes;
  if (named == 1 && have_tok && tokens_are(p.tokens_sha256, tok)) yes = named_stored(c, &p);
  else if (named == 1) yes = have_tok && stored_for(c, tok, sha);
  else yes = own_downloaded(r) || (have_tok && stored_for(c, tok, sha));
  tf__client_unhold(c);
  return yes;
}

/* ------------------------------------------------------------------ 43.4.2: the fetch of the pack */
typedef struct {
  TfSha256 sha;
  ZfTajweedReferenceBuilder *b;
  unsigned char *buf; /* the plain table, written whole at the end (atomically) */
  long long n, cap;
} Inflow;
static void inflow(void *user, const void *p, size_t n) {
  Inflow *f = (Inflow *)user;
  if (f->n + (long long)n <= f->cap) memcpy(f->buf + f->n, p, n);
  f->n += (long long)n;
  tf_sha256_update(&f->sha, p, n);
  if (f->b) zf_tajweed_reference_build_put(f->b, p, n);
}
/* step 6: every other pack folder of the riwaya goes when it is positively known to be for no build on
 * the device: its table's header read, and naming the fetched pack's tokens (replaced by it) or tokens no build on the
 * device has (each build's manifest read). A pack whose table cannot be read, or any pack while a build's tokens are not
 * known, stays; so does a folder that is not a pack's (its name not a SHA-256). A folder with no table at all (a download
 * the fetch left) goes */
static void others_go(TfClient *c, const char *riwaya, const char *keep, const uint8_t tok[32]) {
  char *dir = pack_path(c, riwaya, NULL, 0);
  char (*names)[256] = dir ? (char (*)[256])malloc(64 * 256) : NULL;
  const int n = names ? tf__list_dir(dir, names, 64) : 0;
  unsigned char builds[16][32];
  const int nb = n > 1 ? tf__store_build_tokens(c, builds, 16) : 0;
  for (int i = 0; i < n; ++i) {
    if (!strcmp(names[i], keep) || !hex64(names[i])) continue;
    char *sub = tf_path_join(dir, names[i]), *f = pack_path(c, riwaya, names[i], 1);
    int goes = 0;
    if (sub && f && !tf_file_exists(f)) {
      goes = 1; /* no table: nothing stored there */
    } else if (sub && f) {
      FILE *fp = fopen(f, "rb");
      unsigned char h[104];
      if (fp && fread(h, 1, sizeof h, fp) == sizeof h) {
        if (!memcmp(h + 72, tok, 32)) {
          goes = 1; /* the fetched pack's tokens: replaced by it */
        } else if (nb >= 0) {
          int used = 0;
          for (int b = 0; b < nb && !used; ++b) used = !memcmp(h + 72, builds[b], 32);
          goes = !used;
        }
      }
      if (fp) fclose(fp);
    }
    if (goes) tf__remove_tree(sub);
    free(f);
    free(sub);
  }
  free(names);
  free(dir);
}
/* the pack's folder goes when it holds nothing (a failed fetch stores nothing; a partial download it keeps for the next
 * fetch's resume stays) */
static void dir_drop_if_empty(const char *dir) {
  if (dir) tf__remove_empty_dir(dir);
}
/* the fetches of the process, one at a time: a second one waits, then finds the pack stored (no request) */
static TfMutex g_fetch_lock;
static volatile long g_fetch_lock_state; /* 0, 1 (being made), 2 (ready) */
static void fetch_lock(int on) {
  if (__atomic_load_n(&g_fetch_lock_state, __ATOMIC_ACQUIRE) != 2) {
    long want = 0;
    if (__atomic_compare_exchange_n(&g_fetch_lock_state, &want, 1, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
      tf_mutex_init(&g_fetch_lock);
      __atomic_store_n(&g_fetch_lock_state, 2, __ATOMIC_RELEASE);
    }
    while (__atomic_load_n(&g_fetch_lock_state, __ATOMIC_ACQUIRE) != 2) {
    }
  }
  if (on) tf_mutex_lock(&g_fetch_lock);
  else tf_mutex_unlock(&g_fetch_lock);
}
static int pack_fetch_locked(TfClient *c, TfReference *r, const TfRefPack *p);
static int pack_fetch(TfClient *c, TfReference *r, const TfRefPack *p) {
  fetch_lock(1);
  const int rc = pack_fetch_locked(c, r, p);
  fetch_lock(0);
  return rc;
}
static int pack_fetch_locked(TfClient *c, TfReference *r, const TfRefPack *p) {
  uint8_t tok[32];
  if (model_tokens(r->m, tok))
    return pack_error("pack_mismatch", "verify", "incompatible", 0, "the reference pack the config names is for other tokens than this model's");
  if (!tokens_are(p->tokens_sha256, tok)) {
    /* contract 7040f8e (43.4.2): a pack named for another build's tokens fetches nothing for this model: stored, when a
     * pack with its tokens is (the pack in force), else pack_mismatch verify/incompatible */
    char sha[65];
    if (stored_for(c, tok, sha)) return 0;
    return pack_error("pack_mismatch", "verify", "incompatible", 0, "the reference pack the config names is for other tokens than this model's");
  }
  if (named_stored(c, p)) return 0; /* here: no request */
  char *dir = pack_path(c, p->riwaya, p->sha256, 0), *file = pack_path(c, p->riwaya, p->sha256, 1);
  char *gz = dir ? tf_path_join(dir, PACK_FILE ".gz") : NULL;
  char folder[160];
  snprintf(folder, sizeof folder, "/reference/%s/%s/", p->riwaya, p->sha256);
  int rc = 0;
  if (!dir || !file || !gz) rc = tf__fail(TF_ERR_ENGINE_FAILED, "out of memory");
  else if (tf_mkdirs(dir)) rc = pack_error("pack_download", "download", "storage", 0, "the reference pack's folder cannot be made");
  /* steps 1 and 2: the served bytes, gz_size long with gz_sha256 (the downloader checks both) */
  if (!rc) {
    /* the Client's cancel ends it (tf_client_destroy) */
    const int d = tf__download_public(tf__client_endpoints(c), folder, PACK_FILE ".gz", p->gz_size, p->gz_sha256, gz, tf__client_cancel_flag(c));
    if (d) {
      const char *why = tf__cause_reason();
      char reason[33];
      snprintf(reason, sizeof reason, "%s", *why ? why : "network");
      int status = tf__cause_status();
      tf__clear_error();
      /* 43.7's reasons only (24.3's of a download): a 2xx that is not the file asked for (invalid_answer: another length,
       * no body, a captive portal's page) is a fetch that could not get its bytes, pack_download
       * download/http with the answer's status: nothing of it was written, and no security signal. Only bytes of the
       * pinned length that do not check are pack_mismatch download/hash (24.9's signal). A cancel is aborted; any other
       * reason of the downloader's is http when an answer came, else network */
      static const char *const k437[] = {"network", "connect_timeout", "timeout", "http", "rate_limited", "refused", "redirect", "storage", "quota", "aborted"};
      int known = 0;
      for (size_t i = 0; i < sizeof k437 / sizeof k437[0]; ++i) known |= !strcmp(reason, k437[i]);
      if (!strcmp(reason, "cancelled")) snprintf(reason, sizeof reason, "%s", "aborted"), known = 1;
      const int wrong_answer = !strcmp(reason, "invalid_answer");
      if (wrong_answer) snprintf(reason, sizeof reason, "%s", "http"), known = 1;
      if (!known && strcmp(reason, "hash")) snprintf(reason, sizeof reason, "%s", status > 0 ? "http" : "network");
      if (!strcmp(reason, "network")) status = 0;
      /* only what this fetch made goes (never the folder: a table stored there stays) */
      if (!wrong_answer && (d == TF_ERR_CHECKSUM_MISMATCH || !strcmp(reason, "hash"))) {
        rc = pack_error("pack_mismatch", "download", "hash", 0, "the reference pack's bytes are not the ones the config names");
        remove(gz);
      } else {
        rc = pack_error("pack_download", "download", reason, status, "the reference pack could not be downloaded");
      }
      dir_drop_if_empty(dir); /* a partial file stays for the next fetch's resume; else nothing */
    }
  }
  /* steps 3 and 4: inflated to at most size + 1 bytes, size long with sha256, taken by the open reader with every section,
   * its header naming tokens_sha256 */
  Inflow f;
  memset(&f, 0, sizeof f);
  if (!rc) {
    tf_sha256_init(&f.sha);
    f.cap = p->size;
    f.buf = (unsigned char *)malloc((size_t)p->size);
    f.b = f.buf ? zf_tajweed_reference_build_begin((size_t)p->size, ZF_TAJWEED_REFERENCE_ALL) : NULL;
    if (!f.buf || !f.b) rc = tf__fail(TF_ERR_ENGINE_FAILED, "out of memory");
  }
  if (!rc) {
    const int g = tf_gunzip_sink(gz, (unsigned long long)p->size, inflow, &f);
    uint8_t got[32], want[32];
    tf_sha256_final(&f.sha, got);
    const char *err = NULL;
    ZfTajweedReference *z = zf_tajweed_reference_build_end(f.b, &err);
    f.b = NULL;
    if (g || f.n != p->size || tf_hex_decode(p->sha256, want, 32) || memcmp(got, want, 32))
      rc = pack_error("pack_mismatch", "download", "hash", 0, "the reference pack's bytes are not the ones the config names");
    else if (!z) rc = pack_error("pack_mismatch", "verify", "invalid", 0, "the reference pack is not a table the reader takes");
    else if (memcmp(zf_tajweed_reference_tokens_sha256(z), tok, 32))
      rc = pack_error("pack_mismatch", "verify", "incompatible", 0, "the reference pack's table names other tokens than this model's");
    zf_tajweed_reference_close(z);
    if (rc) {
      remove(gz); /* nothing is stored */
      dir_drop_if_empty(dir);
    }
  }
  if (f.b) zf_tajweed_reference_build_abort(f.b);
  /* step 5: the plain table, written to a temporary file in its folder and renamed; step 6: every other pack goes */
  if (!rc && tf_write_file_sync(file, f.buf, (size_t)p->size)) {
    rc = pack_error("pack_download", "download", "storage", 0, "the reference pack cannot be written");
    remove(gz);
    dir_drop_if_empty(dir);
  }
  free(f.buf);
  if (!rc) {
    remove(gz);
    others_go(c, p->riwaya, p->sha256, tok);
  }
  free(gz);
  free(file);
  free(dir);
  return rc;
}

int tf_reference_fetch(TfReference *r) {
  tf__clear_error();
  if (!r) return tf__raise(tf__fail(TF_ERR_INVALID_ARGUMENT, "no reference data"));
  /* 4.1.0 (43.4.2): a pack named by the config in force is what the fetch gets, once for the install */
  {
    TfClient *c = tf__model_client_hold(r->m);
    TfRefPack p;
    if (c && tf__client_reference_pack(c, &p) == 1) {
      tf__app_call++; /* its failure reaches the app (24.1) */
      const int rc = pack_fetch(c, r, &p);
      tf__app_call--;
      tf__client_unhold(c);
      return rc ? tf__raise(rc) : 0;
    }
    tf__client_unhold(c);
  }
  /* no pack named: the pack in force (a stored pack with the model's tokens) stored, nothing to fetch and no request, also
   * for a build that ships its own table */
  {
    TfClient *c = tf__model_client_hold(r->m);
    uint8_t tok[32];
    char sha[65];
    const int stored = c && !model_tokens(r->m, tok) && stored_for(c, tok, sha);
    tf__client_unhold(c);
    if (stored) return 0;
  }
  /* else the build's own table, as before; a build without one has nothing to fetch, and only a stored pack for its tokens
   * serves it */
  if (!entry(r)) {
    char *file = NULL, sha[65];
    const int rc = in_force(r, &file, sha);
    free(file);
    return rc ? tf__raise(rc) : 0;
  }
  if (own_downloaded(r)) return 0;
  /* 4.1.0: downloaded during a take, its install owed: while a take runs, not now, with no request (an app that asks again
   * at once asked the network at each call before); with none running, installed now */
  if (tf__model_install_owed(r->m)) {
    if (tf__model_take_running(r->m)) return tf__raise(tf__fail(TF_ERR_SESSION_OPEN, "the reference data is downloaded; it is installed when the take ends"));
    tf__model_install_owed_now(r->m);
    if (own_downloaded(r)) return 0;
  }
  TfClient *c = tf__model_client_hold(r->m);
  if (!c) return tf__raise(tf__fail(TF_ERR_REFERENCE_MISSING, NULL)); /* a folder opened by hand: nothing to download from */
  /* the engine closed so the Core installs a file it reads; 4.1.0: a take that holds it (TF_ERR_SESSION_OPEN) keeps the
   * engine open and only the install waits */
  int rc = tf__model_engine_release(r->m);
  if (rc && rc != TF_ERR_SESSION_OPEN) {
    tf__client_unhold(c);
    return tf__raise(rc);
  }
  tf__clear_error();
  tf__app_call++; /* its failure reaches the app (24.1) */
  rc = tf__store_fetch_role(c, r->m, NULL, "reference");
  tf__app_call--;
  tf__client_unhold(c);
  if (!rc) tf__model_owe_install(r->m, 0);
  if (rc == TF__ERR_NOT_NOW) {
    /* here and checked, installed at the take's end (tf__model_installs_owed): not now, and nothing failed */
    tf__model_owe_install(r->m, 1);
    tf__clear_error();
    return tf__raise(tf__fail(TF_ERR_SESSION_OPEN, "the reference data is downloaded; it is installed when the take ends"));
  }
  if (rc || !own_downloaded(r)) {
    /* the app is told the reference data is missing; the report names why (the download's cause, when one failed) */
    if (rc) tf__cause_force();
    else tf__clear_error();
    return tf__raise(tf__fail(TF_ERR_REFERENCE_MISSING, NULL));
  }
  return 0;
}

/* ------------------------------------------------------------------ 43.4.3: reading the pack */
/* The pack in force opened (with every section when all), kept with the Model: 0, or the error (not raised). A pack
 * read once stays until the Model closes; one opened without the sections is opened again with them when a record is
 * asked for (the units it gave were copied, so nothing points into it). */
int tf__reference_read_fail_test; /* tests: the stored pack's bytes cannot be read */
static int pack_open(TfReference *r, int all) {
  if (r->pack && (r->pack_all || !all)) return 0;
  char *file = NULL, sha[65];
  int rc = in_force(r, &file, sha);
  if (rc) return rc;
  char *bytes = NULL;
  size_t n = 0;
  if (tf__reference_read_fail_test || tf_read_file(file, &bytes, &n)) {
    /* 43.7: stored, and the reader cannot take it (verify/invalid; never verify/missing, which says none is named or
     * stored). Kept: a read that fails may be the moment's */
    free(file);
    return pack_error("pack_mismatch", "verify", "invalid", 0, "the reference pack on this device cannot be read");
  }
  uint8_t got[32], want[32], tok[32];
  tf_sha256(bytes, n, got);
  if (tf_hex_decode(sha, want, 32) || memcmp(got, want, 32)) {
    /* a stored pack that changed: it goes, and the next tf_reference_fetch downloads it again */
    free(bytes);
    remove(file);
    free(file);
    return pack_error("pack_mismatch", "verify", "invalid", 0, "the reference pack on this device is damaged");
  }
  free(file);
  const char *err = NULL;
  ZfTajweedReference *z = zf_tajweed_reference_open_memory_with(bytes, n, all ? ZF_TAJWEED_REFERENCE_ALL : 0, &err);
  free(bytes);
  if (!z) return pack_error("pack_mismatch", "verify", "invalid", 0, "the reference pack is not a table the reader takes");
  if (model_tokens(r->m, tok) || memcmp(zf_tajweed_reference_tokens_sha256(z), tok, 32)) {
    zf_tajweed_reference_close(z);
    return pack_error("pack_mismatch", "verify", "incompatible", 0, "the reference pack's table names other tokens than this model's");
  }
  if (r->pack) zf_tajweed_reference_close((ZfTajweedReference *)r->pack);
  r->pack = z;
  r->pack_all = all;
  snprintf(r->pack_sha, sizeof r->pack_sha, "%s", sha);
  return 0;
}

/* the index of an ayah in reading order, or -1 (with TF_ERR_INVALID_ARGUMENT set) for one the Quran does not have */
static int ayah_at(int surah, int ayah) {
  const int ayahs = tf__ayah_count(surah);
  if (!ayahs) {
    tf__fail(TF_ERR_INVALID_ARGUMENT, "surah %d is not 1 to 114", surah);
    return -1;
  }
  if (ayah < 1 || ayah > ayahs) {
    tf__fail(TF_ERR_INVALID_ARGUMENT, "ayah %d is not inside surah %d (1 to %d)", ayah, surah, ayahs);
    return -1;
  }
  int at = ayah - 1;
  for (int s = 1; s < surah; ++s) at += tf__ayah_count(s);
  return at;
}

/* The records of one ayah, made at its first call and kept until the Model closes: every list in one block. */
struct TfRefRecords {
  TfReferenceWords words;
  TfReferenceCrossAyah cross;
};
static int make_records(TfReference *r, int surah, int ayah, struct TfRefRecords **out) {
  const ZfTajweedReference *z = (const ZfTajweedReference *)r->pack;
  const int *units = NULL, *wou = NULL;
  int nw = 0;
  const int n = zf_tajweed_reference_units(z, surah, ayah, &units, &wou, &nw);
  const uint16_t *fl = NULL;
  if (n < 0 || nw < 1 || zf_tajweed_reference_unit_flags(z, surah, ayah, &fl) != n)
    return tf__fail(TF_ERR_INVALID_ARGUMENT, "the reference data has no ayah %d:%d", surah, ayah);
  const int nm = zf_tajweed_reference_madd(z, surah, ayah, NULL, 0);
  ZfTajweedReferenceMadd *md = (ZfTajweedReferenceMadd *)malloc(sizeof *md * (size_t)(nm > 0 ? nm : 1));
  int *off = (int *)malloc(sizeof(int) * (size_t)(nw + 1));
  if (!md || !off || nm < 0 || zf_tajweed_reference_madd(z, surah, ayah, md, nm) != nm) {
    free(md);
    free(off);
    return tf__fail(TF_ERR_ENGINE_FAILED, "out of memory");
  }
  /* each word's first unit; the word runs to the bar before the next word's first unit (the reader checked the shape) */
  for (int w = 0, k = 0; w < nw; ++w) {
    while (k < n && wou[k] < w) ++k;
    off[w] = k;
  }
  off[nw] = n + 1; /* the last word runs to the ayah's end */
  /* the sizes: forms and their units, the counts of the madd entries */
  int n_forms = 0, n_ints = 0, n_side[2] = {0, 0};
  for (int w = 0; w < nw; ++w) {
    const int nf = zf_tajweed_reference_word_forms(z, surah, ayah, w, NULL);
    for (int i = 0; i < nf; ++i) {
      ZfTajweedReferenceForm x;
      zf_tajweed_reference_form(z, surah, ayah, w, i, &x);
      n_ints += x.n_units;
    }
    n_forms += nf > 0 ? nf : 0;
  }
  for (int i = 0; i < nm; ++i)
    for (int k = 0; k < 8; ++k) n_ints += (int)(md[i].allowed >> k & 1u) + (int)(md[i].accepted >> k & 1u);
  for (int side = 0; side < 2; ++side) n_side[side] = zf_tajweed_reference_cross_ayah(z, surah, ayah, side, NULL, NULL, 0);
  if (n_side[0] < 0 || n_side[1] < 0) {
    free(md);
    free(off);
    return tf__fail(TF_ERR_INVALID_ARGUMENT, "the reference data has no ayah %d:%d", surah, ayah);
  }
  /* one block: the record, the words, the flags, the madd entries, the forms, the two sides, the ints */
  const size_t sz = sizeof(struct TfRefRecords) + sizeof(TfReferenceWord) * (size_t)nw + sizeof(TfReferenceUnitFlags) * (size_t)n +
                    sizeof(TfReferenceMadd) * (size_t)nm + sizeof(TfReferenceForm) * (size_t)(n_forms + n_side[0] + n_side[1]) +
                    sizeof(int) * (size_t)n_ints;
  unsigned char *blk = (unsigned char *)calloc(1, sz);
  if (!blk) {
    free(md);
    free(off);
    return tf__fail(TF_ERR_ENGINE_FAILED, "out of memory");
  }
  struct TfRefRecords *rec = (struct TfRefRecords *)blk;
  TfReferenceWord *words = (TfReferenceWord *)(rec + 1);
  TfReferenceUnitFlags *flags = (TfReferenceUnitFlags *)(words + nw);
  TfReferenceMadd *madd = (TfReferenceMadd *)(flags + n);
  TfReferenceForm *forms = (TfReferenceForm *)(madd + nm);
  TfReferenceForm *sides = forms + n_forms;
  int *ints = (int *)(sides + n_side[0] + n_side[1]);
  for (int k = 0; k < n; ++k) {
    const unsigned f = fl[k];
    flags[k].geminate = (f & ZF_TAJWEED_UNIT_GEMINATE) != 0;
    flags[k].qalqalah_site = (f & ZF_TAJWEED_UNIT_QALQALAH_SITE) != 0;
    flags[k].qalqalah = (int)ZF_TAJWEED_UNIT_QALQALAH(f);
    flags[k].ghunna = (int)ZF_TAJWEED_UNIT_GHUNNA(f);
    flags[k].tafkheem = (int)ZF_TAJWEED_UNIT_TAFKHEEM(f);
  }
  int mi = 0, fi = 0;
  for (int w = 0; w < nw; ++w) {
    TfReferenceWord *wd = &words[w];
    wd->index = w;
    wd->offset = off[w];
    wd->n_units = off[w + 1] - 1 - off[w];
    wd->units = units + off[w];
    wd->flags = flags + off[w];
    /* the word's madd entries (in unit order), each unit counted in the word */
    wd->madd = madd + mi;
    for (int i = 0; i < nm; ++i) {
      if (md[i].unit < off[w] || md[i].unit >= off[w] + wd->n_units) continue;
      TfReferenceMadd *e = &madd[mi++];
      e->unit = md[i].unit - off[w];
      e->madd_class = md[i].cls;
      e->kind = md[i].kind;
      e->allowed = ints;
      for (int k = 0; k < 8; ++k)
        if (md[i].allowed >> k & 1u) ints[e->n_allowed++] = k;
      ints += e->n_allowed;
      e->accepted = ints;
      for (int k = 0; k < 8; ++k)
        if (md[i].accepted >> k & 1u) ints[e->n_accepted++] = k;
      ints += e->n_accepted;
      e->canonical = md[i].canonical;
      e->madd_letter = md[i].madd_letter != 0;
      wd->n_madd++;
    }
    int stop = 0;
    const int nf = zf_tajweed_reference_word_forms(z, surah, ayah, w, &stop);
    wd->stoppable_after = stop != 0;
    wd->forms = forms + fi;
    for (int i = 0; i < nf; ++i) {
      ZfTajweedReferenceForm x;
      zf_tajweed_reference_form(z, surah, ayah, w, i, &x);
      TfReferenceForm *g = &forms[fi++];
      g->ibtida = x.ibtida != 0;
      g->waqf = x.waqf != 0;
      g->mode = x.mode;
      g->cross_ayah = x.cross_ayah != 0;
      g->wajh = x.wajh ? zf_tajweed_reference_name(z, x.wajh) : NULL;
      g->n_units = x.n_units;
      g->units = ints;
      for (int k = 0; k < x.n_units; ++k) ints[k] = x.units[k];
      ints += x.n_units;
    }
    wd->n_forms = nf > 0 ? nf : 0;
  }
  /* the two sides: copies of the word's cross-ayah forms (43.5.2), in its order */
  TfReferenceForm *at = sides;
  for (int side = 0; side < 2; ++side) {
    int word = 0, idx[256];
    const int k = zf_tajweed_reference_cross_ayah(z, surah, ayah, side, &word, idx, 256);
    const TfReferenceForm *first = at;
    for (int i = 0; i < k && i < 256 && word >= 0 && word < nw; ++i)
      if (idx[i] >= 0 && idx[i] < words[word].n_forms) *at++ = words[word].forms[idx[i]];
    if (side == 0) {
      rec->cross.previous = first;
      rec->cross.n_previous = (int)(at - first);
    } else {
      rec->cross.next = first;
      rec->cross.n_next = (int)(at - first);
    }
  }
  rec->words.n_words = nw;
  rec->words.words = words;
  free(md);
  free(off);
  *out = rec;
  return 0;
}

/* the records of an ayah, read from the pack in force: 0 and *out, or the error (raised) */
static int records(TfReference *r, int surah, int ayah, struct TfRefRecords **out) {
  const int at = ayah_at(surah, ayah); /* checked before any read */
  if (at < 0) return tf__raise(tf__error_code());
  int rc = pack_open(r, 1);
  if (rc) return tf__raise(rc);
  if (!r->rec && !(r->rec = (struct TfRefRecords **)calloc(QURAN_AYAHS, sizeof *r->rec))) return tf__raise(tf__fail(TF_ERR_ENGINE_FAILED, "out of memory"));
  if (!r->rec[at] && (rc = make_records(r, surah, ayah, &r->rec[at])) != 0) return tf__raise(rc);
  *out = r->rec[at];
  return 0;
}

int tf_reference_words(TfReference *r, int surah, int ayah, TfReferenceWords *out) {
  tf__clear_error();
  if (!r || !out) return tf__raise(tf__fail(TF_ERR_INVALID_ARGUMENT, "no reference data"));
  memset(out, 0, sizeof *out);
  struct TfRefRecords *rec = NULL;
  const int rc = records(r, surah, ayah, &rec);
  if (rc) return rc;
  *out = rec->words;
  return 0;
}

int tf_reference_cross_ayah(TfReference *r, int surah, int ayah, TfReferenceCrossAyah *out) {
  tf__clear_error();
  if (!r || !out) return tf__raise(tf__fail(TF_ERR_INVALID_ARGUMENT, "no reference data"));
  memset(out, 0, sizeof *out);
  struct TfRefRecords *rec = NULL;
  const int rc = records(r, surah, ayah, &rec);
  if (rc) return rc;
  *out = rec->cross;
  return 0;
}

int tf_reference_names(TfReference *r, const char *const **names, int *count) {
  tf__clear_error();
  if (!r || !names || !count) return tf__raise(tf__fail(TF_ERR_INVALID_ARGUMENT, "no reference data"));
  *names = NULL;
  *count = 0;
  const int rc = pack_open(r, 1);
  if (rc) return tf__raise(rc);
  if (!r->names) {
    const ZfTajweedReference *z = (const ZfTajweedReference *)r->pack;
    const int n = zf_tajweed_reference_name_count(z);
    r->names = (const char **)calloc((size_t)(n > 0 ? n : 1), sizeof *r->names);
    if (!r->names) return tf__raise(tf__fail(TF_ERR_ENGINE_FAILED, "out of memory"));
    for (int i = 0; i < n; ++i) r->names[i] = zf_tajweed_reference_name(z, i + 1); /* ids from 1 */
    r->n_names = n > 0 ? n : 0;
  }
  *names = r->names;
  *count = r->n_names;
  return 0;
}

void tf__reference_release(TfReference *r) {
  for (int i = 0; r->ids && i < QURAN_AYAHS; ++i) {
    free(r->ids[i]);
    free(r->word[i]);
  }
  free(r->ids);
  free(r->word);
  free(r->n);
  free(r->n_words);
  r->ids = r->word = NULL;
  r->n = r->n_words = NULL;
  for (int i = 0; r->rec && i < QURAN_AYAHS; ++i) free(r->rec[i]);
  free(r->rec);
  r->rec = NULL;
  free((void *)r->names);
  r->names = NULL;
  r->n_names = 0;
  if (r->pack) zf_tajweed_reference_close((ZfTajweedReference *)r->pack);
  r->pack = NULL;
  r->pack_all = 0;
}

/* ------------------------------------------------------------------ tf_reference_units */
/* the units of one ayah from the pack in force into the cache (43.4.3: a build whose own table is not here) */
static int read_ayah_pack(TfReference *r, int surah, int ayah, int at) {
  int rc = pack_open(r, 0);
  if (rc) return rc;
  const int *units = NULL, *wou = NULL;
  int nw = 0;
  const int n = zf_tajweed_reference_units((const ZfTajweedReference *)r->pack, surah, ayah, &units, &wou, &nw);
  if (n < 0) return tf__fail(TF_ERR_INVALID_ARGUMENT, "the reference data has no ayah %d:%d", surah, ayah);
  int *u = (int *)malloc(sizeof(int) * (size_t)(n ? n : 1)), *word = (int *)malloc(sizeof(int) * (size_t)(n ? n : 1));
  if (!u || !word) {
    free(u);
    free(word);
    return tf__fail(TF_ERR_ENGINE_FAILED, "out of memory");
  }
  memcpy(u, units, sizeof(int) * (size_t)n);
  memcpy(word, wou, sizeof(int) * (size_t)n);
  r->ids[at] = u;
  r->word[at] = word;
  r->n[at] = n;
  r->n_words[at] = nw;
  return 0;
}

/* the Core's answer for one ayah into the cache: 0, or an error */
static int read_ayah_claimed(TfReference *r, int surah, int ayah, int at);
static int read_ayah(TfReference *r, int surah, int ayah, int at) {
  /* 4.0.3: the engine stays this Model's while it is read (no other Model of the folder takes the Core's open model) */
  tf__model_engine_claim(r->m);
  const int rc = read_ayah_claimed(r, surah, ayah, at);
  tf__model_engine_unclaim(r->m);
  return rc;
}
static int read_ayah_claimed(TfReference *r, int surah, int ayah, int at) {
  qlc_model *zm = tf__model_engine_for_reference(r->m);
  if (!zm) return tf__error_code() ? tf__error_code() : tf__fail(TF_ERR_REFERENCE_MISSING, NULL);
  TfPm *pm = tf__model_pm(r->m);
  int cap = 2048, n = 0, nw = 0;
  int *u = NULL, *starts = NULL;
  for (int pass = 0; pass < 2; ++pass) {
    free(u);
    free(starts);
    u = (int *)malloc(sizeof(int) * (size_t)cap);
    starts = (int *)malloc(sizeof(int) * (size_t)cap);
    if (!u || !starts) {
      free(u);
      free(starts);
      return tf__fail(TF_ERR_ENGINE_FAILED, "out of memory");
    }
    /* the first read decrypts the model's own device form: the platform's folder is this build's for the call (a
     * build installed beside the open model may have set another) */
    tf__pm_lock(pm);
    tf__plat_set_build(tf__pm_plat(pm), tf__model_dir(r->m));
    n = qlc_reference_expected(zm, surah, ayah, u, cap, starts, cap, &nw);
    tf__pm_unlock(pm);
    if (n < 0 || (n <= cap && nw <= cap)) break;
    cap = (n > nw ? n : nw) + 1; /* more units than the first guess: once more with room for all */
  }
  if (n < 0) {
    free(u);
    free(starts);
    if (n == QLC_E_ARG) return tf__fail(TF_ERR_INVALID_ARGUMENT, "the reference data has no ayah %d:%d", surah, ayah);
    if (n == QLC_E_FILE && !own_downloaded(r)) return tf__fail(TF_ERR_REFERENCE_MISSING, NULL);
    /* the first read needs a valid lease (QLC_E_NEEDS_CONNECTION, QLC_E_LEASE) and the key store (QLC_E_KEYSTORE);
     * a refused file is QLC_E_FILE here, not at the open. The next ask tries again. */
    tf__pm_lock(pm);
    const int detail = qlc_detail(tf__pm_core(pm));
    tf__pm_unlock(pm);
    const int here = tf__cause_files_here(1); /* 24.13 item 3: the reference data is here; the lease is what is missing */
    const int rc = tf__pm_error(n, detail);
    tf__cause_files_here(here);
    return rc;
  }
  int *word = (int *)malloc(sizeof(int) * (size_t)(n ? n : 1));
  if (!word) {
    free(u);
    free(starts);
    return tf__fail(TF_ERR_ENGINE_FAILED, "out of memory");
  }
  /* the word of each unit from the words' first units (a word bar belongs to the word before it, as 3.x gave it) */
  for (int k = 0, w = 0; k < n; ++k) {
    while (w + 1 < nw && starts[w + 1] <= k) ++w;
    word[k] = w;
  }
  free(starts);
  r->ids[at] = u;
  r->word[at] = word;
  r->n[at] = n;
  r->n_words[at] = nw;
  return 0;
}

int tf__reference_nomem_test; /* tests: the units cache cannot be had (out of memory) */
int tf_reference_units(TfReference *r, int surah, int ayah, TfUnits *out) {
  tf__clear_error();
  if (!r || !out) return tf__raise(tf__fail(TF_ERR_INVALID_ARGUMENT, "no reference data"));
  memset(out, 0, sizeof *out);
  const int at = ayah_at(surah, ayah);
  if (at < 0) return tf__raise(tf__error_code());
  /* 4.1.0 (43.4.3): the build's own table when it is here (through the Core, as before), else the pack in force; a
   * build with a table of its own that is not here and no pack keeps 4.0's error exactly */
  const int own = own_downloaded(r);
  if (!own && entry(r) && !r->pack) {
    char *file = NULL, sha[65];
    const int usable = !in_force(r, &file, sha);
    free(file);
    tf__clear_error();
    if (!usable) return tf__raise(tf__fail(TF_ERR_REFERENCE_MISSING, NULL));
  }
  if (!r->ids) {
    r->ids = tf__reference_nomem_test ? NULL : (int **)calloc(QURAN_AYAHS, sizeof *r->ids);
    r->word = (int **)calloc(QURAN_AYAHS, sizeof *r->word);
    r->n = (int *)calloc(QURAN_AYAHS, sizeof *r->n);
    r->n_words = (int *)calloc(QURAN_AYAHS, sizeof *r->n_words);
    if (!r->ids || !r->word || !r->n || !r->n_words) {
      /* that call fails alone: only the units cache just asked for goes; the records words(), cross_ayah() and names()
       * gave, and the pack, stay until the Model closes (43.6) */
      free(r->ids);
      free(r->word);
      free(r->n);
      free(r->n_words);
      r->ids = r->word = NULL;
      r->n = r->n_words = NULL;
      return tf__raise(tf__fail(TF_ERR_ENGINE_FAILED, "out of memory"));
    }
  }
  if (!r->ids[at]) {
    const int rc = own ? read_ayah(r, surah, ayah, at) : read_ayah_pack(r, surah, ayah, at);
    if (rc) return tf__raise(rc);
  }
  out->n = r->n[at];
  out->ids = r->ids[at];
  out->word = r->word[at];
  out->n_words = r->n_words[at];
  return 0;
}
