/* The platform client: token, register, the signed
 * config (Ed25519 over the exact body, pinned key id, expiry, ETag), telemetry v2 (anonymous daily
 * aggregates, always on, flags.analytics the only kill switch), issues (no free text). State lives in the
 * storage directory: client.json (bucket, install flag, token), config.body / config.meta, telemetry-<day>.json,
 * issues.json. */
#ifndef _CRT_SECURE_NO_WARNINGS
#define _CRT_SECURE_NO_WARNINGS
#endif
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#ifdef _WIN32
#include <windows.h>
#else
#include <dirent.h>
#include <sys/utsname.h>
#include <unistd.h>
#endif

#include "tf_internal.h"
#include "tf_thread.h"

extern const char *const TF_QURANLAB_KEY_HEX;
void tf__sharing_init(TfClient *c);
void tf__sharing_free(TfClient *c);
void tf__share_init(TfClient *c);
void tf__share_free(TfClient *c);
void tf__share_cancel(TfClient *c);
void tf__share_sweep(TfClient *c);
void tf__share_background(TfClient *c);
void tf__share_window_check(TfClient *c);
int tf__sharing_outbox_resume(TfClient *c);
void tf__telemetry_add(TfClient *c, const char *field, long long n);
int tf__client_telemetry_on(const TfClient *c);

struct TfClient {
  TfClientConfig o;
  char *key, *app_id, *platform, *app_name, *app_version, *api, *cdn, *dir, *language;
  char trusted_hex[65]; /* the config and manifest signing key in force */
  char ktag[48];        /* 4.1.1, section 50: the key's id (tf__key_id_of), or for a string not of that form "_" and 16 hex
                           of its SHA-256; the stored state and the build in use are this key's */
  char legacy_owner[48]; /* section 50.2 item 3: the key a current-build record from before 4.1.1 belongs to */
  char pin[24];         /* the model version the app pinned (sent as model_version), "" for none */
  char config_pin[24];  /* the pin the stored config was asked with */
  char stop_code[48];   /* the server's error code that stopped the network calls of this launch */
  char stop_detail[48]; /* sdk_too_old: the version the answer names */
  char gate[48];        /* SPEC 15.3: the refusal that stops the model on this device; kept in client.json until a
                           later answer accepts the key */
  int gate_cdn;         /* that refusal came from a model request (the CDN), not from the API */
  int purge;            /* SPEC 15.3: a refusal stopped the model and the models on this device
                           are to be removed; kept in client.json until a removal has left none */
  int purge_try;        /* a refusal has just arrived: the call that got it tries the removal before it returns */
  int last_error;       /* the catalogue code of the last failure a public call raised */
  void *api_state;      /* tf_api.c's state */
  uint8_t pk[32];
  char kid[17];
  int bucket;
  int new_install;
  char token[1024];
  long long token_exp;
  int stopped;         /* a stop code this launch: no more network calls */
  volatile int cancel; /* the client is being destroyed: requests in flight are abandoned */
  /* 4.0.2: calls of a Model or Session that reach this Client hold it (tf__client_hold); tf_client_destroy frees it
   * only once none does */
  TfMutex hlock;
  TfCond hcv;
  int holds;
  char download_protocol[12]; /* 3.1.3: what the last model request ran on ("h2"), "" before the first; in
                                 memory only, for the diagnosis */
  char *config;        /* the last verified config body */
  char etag[80];
  long long config_exp;
  char register_day[11]; /* the UTC day of the last register answered 200 (once per day per install) */
  void *sharing;       /* tf_sharing.c's state */
  void *share;         /* tf_share.c's uploader */
  TfMutex lock;        /* the uploader thread and the app's thread share the token and the config */
  TfMutex tklock;      /* one token renewal at a time, never under `lock` (its request runs with no Client lock held) */
  /* telemetry deltas: tlock guards the day's counts and the sealing (disk only), send_lock one sender at a time */
  TfMutex tlock, send_lock;
  long long last_seal; /* when the last delta was sealed (the 15-minute send point) */
  long long next_try;  /* backoff of the timer's sends after a failure (in memory) */
  int fails;
  /* the timer: a thread started by tf__client_launch */
  TfMutex tm;
  TfCond tcv;
  TfThread tth;
  int t_on, t_quit, t_send;
  int t_force;          /* 4.0.5 (34.9.2): the send after a download goes at once, whatever the backoff */
  long long t_send_after; /* and, for a failed download, not before its error report exists (the next second) */
  long long next_tick; /* SDK 4.0: the next Core tick (every TF_CORE_TICK_S) */
  int latest_logged;   /* the sdk_latest line was logged (once per client) */
  char latest[24];     /* the SDK release the config in force names (sdk_latest.version), "" when none */
  void *pm;            /* SDK 4.0: the protected model's host (tf_lease.c): the Core, the install keys */
  int answered;        /* the server answered an authenticated request of this client with a success */
  uint8_t sess_counted[4320], sess_judged[4320]; /* the analytics session's measured and judged ayahs (surah * 300 + ayah) */
  TfMutex rlock;       /* 4.1.0: the take whose ayah search waits for the app's report (tf_recited.c) */
  TfRecitedWait rwait;
  int config_fresh;    /* the config in force was fetched or confirmed (304) by this client */
  volatile long long net_down; /* 4.1.0 (44.6 item 1): when an API request last got no answer from any host (0: answered since) */
  /* 4.0.1, ENDPOINTS_40.md (section 28): the hosts of each role, their order and the sticky host, for this process */
  TfEndpoints *ep;
  unsigned config_gen, ep_gen; /* the config in memory changed / the one the lists were made from */
  int ep_in_force;             /* the lists were made while that config was in force */
  /* 4.0.1, APP_VERSION_40.md (section 27): app_version and app_build as the config request carries them, cleaned
   * once when the Client is made; "" leaves the parameter out */
  char q_version[33], q_build[33];
  double created_at; /* 4.0.5 (38.8): tf__now_s at the Client's creation (resume_ms runs from it) */
  int launch_new; /* 4.0.5 (API_40.md 37.5 item 3): this launch is the install's first (its register says new_install) */
};

/* ------------------------------------------------------------------ small helpers */
static char *dupstr(const char *s) {
  if (!s) return NULL;
  char *p = (char *)malloc(strlen(s) + 1);
  if (p) strcpy(p, s);
  return p;
}
static char *spath(const TfClient *c, const char *name) { return tf_path_join(c->dir, name); }
long long tf__now_override; /* tests: a fixed clock */
static long long now_unix(void) { return tf__now_override ? tf__now_override : (long long)time(NULL); }
static void day_utc(char out[11], long long offset_s) {
  time_t t = (time_t)(now_unix() + offset_s);
  struct tm g;
#ifdef _WIN32
  gmtime_s(&g, &t);
#else
  gmtime_r(&t, &g);
#endif
  strftime(out, 11, "%Y-%m-%d", &g);
}

const char *tf__client_dir(const TfClient *c) { return c->dir; }
double tf__client_created_at(const TfClient *c) { return c ? c->created_at : 0; }
const char *tf__client_app(const TfClient *c) { return c->app_id; }
const char *tf__client_platform(const TfClient *c) { return c->platform; }
const char *tf__client_api(const TfClient *c) { return c->api; }
const char *tf__client_cdn(const TfClient *c) { return c->cdn; }
/* 28.2: the lists of the config in force when a request starts (the built-in lists while none is, and once the stored
 * config has expired); made again only when the config or its being in force changed */
TfEndpoints *tf__client_endpoints(TfClient *c) {
  if (!c) return NULL;
  tf_mutex_lock(&c->lock);
  const int in_force = c->config && c->config_exp > now_unix();
  if (c->ep_gen != c->config_gen || c->ep_in_force != in_force) {
    tf__ep_set_config(c->ep, c->config, in_force);
    c->ep_gen = c->config_gen;
    c->ep_in_force = in_force;
  }
  tf_mutex_unlock(&c->lock);
  return c->ep;
}
/* APP_VERSION_40.md 27.1, the one cleaning of app_version and app_build, in its order: keep only the ASCII 0-9 A-Z a-z
 * . + - (every other byte dropped, so a letter outside ASCII goes whole); drop the . + - before the first letter or
 * digit; keep the first 32. "" when unknown, nothing is left, or what is left is "0": the config request leaves the
 * parameter out, and register sends its placeholder "0". tf__clean27 is the tests' way in. */
static int clean_keeps(char ch) { return (ch >= '0' && ch <= '9') || (ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') || ch == '.' || ch == '+' || ch == '-'; }
void tf__clean27(const char *v, char out[33]) {
  size_t n = 0;
  for (const char *p = v ? v : ""; *p && n < 32; ++p) {
    if (!clean_keeps(*p)) continue;                          /* step 2 */
    if (!n && (*p == '.' || *p == '+' || *p == '-')) continue; /* step 3 */
    out[n++] = *p;                                           /* step 4: the first 32 */
  }
  out[n] = 0;
  if (!strcmp(out, "0")) out[0] = 0;
}
/* the value percent-encoded for a query: '+' as %2B (a bare '+' reads as a space); the rest needs none */
static void query_value(TfBuf *b, const char *name, const char *v) {
  if (!v[0]) return;
  tf_buf_printf(b, "&%s=", name);
  for (const char *p = v; *p; ++p) {
    if (*p == '+') tf_buf_puts(b, "%2B");
    else tf_buf_put(b, p, 1);
  }
}
volatile int *tf__client_cancel_flag(TfClient *c) { return &c->cancel; }
/* 4.1.0 (44.6 item 1): the last API request got no answer from any host less than 10 minutes ago, and none answered since */
int tf__client_offline(TfClient *c) {
  const long long at = c ? __atomic_load_n(&c->net_down, __ATOMIC_SEQ_CST) : 0;
  return at > 0 && now_unix() - at < 600 && now_unix() >= at;
}
void tf__client_set_download_protocol(TfClient *c, const char *protocol) {
  tf_mutex_lock(&c->lock);
  snprintf(c->download_protocol, sizeof c->download_protocol, "%s", protocol ? protocol : "");
  tf_mutex_unlock(&c->lock);
}
void tf__client_download_protocol(TfClient *c, char out[12]) {
  tf_mutex_lock(&c->lock);
  snprintf(out, 12, "%s", c->download_protocol);
  tf_mutex_unlock(&c->lock);
}
const char *tf__client_key(const TfClient *c) { return c->key; }
const char *tf__client_trusted_hex(const TfClient *c) { return c->trusted_hex; }
const char *tf__model_key_override;
const char *tf__client_model_key(const TfClient *c) { return tf__model_key_override ? tf__model_key_override : c->trusted_hex; }
void **tf__client_api_slot(TfClient *c) { return &c->api_state; }
void **tf__client_pm_slot(TfClient *c) { return &c->pm; }
void tf__client_note_error(TfClient *c, int code) {
  if (c) c->last_error = code;
}
int tf__client_last_error(const TfClient *c) { return c->last_error; }
/* why the network calls of this launch stopped: the server's code ("invalid_key", "sdk_too_old", ...), or "" */
const char *tf__client_stop_code(const TfClient *c) { return c->stop_code; }
const char *tf__client_latest(const TfClient *c) { return c->latest[0] ? c->latest : NULL; }
int tf__client_stopped(const TfClient *c) { return c->stopped; }
/* One list (SPEC 15.3, vectors/model_gate.json stop_reasons): the `reason` of an answer that refuses the key or
 * the app. An answer whose body carries one of these stops a model on the device; an answer without a reason
 * never does, whatever its status and its error. */
int tf__stop_reason(const char *code) {
  static const char *const stop[] = {"key_revoked", "key_unknown", "app_not_allowed", "origin_not_allowed",
                                     "key_type_mismatch", "app_blocked", "developer_not_approved"};
  for (size_t i = 0; code && i < sizeof stop / sizeof stop[0]; ++i)
    if (!strcmp(code, stop[i])) return 1;
  return 0;
}
/* the reasons whose error is invalid_key (the catalogue has no refusal of their own for them) */
int tf__key_reason(const char *code) { return code && (!strcmp(code, "key_revoked") || !strcmp(code, "key_unknown")); }
/* the stop reason an answer's body carries, copied to out; 1 when it has one */
int tf__body_stop_reason(const char *body, size_t n, char out[48]) {
  out[0] = 0;
  TfJson *j = body ? tf_json_parse(body, n, NULL) : NULL;
  const char *why = tf_json_str(tf_json_get(j, "reason"));
  if (why && strlen(why) < 48 && tf__stop_reason(why)) snprintf(out, 48, "%s", why);
  tf_json_free(j);
  return out[0] != 0;
}
/* the remembered refusal as the catalogue error the app gets */
int tf__fail_gate(const TfClient *c) {
  return tf__key_reason(c->gate) ? tf__fail(TF_ERR_INVALID_KEY, NULL) : tf__fail_rejected(c->gate, c->app_id);
}
const char *tf__client_gate(const TfClient *c) { return c->gate; }
int tf__client_purge_owed(const TfClient *c) { return c->purge; }
int tf__client_answered(const TfClient *c) { return c->answered; }
const char *tf__client_stop_detail(const TfClient *c) { return c->stop_detail; }
void tf__client_set_pin(TfClient *c, const char *version) { snprintf(c->pin, sizeof c->pin, "%s", version ? version : ""); }
const TfClientConfig *tf__client_options(const TfClient *c) { return &c->o; }
void **tf__client_sharing_slot(TfClient *c) { return &c->sharing; }
void **tf__client_share_slot(TfClient *c) { return &c->share; }
int tf__client_os_major(void);
const char *tf__client_config(const TfClient *c) { return c->config; }

int tf__client_os_major(void);
static int os_major(void);
int tf__client_os_major(void) { return os_major(); }
static int os_major(void) {
#ifdef _WIN32
  /* Windows 10 and 11 report 10 through the compatibility layer; the build decides 11 */
  OSVERSIONINFOW v;
  memset(&v, 0, sizeof v);
  v.dwOSVersionInfoSize = sizeof v;
  typedef LONG(WINAPI * RtlGetVersionFn)(OSVERSIONINFOW *);
  RtlGetVersionFn f = (RtlGetVersionFn)(void (*)(void))GetProcAddress(GetModuleHandleA("ntdll.dll"), "RtlGetVersion");
  if (f && f(&v) == 0) return v.dwMajorVersion == 10 && v.dwBuildNumber >= 22000 ? 11 : (int)v.dwMajorVersion;
  return 10;
#else
  struct utsname u;
  if (uname(&u) == 0) {
    const int k = atoi(u.release);
    return k >= 1 && k <= 99 ? k : 1;
  }
  return 1;
#endif
}
static const char *ram_tier(void) {
  double gb = 0;
#ifdef _WIN32
  MEMORYSTATUSEX m;
  m.dwLength = sizeof m;
  if (GlobalMemoryStatusEx(&m)) gb = (double)m.ullTotalPhys / (1024.0 * 1024 * 1024);
#else
  long pages = sysconf(_SC_PHYS_PAGES), ps = sysconf(_SC_PAGE_SIZE);
  if (pages > 0 && ps > 0) gb = (double)pages * ps / (1024.0 * 1024 * 1024);
#endif
  return gb < 2 ? "lt2" : gb < 4 ? "2_4" : gb < 8 ? "4_8" : gb < 16 ? "8_16" : "ge16";
}
const char *tf__client_ram_tier(void) { return ram_tier(); }
/* the error reports' 30 s send is due: the timer looks again (tf_report.c, under its own lock) */
void tf__client_rep_wake(TfClient *c) {
  tf_mutex_lock(&c->tm);
  tf_cond_signal(&c->tcv);
  tf_mutex_unlock(&c->tm);
}

/* ------------------------------------------------------------------ requests */
typedef struct {
  const char *method, *path, *body;
  int auth; /* 0 key, 1 token */
  const char *extra_header;
  /* 4.0.1 (28.3): whether a 2xx is the route's own answer (NULL: a body that is empty or JSON), and whether a 304 is
   * taken (a config request with If-None-Match); any other answer is read by 28.3's table */
  int (*taken)(void *user, const TfHttpResponse *r);
  void *user;
  int not_modified_ok;
} Call;

static int classify_stop(TfClient *c, const TfHttpResponse *r);
/* A 403 on a route a model needs (token, registration, config) whose code this SDK does not know (a newer
 * server): it is a refusal all the same, so the app gets server_rejected with the code in the message, and the
 * launch makes no more network calls. Codes the error table gives another meaning are not refusals of the app. */
static void note_refusal(TfClient *c, const TfHttpResponse *r) {
  if (r->status != 403 || c->stopped || !r->body) return;
  static const char *const other[] = {"app_mismatch", "attestation_required", "contributions_disabled", "turnstile_required",
                                      "turnstile_failed", "segment_cap", "contributor_revoked", "credential_not_accepted"};
  TfJson *j = tf_json_parse(r->body, r->body_n, NULL);
  const char *e = tf_json_str(tf_json_get(j, "error"));
  int ok = e && *e && strlen(e) < sizeof c->stop_code;
  for (const char *q = e; ok && *q; ++q) ok = (*q >= 'a' && *q <= 'z') || (*q >= '0' && *q <= '9') || *q == '_';
  for (size_t i = 0; ok && i < sizeof other / sizeof other[0]; ++i) ok = strcmp(e, other[i]) != 0;
  if (ok) {
    snprintf(c->stop_code, sizeof c->stop_code, "%s", e);
    c->stop_detail[0] = 0;
    c->stopped = 1;
  }
  tf_json_free(j);
}

static int classify_stop(TfClient *c, const TfHttpResponse *r) {
  if (!r->body) return 0;
  /* a key Quran Lab revoked or never issued, whatever the error beside the reason (invalid_key, or invalid_token
   * for a token whose key was revoked after it was issued): the app is told invalid_key */
  {
    char why[48];
    if (tf__body_stop_reason(r->body, r->body_n, why) && tf__key_reason(why)) {
      snprintf(c->stop_code, sizeof c->stop_code, "invalid_key");
      c->stop_detail[0] = 0;
      return 1;
    }
  }
  /* The answer's "reason" first: the server answers an origin, key-type or allow-list refusal as a bad key (401
   * invalid_key, the code released SDKs stop on) and names the check that refused in "reason". When the
   * catalogue has that refusal, it is the code the app is told; a bad key has no reason and reads as before. */
  {
    TfJson *j = tf_json_parse(r->body, r->body_n, NULL);
    const char *why = tf_json_str(tf_json_get(j, "reason"));
    const int known = why && strlen(why) < sizeof c->stop_code && tf__reason_known(why);
    if (known) {
      snprintf(c->stop_code, sizeof c->stop_code, "%s", why);
      c->stop_detail[0] = 0;
    }
    tf_json_free(j);
    if (known) return 1;
  }
  static const char *const stops[] = {"invalid_key", "developer_not_approved", "not_a_member", "key_type_mismatch",
                                      "origin_not_allowed", "app_not_allowed", "app_blocked", "environment_mismatch",
                                      "sdk_too_old", "unauthorized"};
  for (size_t i = 0; i < sizeof stops / sizeof stops[0]; ++i) {
    char pat[64];
    snprintf(pat, sizeof pat, "\"error\":\"%s\"", stops[i]);
    if (!strstr(r->body, pat)) continue;
    snprintf(c->stop_code, sizeof c->stop_code, "%s", stops[i]);
    c->stop_detail[0] = 0;
    if (!strcmp(stops[i], "sdk_too_old")) {
      /* the answer names the version this key needs (min_sdk, or min_sdk_version) */
      TfJson *j = tf_json_parse(r->body, r->body_n, NULL);
      const char *v = tf_json_str(tf_json_get(j, "min_sdk"));
      if (!v) v = tf_json_str(tf_json_get(j, "min_sdk_version"));
      if (!v) v = tf_json_str(tf_json_get(j, "required"));
      if (v && tf__version_at_least(v, "0")) snprintf(c->stop_detail, sizeof c->stop_detail, "%s", v);
      tf_json_free(j);
    }
    return 1;
  }
  return 0;
}

static int ensure_token(TfClient *c);
static void save_state(TfClient *c);
/* the server refused the key or the app with a reason that stops the model: remembered on the device */
static void gate_set(TfClient *c, const char *code, int cdn) {
  if (!tf__stop_reason(code)) return;
  /* a stop removes the models from the device, and every refusal tries that again */
  c->purge_try = 1;
  if (!strcmp(c->gate, code) && c->gate_cdn == cdn && c->purge) return;
  snprintf(c->gate, sizeof c->gate, "%s", code);
  c->gate_cdn = cdn;
  c->purge = 1;
  save_state(c);
}
void tf__client_refuse(TfClient *c, const char *code) {
  tf_mutex_lock(&c->lock);
  gate_set(c, code, 1);
  const int purge = c->purge_try;
  c->purge_try = 0;
  tf_mutex_unlock(&c->lock);
  if (purge) tf__client_purge_models(c);
}
/* 0: a removal has left no model on this device, nothing is owed any more. 1: a removal failed, it is owed */
void tf__client_purge_set(TfClient *c, int owed) {
  tf_mutex_lock(&c->lock);
  if (c->purge != (owed != 0)) {
    c->purge = owed != 0;
    save_state(c);
  }
  tf_mutex_unlock(&c->lock);
}
/* A refusal that came from a model request: the API has just accepted the key (a fresh config), so the model
 * request is asked again and says for itself whether it still refuses. Without a network it holds. */
void tf__client_gate_retry(TfClient *c) {
  tf_mutex_lock(&c->lock);
  if (c->gate[0] && c->gate_cdn) {
    c->gate[0] = 0;
    c->gate_cdn = 0;
    save_state(c);
  }
  tf_mutex_unlock(&c->lock);
}

/* 3.0.1: a thread may name its own abort flag for the calls it makes (the sharing uploader does: turning sharing
 * off aborts its request in flight, whichever it is, without touching the client's other calls). Without one a
 * call carries the client's flag, as before. */
static _Thread_local volatile int *t_cancel;
void tf__client_thread_cancel(volatile int *flag) { t_cancel = flag; }
volatile int *tf__client_thread_cancel_get(void) { return t_cancel; }
/* a call that its own cancel ended (the Client's, or this thread's: the update's stop): no answer of the network */
static int call_cancelled(const TfClient *c) { return c->cancel || (t_cancel && *t_cancel); }
/* SDK 4.0, the lease route: its stops count only when the Core verifies their signature (tf_lease.c), so the
 * answer's reason is not taken here */
static _Thread_local int t_no_gate;
/* 18.4.7.1: a model open past its lease's exp waits at most 10 s for the lease attempt (tf_lease.c): until then each
 * request of this thread gets at most the time left, and none starts after it (no answer) */
static _Thread_local double t_deadline;
static _Thread_local int t_token; /* this thread holds the token's lock (a token renewal's own request) */
void tf__client_deadline(double at) { t_deadline = at; }

static int call_locked(TfClient *c, const Call *k, TfHttpResponse *r);
static const char *route_stage(const char *path);
/* The client's lock, taken for a call's whole request. Under a model open's deadline (t_deadline, 18.4.7.1) it is waited
 * for no longer than the deadline: another thread's request in flight (the background lease refresh, a config refresh)
 * holds it for up to its own 30 s, and without this bound an open past exp behind such a request would wait for it, 32 s
 * where the contract says 10. Past the deadline the call fails as a request that never started (no answer). */
static int call_lock(TfClient *c, const Call *k) {
  if (t_deadline <= 0) {
    tf_mutex_lock(&c->lock);
    return 0;
  }
  while (!tf_mutex_trylock(&c->lock)) {
    if (tf__now_s() >= t_deadline) {
      tf__http_answer_none();
      const int rc = tf__fail(TF__ERR_NETWORK, "no answer within the time a model open waits for a lease");
      const char *stage = route_stage(k->path);
      if (stage) tf__cause(stage, "timeout", 0, NULL, NULL);
      return rc;
    }
    tf__sleep_ms(20);
  }
  return 0;
}
static int call(TfClient *c, const Call *k, TfHttpResponse *r) {
  const int lrc = call_lock(c, k);
  if (lrc) return lrc;
  const unsigned seq0 = tf__http_answer(NULL, NULL);
  const int rc = call_locked(c, k, r);
  /* 4.1.0 (44.6 item 1): the network as the last request found it (an update asks no lease while none answers) */
  /* 3: a deadline that ran out says nothing of the network (only a connection that failed does) */
  int st = 0;
  const int by_deadline = t_deadline > 0 && tf__now_s() >= t_deadline - 0.05;
  if (!by_deadline && !(rc && call_cancelled(c)) && tf__http_answer(&st, NULL) != seq0)
    __atomic_store_n(&c->net_down, st > 0 ? 0 : rc == TF__ERR_NETWORK ? now_unix() : 0, __ATOMIC_SEQ_CST);
  /* never under the token's lock: the removal takes the Api's lock, which an app call holds while it waits for the token;
   * the purge stays recorded and the call that holds the token's lock runs it once that lock is let go */
  const int purge = c->purge_try && !t_token;
  if (purge) c->purge_try = 0;
  tf_mutex_unlock(&c->lock);
  /* SPEC 15.3: the answer refused the key or the app: the models go in this call, before it returns */
  if (purge) tf__client_purge_models(c);
  return rc;
}
/* 24.3: the stage of a route (NULL: a route whose failure is never reported, the error reports' own) */
static const char *route_stage(const char *path) {
  if (!strncmp(path, "/v1/config", 10)) return "config";
  if (!strcmp(path, "/v1/register")) return "register";
  if (!strcmp(path, "/v1/attest")) return "attest";
  if (!strcmp(path, "/v1/attest/challenge") || !strcmp(path, "/v1/model-key")) return "lease";
  if (!strcmp(path, "/v1/events")) return "events";
  if (!strncmp(path, "/v1/uploads", 11) || !strncmp(path, "/v1/contributions", 17)) return "sharing";
  return NULL;
}
/* 24.1 item 2: the launch's calls (config, register, the token) that fail where no app call will report it; the
 * lease's background refresh is reported where it ends (tf_lease.c), after the renewals 18.4 asks for */
static void route_failed(const char *stage, int attempts) {
  tf__cause_retries(attempts);
  if (stage && (!strcmp(stage, "config") || !strcmp(stage, "register") || !strcmp(stage, "attest"))) tf__cause_silent();
}
static int call_locked(TfClient *c, const Call *k, TfHttpResponse *r) {
  if (c->stopped) return tf__fail(TF__ERR_NOT_AVAILABLE, "network calls are stopped for this launch");
  if (!c->key) return tf__fail(TF__ERR_NOT_AVAILABLE, "no developer key");
  const char *stage = route_stage(k->path);
  /* 4.0.2 (ENDPOINTS_40.md 28.11 item 4): telemetry, error reports and uploads wait after a 429; while the route
   * waits no request goes out and the call ends as that 429 did (its queue keeps what it holds) */
  const int optional = tf__ep_optional(k->path);
  const long long wait = optional >= 0 ? tf__ep_slow_left(tf__client_endpoints(c), optional) : 0;
  if (wait > 0) {
    tf__ep_gated(r, 429, wait, "rate_limited");
    return 0;
  }
  for (int attempt = 0; attempt < 2; ++attempt) {
    if (k->auth) {
      /* the token is renewed with no Client lock held: its request may hang (the token's last hour on a bad network), and
       * nothing of the Client waits for it. call() took the lock once; it is given back and taken again after */
      tf_mutex_unlock(&c->lock);
      const int trc = ensure_token(c);
      if (tf__token_test_hook) tf__token_test_hook();
      tf_mutex_lock(&c->lock);
      if (trc) return tf__error_code() ? tf__error_code() : trc;
      /* the Client's lock is held from here to the request's copy of the token: a stop or a forgotten token meanwhile is
       * seen, and no request goes out with an empty token (renewed once more, else not now) */
      if (c->stopped) return tf__fail(TF__ERR_NOT_AVAILABLE, "network calls are stopped for this launch");
      if (!c->token[0]) {
        if (attempt == 0) continue;
        return tf__fail(TF__ERR_NOT_NOW, "no token to send");
      }
    }
    char auth[1200];
    const char *hdr[6];
    int nh = 0;
    if (k->auth) snprintf(auth, sizeof auth, "authorization: Bearer %s", c->token);
    else snprintf(auth, sizeof auth, "x-qlab-key: %s", c->key);
    hdr[nh++] = auth;
    if (k->body) hdr[nh++] = "content-type: application/json";
    if (k->extra_header) hdr[nh++] = k->extra_header;
    hdr[nh] = NULL;
    TfHttpRequest q;
    memset(&q, 0, sizeof q);
    q.method = k->method;
    q.headers = hdr;
    q.body = k->body;
    q.body_n = k->body ? strlen(k->body) : 0;
    q.timeout_s = 30;
    if (t_deadline > 0) {
      const double left = t_deadline - tf__now_s();
      if (left <= 0) {
        tf__http_answer_none();
        const int rc = tf__fail(TF__ERR_NETWORK, "no answer within the time a model open waits for a lease");
        if (stage) tf__cause(stage, "timeout", 0, NULL, NULL);
        return rc;
      }
      if (left < q.timeout_s) q.timeout_s = left < 1 ? 1 : (int)(left + 0.999);
    }
    q.cancel = t_cancel ? t_cancel : &c->cancel;
    /* 4.0.1 (ENDPOINTS_40.md 28.3): the request goes to the api hosts in their order, P first; an unreachable host is
     * followed by the next at once, and the request ends as the answer it was taken, refused or slowed down on, or as
     * the first host's when none answered. Each repeat below (the token renewed once) is a request of its own. */
    TfEndpoints *ep = tf__client_endpoints(c);
    TfEpReq er;
    memset(&er, 0, sizeof er);
    er.role = TF_EP_API;
    er.path = k->path;
    er.stage = stage;
    er.taken = k->taken;
    er.user = k->user;
    er.not_modified_ok = k->not_modified_ok;
    er.deadline = t_deadline;
    /* The request itself runs without the client's lock (everything it reads is copied above): a request in flight
     * that held it for up to its 30 s would make every other thread that reads the client (a config flag, the counters,
     * another call, a model open past exp under its 10 s) wait for the network with it (an open past exp behind the
     * background refresh's hanging request would take 32 s). Calls of several threads may overlap; each still sees and
     * changes the client's state under the lock. */
    tf_mutex_unlock(&c->lock);
    const int hrc = tf__ep_http(ep, &er, &q, r, NULL);
    tf_mutex_lock(&c->lock);
    if (hrc) {
      const int rc = tf__error_code() ? tf__error_code() : TF__ERR_NETWORK;
      if (stage && !call_cancelled(c)) { /* a cancel is no failure of the route (and no report) */
        tf__cause_transport(stage, r->status);
        route_failed(stage, attempt);
      }
      return rc;
    }
    char why[48];
    /* invalid_token without a reason: renew and repeat once. With a reason of the list the key is refused */
    if (r->status == 401 && k->auth && attempt == 0 && r->body && strstr(r->body, "invalid_token") &&
        !tf__body_stop_reason(r->body, r->body_n, why)) {
      c->token[0] = 0;
      c->token_exp = 0;
      tf_http_response_free(r);
      continue;
    }
    /* an answer that failed is the cause of what follows (24.3); 304 is the config's "not changed" */
    if (stage && r->status >= 300 && r->status != 304) {
      tf__cause_answer(stage, r->status, r->body, r->body_n);
      route_failed(stage, attempt);
    }
    break;
  }
  if (optional >= 0 && r->status == 429) tf__ep_slow_429(tf__client_endpoints(c), optional, r->retry_after);
  else if (optional >= 0 && r->status >= 200 && r->status < 300) tf__ep_slow_ok(tf__client_endpoints(c), optional);
  if (r->status >= 400 && !t_no_gate) {
    char why[48];
    if (classify_stop(c, r)) c->stopped = 1;
    /* SPEC 15.3: only a reason of the list stops the model on this device */
    if (tf__body_stop_reason(r->body, r->body_n, why)) gate_set(c, why, 0);
  }
  /* an answer that accepts the key: a 2xx, or the config's 304 (not changed). A redirect is neither a refusal
   * nor an acceptance: it is not followed (SPEC 15.4), it is the call's failure, and it clears nothing */
  if ((r->status >= 200 && r->status < 300) || r->status == 304) {
    c->answered = 1;
    /* an answer that accepts the key clears a remembered refusal of the API (SPEC 15.3); one that came from
     * a model request is asked again by the next model call (tf__client_gate_retry) */
    if (c->gate[0] && !c->gate_cdn) {
      c->gate[0] = 0;
      save_state(c);
    }
  }
  return 0;
}

void (*tf__token_test_hook)(void);
void tf__client_test_drop_token(TfClient *c) {
  tf_mutex_lock(&c->lock);
  c->token[0] = 0;
  c->token_exp = 0;
  tf_mutex_unlock(&c->lock);
}
int tf__client_model_token(TfClient *c, int renew, char *out, size_t n) {
  tf_mutex_lock(&c->lock);
  if (renew) {
    c->token[0] = 0;
    c->token_exp = 0;
  }
  int rc = c->stopped ? tf__fail(TF__ERR_NOT_AVAILABLE, "network calls are stopped for this launch")
           : !c->key ? tf__fail(TF__ERR_NOT_AVAILABLE, "no developer key") : 0;
  tf_mutex_unlock(&c->lock);
  if (!rc) rc = ensure_token(c); /* with no Client lock held */
  tf_mutex_lock(&c->lock);
  if (!rc && c->stopped) rc = tf__fail(TF__ERR_NOT_AVAILABLE, "network calls are stopped for this launch");
  else if (!rc && !c->token[0]) rc = tf__fail(TF__ERR_NOT_NOW, "no token");
  if (!rc) snprintf(out, n, "%s", c->token);
  const int purge = c->purge_try; /* a refusal of the renewal: the removal, with no lock held */
  c->purge_try = 0;
  tf_mutex_unlock(&c->lock);
  if (purge) tf__client_purge_models(c);
  return rc;
}

int tf__client_call(TfClient *c, const char *method, const char *path, const char *body, int auth, const char *extra,
                    TfHttpResponse *r) {
  Call k = {method, path, body, auth, extra};
  return call(c, &k, r);
}
/* the same with the route's own check of a 2xx (28.3: a 2xx that is not the route's answer is that host unreachable) */
int tf__client_call_taken(TfClient *c, const char *method, const char *path, const char *body, int auth,
                          int (*taken)(void *user, const TfHttpResponse *r), void *user, TfHttpResponse *r) {
  Call k = {method, path, body, auth, NULL, taken, user, 0};
  return call(c, &k, r);
}
/* POST /v1/model-key with the app token (18.4.4). A 401 invalid_token without a reason renews the token and repeats
 * once, as every token route; no stop reason of the answer is taken here (18.4.10: the caller asks the Core). taken:
 * the Core's acceptance of a 200 (28.3: a lease the Core refuses is that host unreachable). */
int tf__client_call_lease(TfClient *c, const char *body, int (*taken)(void *user, const TfHttpResponse *r), void *user, TfHttpResponse *r) {
  Call k = {"POST", "/v1/model-key", body, 1, NULL, taken, user, 0};
  t_no_gate = 1;
  const int rc = call(c, &k, r);
  t_no_gate = 0;
  return rc;
}
/* the token of an attest made elsewhere (tf_lease.c, with the install keys) */
void tf__client_set_token(TfClient *c, const char *token, long long expires_in) {
  if (!c || !token || strlen(token) >= sizeof c->token) return;
  tf_mutex_lock(&c->lock);
  snprintf(c->token, sizeof c->token, "%s", token);
  c->token_exp = now_unix() + (expires_in > 0 ? expires_in : 3600);
  save_state(c);
  tf_mutex_unlock(&c->lock);
}
/* a stop the Core verified on the lease route (18.4.10): remembered and the models removed, as an API refusal */
void tf__client_refuse_api(TfClient *c, const char *code) {
  tf_mutex_lock(&c->lock);
  gate_set(c, code, 0);
  snprintf(c->stop_code, sizeof c->stop_code, "%s", tf__key_reason(code) ? "invalid_key" : code);
  c->stopped = 1;
  const int purge = c->purge_try;
  c->purge_try = 0;
  tf_mutex_unlock(&c->lock);
  if (purge) tf__client_purge_models(c);
}
/* the app token was refused (a 401 whatever its error code): the next call with a token asks for a new one */
void tf__client_token_forget(TfClient *c) {
  tf_mutex_lock(&c->lock);
  c->token[0] = 0;
  c->token_exp = 0;
  tf_mutex_unlock(&c->lock);
}

/* ------------------------------------------------------------------ 4.1.1, section 50 (KEY_BUILDS_50.md): a key's own state
 * One storage folder may serve two keys of one app (the default folder is per app id: a debug build with the development
 * key and a release build with the production key). What a Client keeps from its key's answers is that key's: the app
 * token, the stored config with its etag, expiry and pin, the registration day and a remembered refusal (client.json names
 * the key it was written for), and the build in use (tf_store.c: models/current.<key tag>.json). */
static int az09(char ch) { return (ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9'); }
static int b64u_char(char ch) { return az09(ch) || (ch >= 'A' && ch <= 'Z') || ch == '_' || ch == '-'; }
/* 50.1: 1 with the id of a key qlk_v1_<id>_<22 base64url> (id: [a-z0-9][a-z0-9-]{1,38}[a-z0-9]), else 0 */
int tf__key_id_of(const char *key, char out[48]) {
  out[0] = 0;
  if (!key || strncmp(key, "qlk_v1_", 7)) return 0;
  const char *s = key + 7;
  const size_t n = strlen(s);
  if (n < 3 + 1 + 22) return 0;
  const char *sig = s + n - 22;
  if (sig[-1] != '_') return 0;
  for (const char *q = sig; *q; ++q)
    if (!b64u_char(*q)) return 0;
  const size_t idn = (size_t)(sig - 1 - s);
  if (idn < 3 || idn > 40 || !az09(s[0]) || !az09(s[idn - 1])) return 0;
  for (size_t i = 1; i + 1 < idn; ++i)
    if (!az09(s[i]) && s[i] != '-') return 0;
  memcpy(out, s, idn);
  out[idn] = 0;
  return 1;
}
/* the key's tag: its id, else "_" and 16 hex of SHA-256 of the string (never an id: an id has no '_') */
static void key_tag(const char *key, char out[48]) {
  if (tf__key_id_of(key, out)) return;
  uint8_t h[32];
  char hx[17];
  tf_sha256(key ? key : "", key ? strlen(key) : 0, h);
  tf_hex_encode(h, 8, hx);
  out[0] = '_';
  memcpy(out + 1, hx, 17);
}
/* 50.1: 1 with the `k` claim of an app token's payload (qlt_v1. or qlt_v2., base64url JSON, then '.' and the signature),
 * else 0 (a token not of that form, a payload that is not JSON, no `k`, or one that is not text) */
int tf__token_key(const char *token, char out[48]) {
  out[0] = 0;
  if (!token || (strncmp(token, "qlt_v1.", 7) && strncmp(token, "qlt_v2.", 7))) return 0;
  const char *p = token + 7, *dot = strchr(p, '.');
  if (!dot || dot - p < 16 || dot - p > 640 || !dot[1]) return 0;
  for (const char *q = p; q < dot; ++q)
    if (!b64u_char(*q)) return 0;
  for (const char *q = dot + 1; *q; ++q)
    if (!b64u_char(*q)) return 0;
  char pl[641];
  uint8_t buf[512];
  memcpy(pl, p, (size_t)(dot - p));
  pl[dot - p] = 0;
  const int n = tf_base64_decode(pl, buf, sizeof buf - 1);
  if (n <= 0) return 0;
  TfJson *j = tf_json_parse((const char *)buf, (size_t)n, NULL);
  const char *k = tf_json_str(tf_json_get(j, "k"));
  const int ok = k && *k && strlen(k) < 48;
  if (ok) snprintf(out, 48, "%s", k);
  tf_json_free(j);
  return ok;
}
/* 50.2 item 1: a stored token that names another key is never sent; one that names no key is kept */
int tf__token_use(const char *own, const char *token) {
  char k[48];
  return !tf__token_key(token, k) || !strcmp(k, own ? own : "");
}
/* 50.2 item 2: whose the stored state is: the key it was written with; state from before 4.1.1 (no key) the key its stored
 * token names, else the Client's own */
void tf__state_owner(const char *own, const char *stored_key, const char *token_key, char out[48]) {
  snprintf(out, 48, "%s", stored_key && *stored_key ? stored_key : token_key && *token_key ? token_key : own ? own : "");
}
const char *tf__client_key_tag(const TfClient *c) { return c->ktag; }
const char *tf__client_legacy_owner(const TfClient *c) { return c->legacy_owner[0] ? c->legacy_owner : c->ktag; }

/* ------------------------------------------------------------------ state */
static void save_state(TfClient *c) {
  TfBuf b;
  tf_buf_init(&b);
  tf_buf_puts(&b, "{\"v\":1,\"key\":"); /* 50.2 item 2: the key the token, the config and the refusal below are */
  tf_buf_json_str(&b, c->ktag);
  tf_buf_printf(&b, ",\"bucket\":%d,\"installed\":true,\"pending_new_install\":%s,\"token\":", c->bucket,
                c->new_install ? "true" : "false");
  tf_buf_json_str(&b, c->token);
  tf_buf_printf(&b, ",\"token_exp\":%lld,\"etag\":", c->token_exp);
  tf_buf_json_str(&b, c->etag);
  tf_buf_printf(&b, ",\"config_exp\":%lld,\"register_day\":", c->config_exp);
  tf_buf_json_str(&b, c->register_day);
  tf_buf_puts(&b, ",\"config_pin\":");
  tf_buf_json_str(&b, c->config_pin);
  tf_buf_puts(&b, ",\"refused\":");
  tf_buf_json_str(&b, c->gate);
  tf_buf_printf(&b, ",\"refused_by_cdn\":%s,\"remove_models\":%s}", c->gate_cdn ? "true" : "false", c->purge ? "true" : "false");
  char *p = spath(c, "client.json");
  if (p && b.p) tf_write_file(p, b.p, b.n);
  free(p);
  tf_buf_free(&b);
}

static void load_state(TfClient *c) {
  char *p = spath(c, "client.json"), *text = NULL;
  size_t n;
  int have = p && !tf_read_file(p, &text, &n);
  free(p);
  TfJson *j = have ? tf_json_parse(text, n, NULL) : NULL;
  free(text);
  /* 50.2 item 2: the key this state is (state written before 4.1.1 names none: its token's key, else this Client's) */
  char sk[48] = "", tk[48] = "", owner[48];
  const char *skp = j ? tf_json_str(tf_json_get(j, "key")) : NULL, *tok = j ? tf_json_str(tf_json_get(j, "token")) : NULL;
  if (skp && strlen(skp) < sizeof sk) snprintf(sk, sizeof sk, "%s", skp);
  if (tok) tf__token_key(tok, tk);
  tf__state_owner(c->ktag, sk, tk, owner);
  /* item 3: a current-build record from before 4.1.1 is the record of the key that owned this state */
  snprintf(c->legacy_owner, sizeof c->legacy_owner, "%s", sk[0] ? c->ktag : owner);
  const int mine = !strcmp(owner, c->ktag);
  if (j) {
    const TfJson *b = tf_json_get(j, "bucket");
    c->bucket = b && b->type == TJ_NUM ? (int)b->num : -1;
    const TfJson *pn = tf_json_get(j, "pending_new_install");
    c->new_install = pn && pn->boolean;
  }
  /* another key's token, config, registration day and refusal stay its own: this Client asks for its own (the bucket and
   * the first-launch mark are the install's, for every key) */
  if (j && mine) {
    if (tok && tf__token_use(c->ktag, tok)) snprintf(c->token, sizeof c->token, "%s", tok);
    const TfJson *te = tf_json_get(j, "token_exp");
    c->token_exp = te && te->type == TJ_NUM ? (long long)te->num : 0;
    if (tf_json_str(tf_json_get(j, "etag"))) snprintf(c->etag, sizeof c->etag, "%s", tf_json_str(tf_json_get(j, "etag")));
    const TfJson *ce = tf_json_get(j, "config_exp");
    c->config_exp = ce && ce->type == TJ_NUM ? (long long)ce->num : 0;
    const char *rd = tf_json_str(tf_json_get(j, "register_day"));
    if (rd && strlen(rd) == 10) snprintf(c->register_day, sizeof c->register_day, "%s", rd);
    const char *cp0 = tf_json_str(tf_json_get(j, "config_pin"));
    if (cp0) snprintf(c->config_pin, sizeof c->config_pin, "%s", cp0);
    const char *gr = tf_json_str(tf_json_get(j, "refused"));
    if (gr && tf__stop_reason(gr)) {
      snprintf(c->gate, sizeof c->gate, "%s", gr);
      const TfJson *gc = tf_json_get(j, "refused_by_cdn");
      c->gate_cdn = gc && gc->type == TJ_BOOL && gc->boolean;
    }
    const TfJson *po = tf_json_get(j, "remove_models");
    c->purge = po && po->type == TJ_BOOL && po->boolean;
  }
  if (j) {
    tf_json_free(j);
  } else {
    c->bucket = -1;
    c->new_install = 1; /* no state yet: the first launch after install */
  }
  if (c->bucket < 0 || c->bucket > 99) {
    uint8_t r[8];
    tf_random_bytes(r, sizeof r);
    c->bucket = (int)(((uint32_t)r[0] << 8 | r[1]) % 100);
  }
  /* the stored verified config, if still valid (and this key's: another key's leaves config_exp at 0) */
  char *cp = spath(c, "config.body"), *body = NULL;
  size_t bn;
  if (mine && cp && !tf_read_file(cp, &body, &bn)) {
    if (c->config_exp > now_unix()) c->config = body;
    else free(body);
  }
  free(cp);
}

TfClientConfig tf__client_default_config(void) {
  TfClientConfig o;
  memset(&o, 0, sizeof o);
  return o;
}

TfClient *tf__client_open(const TfClientConfig *opt) {
  tf__clear_error();
  TfClientConfig o = opt ? *opt : tf__client_default_config();
  if (!o.storage_dir || !o.app_id) {
    tf__fail(TF_ERR_INVALID_ARGUMENT, "a storage folder and an app id are required");
    return NULL;
  }
  TfClient *c = (TfClient *)calloc(1, sizeof *c);
  if (!c) return NULL;
  c->created_at = tf__now_s();
  tf_mutex_init(&c->lock);
  tf_mutex_init(&c->tklock);
  tf_mutex_init(&c->tlock);
  tf_mutex_init(&c->rlock);
  tf_mutex_init(&c->send_lock);
  tf_mutex_init(&c->tm);
  tf_cond_init(&c->tcv);
  tf_mutex_init(&c->hlock);
  tf_cond_init(&c->hcv);
  c->o = o;
  c->key = dupstr(o.key);
  key_tag(c->key, c->ktag); /* section 50 */
  c->app_id = dupstr(o.app_id);
  c->platform = dupstr(o.platform ? o.platform : tf__platform_name());
  c->app_name = dupstr(o.app_name);
  c->app_version = dupstr(o.app_version ? o.app_version : "0");
  /* 4.0.1: a test build's own hosts (each its role's only host); a released build has the lists of section 28 */
  c->api = dupstr(o.api_url ? o.api_url : "https://api.quranlab.ai");
  c->cdn = dupstr(o.cdn_url ? o.cdn_url : "https://cdn.quranlab.ai/models");
  c->ep = tf__ep_new(o.api_url, o.cdn_url);
  tf__ep_set_api_client(c->ep, c); /* 4.0.5 (API_40.md 37): its api requests are counted for this Client */
  c->ep_gen = (unsigned)-1;
  /* 27.1: read once; a value the app does not know (app_version's placeholder "0", no build) is left out */
  tf__clean27(o.app_version, c->q_version);
  tf__clean27(o.app_build, c->q_build);
  c->o.app_build = NULL; /* the app's string is not kept: q_build holds what is sent */
  c->dir = dupstr(o.storage_dir);
  if (c->ep && c->dir) { /* 4.0.2 (28.11 item 3): the Retry-After holds an earlier process kept */
    char *hp = tf_path_join(c->dir, "holds.json");
    tf__ep_holds_file(c->ep, hp);
    free(hp);
  }
  c->language = dupstr(o.language ? o.language : "en");
  c->o.key = c->key;
  c->o.app_id = c->app_id;
  c->o.platform = c->platform;
  c->o.app_name = c->app_name;
  c->o.app_version = c->app_version;
  c->o.api_url = c->api;
  c->o.cdn_url = c->cdn;
  c->o.storage_dir = c->dir;
  c->o.language = c->language;
  c->o.trusted_key_hex = NULL;
  {
    uint8_t h[32];
    snprintf(c->trusted_hex, sizeof c->trusted_hex, "%s", opt && opt->trusted_key_hex ? opt->trusted_key_hex : TF_QURANLAB_KEY_HEX);
    if (strlen(opt && opt->trusted_key_hex ? opt->trusted_key_hex : TF_QURANLAB_KEY_HEX) != 64 || tf_hex_decode(c->trusted_hex, c->pk, 32)) {
      tf__fail(TF_ERR_INVALID_ARGUMENT, "trusted_key_hex is not 64 hex digits");
      tf__client_close(c);
      return NULL;
    }
    tf_sha256(c->pk, 32, h);
    tf_hex_encode(h, 8, c->kid);
  }
  size_t n = strlen(c->api);
  while (n && c->api[n - 1] == '/') c->api[--n] = 0;
  if (tf_mkdirs(c->dir)) {
    tf__fail(TF_ERR_STORAGE_FAILED, "cannot create %s", c->dir);
    tf__client_close(c);
    return NULL;
  }
  /* 24.2 first_launch: the install's first process, when no earlier start left its state (PLATFORM_CLIENT.md 2) */
  char *cj = spath(c, "client.json");
  const int first_process = cj && !tf_file_exists(cj);
  free(cj);
  load_state(c);
  c->launch_new = c->new_install; /* 37.5: read before register clears it */
  /* 4.0.5 (plan A2): the API's connection opens now, beside the rest of the start, so the launch's first call (the config,
   * the registration, the token) finds it ready; to the host the config in force puts first. Not without a key, nor for
   * an install a refusal stopped */
  if (c->key && !c->gate[0]) tf__ep_preconnect(tf__client_endpoints(c));
  save_state(c);
  tf__rep_attach(c, first_process); /* the error reports of this process are this Client's */
  /* SPEC 15.3: a start that finds a remembered refusal, or a removal an earlier run owes,
   * removes the models before the Client does anything else */
  if (c->gate[0] || c->purge) tf__store_purge(c);
  tf__sharing_init(c);
  tf__share_init(c);
  tf__share_sweep(c); /* 3.0.1: recordings an earlier run's stop left behind (the process died, a file was in use) */
  /* telemetry: opening a client is a launch; the 15 minutes run from here */
  c->last_seal = now_unix();
  tf__telemetry_add(c, "launches", 1);
  tf__client_session_close(c); /* 17.8: a session an earlier process left open (it ended without closing it) */
  return c;
}

static void timer_stop(TfClient *c);
static int telemetry_send_point(TfClient *c);

/* 4.0.2: a Model's or Session's call holds the Client while it uses it (taken under the Model's link, so never after
 * the Client's destroy detached the Model); the destroy waits until no call holds it, then frees it */
void tf__client_hold(TfClient *c) {
  tf_mutex_lock(&c->hlock);
  c->holds++;
  tf_mutex_unlock(&c->hlock);
}
void tf__client_unhold(TfClient *c) {
  if (!c) return;
  tf_mutex_lock(&c->hlock);
  if (--c->holds == 0) tf_cond_signal(&c->hcv);
  tf_mutex_unlock(&c->hlock);
}
void tf__client_wait_unheld(TfClient *c) {
  tf_mutex_lock(&c->hlock);
  while (c->holds > 0) tf_cond_wait_ms(&c->hcv, &c->hlock, 100);
  tf_mutex_unlock(&c->hlock);
}

void tf__client_cancel_calls(TfClient *c, int on) {
  if (on) {
    tf__http_cancel(&c->cancel);
    tf__share_cancel(c); /* the uploader's calls carry its own flag (3.0.1) */
  } else {
    c->cancel = 0;
  }
}

void tf__client_close(TfClient *c) {
  if (!c) return;
  timer_stop(c);
  /* 4.1.0: a take's ayah search that still waits for the app's report runs now (a killed process leaves it to the next
   * start's recovery) */
  if (!tf__client_test_kill) tf__recited_settle(c, 0);
  c->cancel = 0; /* the last send point below is a request of its own */
  /* closing the client is a send point (what is not sent stays on disk for the next launch) */
  if (!tf__learner_test_kill) tf__client_session_close(c); /* 17.8: the Client's end closes the analytics session */
  if (tf__client_test_kill) {
    /* tests: the process ended here, with no send point */
  } else if (c->key && tf__client_telemetry_on(c)) {
    telemetry_send_point(c);
  } else if (c->key) {
    tf__rep_send(c); /* the error reports' send point all the same (24.6) */
  }
  tf__rep_detach(c);
  tf__pm_client_gone(c); /* the Core stays while a Model of it is open */
  tf__share_free(c);
  tf__sharing_free(c);
  free(c->key);
  free(c->app_id);
  free(c->platform);
  free(c->app_name);
  free(c->app_version);
  free(c->api);
  free(c->cdn);
  tf__ep_free(c->ep);
  free(c->dir);
  free(c->language);
  free(c->config);
  tf_cond_destroy(&c->tcv);
  tf_mutex_destroy(&c->tm);
  tf_cond_destroy(&c->hcv);
  tf_mutex_destroy(&c->hlock);
  tf_mutex_destroy(&c->send_lock);
  tf_mutex_destroy(&c->tlock);
  tf_mutex_destroy(&c->rlock);
  tf_mutex_destroy(&c->tklock);
  tf_mutex_destroy(&c->lock);
  free(c);
}

/* ------------------------------------------------------------------ token (unattested: native has no attestation) */
/* 28.3: a token answer is taken on a host only with a token in it */
static int token_taken(void *user, const TfHttpResponse *r) {
  (void)user;
  TfJson *j = r->status == 200 ? tf_json_parse(r->body, r->body_n, NULL) : NULL;
  const char *t = tf_json_str(tf_json_get(j, "token"));
  const int ok = t && *t && strlen(t) < 1024;
  tf_json_free(j);
  return ok;
}
/* Called with no Client lock held: the renewal's request runs without it. One renewal at a time (tklock); the token is
 * read and written under the Client's lock */
static int ensure_token(TfClient *c) {
  tf_mutex_lock(&c->lock);
  int fresh = c->token[0] && c->token_exp - now_unix() > 3600;
  tf_mutex_unlock(&c->lock);
  if (fresh) return 0;
  /* the token's lock as call_lock takes the Client's: under an open's deadline, waited for no longer than it */
  if (t_deadline <= 0) {
    tf_mutex_lock(&c->tklock);
  } else {
    while (!tf_mutex_trylock(&c->tklock)) {
      if (tf__now_s() >= t_deadline) {
        tf__http_answer_none();
        const int rc = tf__fail(TF__ERR_NETWORK, "no answer within the time a model open waits for a lease");
        tf__cause("attest", "timeout", 0, NULL, NULL);
        return rc;
      }
      tf__sleep_ms(20);
    }
  }
  tf_mutex_lock(&c->lock);
  fresh = c->token[0] && c->token_exp - now_unix() > 3600; /* another thread's renewal meanwhile */
  tf_mutex_unlock(&c->lock);
  if (fresh) {
    tf_mutex_unlock(&c->tklock);
    return 0;
  }
  TfBuf b;
  tf_buf_init(&b);
  tf_buf_puts(&b, "{\"platform\":");
  tf_buf_json_str(&b, c->platform);
  tf_buf_puts(&b, ",\"bundle_id\":");
  tf_buf_json_str(&b, c->app_id);
  tf_buf_puts(&b, "}");
  Call k = {"POST", "/v1/attest", b.p, 0, NULL, token_taken, NULL, 0};
  TfHttpResponse r;
  t_token = 1;
  int rc = call(c, &k, &r);
  t_token = 0;
  tf_buf_free(&b);
  if (rc) {
    tf_mutex_unlock(&c->tklock);
    return rc;
  }
  if (r.status != 200) {
    tf_mutex_lock(&c->lock);
    note_refusal(c, &r);
    tf_mutex_unlock(&c->lock);
    rc = tf__fail(TF__ERR_HTTP, "token: HTTP %d %s", r.status, r.body ? r.body : "");
    tf_http_response_free(&r);
    tf_mutex_unlock(&c->tklock);
    return rc;
  }
  TfJson *j = tf_json_parse(r.body, r.body_n, NULL);
  const char *t = tf_json_str(tf_json_get(j, "token"));
  const TfJson *e = tf_json_get(j, "expires_in");
  if (!t || strlen(t) >= sizeof c->token) {
    tf__cause("attest", "invalid_answer", r.status, NULL, NULL); /* a 200 that is not what was asked for */
    tf__cause_silent();
    rc = tf__fail(TF__ERR_HTTP, "token: no token in the answer");
  } else {
    tf_mutex_lock(&c->lock);
    snprintf(c->token, sizeof c->token, "%s", t);
    c->token_exp = now_unix() + (e && e->type == TJ_NUM ? (long long)e->num : 3600);
    save_state(c);
    tf_mutex_unlock(&c->lock);
  }
  tf_json_free(j);
  tf_http_response_free(&r);
  tf_mutex_unlock(&c->tklock);
  return rc;
}

/* ------------------------------------------------------------------ register */
/* Once per UTC day per install (2.0.1: the server counts daily active installs; launches go in the telemetry): the
 * day stamp is written only after a 200, so a failed attempt is tried again (and new_install survives it). */
int tf__client_register(TfClient *c) {
  tf__clear_error();
  if (!c) return tf__fail(TF_ERR_INVALID_ARGUMENT, "no client");
  char today[11];
  day_utc(today, 0);
  if (!strcmp(c->register_day, today)) return 0;
  TfBuf b;
  tf_buf_init(&b);
  tf_buf_puts(&b, "{\"platform\":");
  tf_buf_json_str(&b, c->platform);
  tf_buf_puts(&b, ",\"bundle_id\":");
  tf_buf_json_str(&b, c->app_id);
  if (c->app_name && *c->app_name) {
    tf_buf_puts(&b, ",\"app_name\":");
    tf_buf_json_str(&b, c->app_name);
  }
  /* 4.0.1 (27.1): register sends the same cleaned app_version as the config request, or its placeholder "0" (4.0.0
   * sent the app's string as it was, which the server refuses with 400 when it is not of the form it takes) */
  tf_buf_puts(&b, ",\"app_version\":");
  tf_buf_json_str(&b, c->q_version[0] ? c->q_version : "0");
  tf_buf_printf(&b, ",\"sdk_version\":\"%s\",\"new_install\":%s}", TF_SDK_VERSION, c->new_install ? "true" : "false");
  Call k = {"POST", "/v1/register", b.p, 1, NULL};
  TfHttpResponse r;
  int rc = call(c, &k, &r);
  tf_buf_free(&b);
  if (rc) return rc;
  if (r.status == 200) {
    tf_mutex_lock(&c->lock);
    snprintf(c->register_day, sizeof c->register_day, "%s", today);
    c->new_install = 0;
    save_state(c);
    tf_mutex_unlock(&c->lock);
  } else {
    note_refusal(c, &r);
    rc = tf__fail(TF__ERR_HTTP, "register: HTTP %d %s", r.status, r.body ? r.body : "");
  }
  tf_http_response_free(&r);
  return rc;
}

/* ------------------------------------------------------------------ config */
/* Verify a config body as received: kid pinned, Ed25519 over the exact bytes, v 1, expires_at in the future.
 * Returns 0 and the expiry, or TF__ERR_CONFIG. Exposed for the tests (the recorded fixtures). */
/* a config that does not verify: the cause (24.3 signature, parse, expired) and the internal error */
static int config_bad(const char *reason, const char *text, const char *arg) {
  tf__cause("config", reason, 200, NULL, NULL);
  return tf__fail(TF__ERR_CONFIG, text, arg);
}
int tf__verify_config(const uint8_t pk[32], const char *kid_pinned, const char *body, size_t n, const char *sig_header,
                      const char *kid, long long now, long long *expires) {
  if (!kid || _tf_strnicmp(kid, kid_pinned, 17)) return config_bad("signature", "config: unknown key id %s", kid ? kid : "");
  if (!sig_header || strncmp(sig_header, "ed25519=", 8)) return config_bad("signature", "config: no ed25519 signature%s", "");
  uint8_t sig[70];
  if (tf_base64_decode(sig_header + 8, sig, sizeof sig) != 64) return config_bad("signature", "config: malformed signature%s", "");
  if (!tf_ed25519_verify(sig, (const uint8_t *)body, n, pk)) return config_bad("signature", "config: the signature does not verify%s", "");
  TfJson *j = tf_json_parse(body, n, NULL);
  const TfJson *v = tf_json_get(j, "v"), *e = tf_json_get(j, "expires_at");
  int rc = 0;
  if (!v || v->type != TJ_NUM || v->num != 1) rc = config_bad("parse", "config: v is not 1%s", "");
  else if (!e || e->type != TJ_NUM || (long long)e->num <= now) rc = config_bad("expired", "config: expired%s", "");
  else if (expires) *expires = (long long)e->num;
  tf_json_free(j);
  return rc;
}

void tf__client_check_latest(TfClient *c);
static void check_pin(TfClient *c);
/* 28.3: a config answer is taken on a host only when it verifies (any other 200 is that host unreachable) */
static int config_taken(void *user, const TfHttpResponse *r) {
  const TfClient *c = (const TfClient *)user;
  if (r->status != 200 || !r->body) return 0;
  TfErrSave *keep = tf__error_save();
  long long exp = 0;
  const int ok = !tf__verify_config(c->pk, c->kid, r->body, r->body_n, r->signature, r->key_id, now_unix(), &exp);
  tf__cause_clear(); /* the check of one host's answer is no cause: the answer the request ends on is checked again */
  tf__error_restore(keep, 1);
  return ok;
}
int tf__client_refresh_config(TfClient *c) {
  tf__clear_error();
  if (!c) return tf__fail(TF_ERR_INVALID_ARGUMENT, "no client");
  char inm[120];
  /* SPEC 2a: a pinned model version goes with the request; the server answers that version's build for this SDK.
   * 4.0.1 (APP_VERSION_40.md 27.1): then the app's version and build, each left out when not known; with neither the
   * request is byte for byte 4.0.0's */
  TfBuf pb;
  tf_buf_init(&pb);
  tf_buf_printf(&pb, "/v1/config?bucket=%d&sdk=%s", c->bucket, TF_SDK_VERSION);
  if (c->pin[0]) tf_buf_printf(&pb, "&model_version=%s", c->pin);
  query_value(&pb, "app_version", c->q_version);
  query_value(&pb, "app_build", c->q_build);
  if (!pb.p) return tf__fail(TF_ERR_ENGINE_FAILED, "out of memory");
  /* within 1 h of expiry: ask without If-None-Match for a freshly signed body */
  const int conditional = c->config && c->etag[0] && c->config_exp - now_unix() > 3600 && !strcmp(c->pin, c->config_pin);
  snprintf(inm, sizeof inm, "if-none-match: %s", c->etag);
  Call k = {"GET", pb.p, NULL, 1, conditional ? inm : NULL, config_taken, c, conditional};
  TfHttpResponse r;
  int rc = call(c, &k, &r);
  tf_buf_free(&pb);
  if (rc) return rc;
  if (r.status == 304 && c->config) {
    tf_http_response_free(&r);
    c->config_fresh = 1;
    return 0;
  }
  if (r.status != 200) {
    note_refusal(c, &r);
    if (r.status < 300 || r.status == 304) { /* a 2xx that is not the config, a 304 for none held (call: the rest) */
      tf__cause("config", "invalid_answer", r.status, NULL, NULL);
      tf__cause_silent();
    }
    rc = tf__fail(TF__ERR_HTTP, "config: HTTP %d", r.status);
    tf_http_response_free(&r);
    return rc;
  }
  long long exp = 0;
  rc = tf__verify_config(c->pk, c->kid, r.body, r.body_n, r.signature, r.key_id, now_unix(), &exp);
  if (rc) {
    tf__cause_silent(); /* 24.1: the launch goes on with the stored config, or none */
    tf__client_report_issue(c, "signature_invalid", "config", NULL);
    tf_http_response_free(&r);
    return rc; /* the last good config stays */
  }
  tf_mutex_lock(&c->lock);
  free(c->config);
  c->config = r.body;
  r.body = NULL;
  c->config_exp = exp;
  c->config_gen++; /* 28.2: the next request takes this config's lists */
  c->config_fresh = 1;
  snprintf(c->etag, sizeof c->etag, "%s", r.etag);
  snprintf(c->config_pin, sizeof c->config_pin, "%s", c->pin);
  char *p = spath(c, "config.body");
  if (p) tf_write_file(p, c->config, strlen(c->config));
  free(p);
  save_state(c);
  tf_mutex_unlock(&c->lock);
  tf_http_response_free(&r);
  tf__client_check_latest(c);
  check_pin(c);
  /* 2.0.3: a config that turns sharing off, or sets another join window, reaches a recording that waits for its
   * next take now, not at the end of the window it started with */
  tf__share_window_check(c);
  /* a config that turns the switch on for a learner who said yes before: the uploader starts now, not at the next
   * launch (tf_sharing.c uploads_start) */
  if (tf__client_sharing_state(c)) tf__sharing_outbox_resume(c);
  tf__rep_config(c); /* 24.5: flags.issues */
  return 0;
}

/* ------------------------------------------------------------------ the developer's log and sdk_latest */
/* debug builds only (the app's TfClientConfig.debug_build: the library itself is always a release build, so its
 * own NDEBUG says nothing about the app); the app's callback, or stderr without one */
void tf__client_log(TfClient *c, int level, const char *message) {
  if (!c || !c->o.debug_build || !message) return;
  if (c->o.on_log) c->o.on_log(c->o.log_user, level, message);
  else fprintf(stderr, "tajweedformer: %s\n", message);
}
/* dotted numbers only ("2", "2.0", "2.0.1", up to 4 parts of up to 9 digits); 0 for anything else */
static int parse_version(const char *s, long part[4], int *n) {
  *n = 0;
  if (!s || !*s) return 0;
  while (*n < 4) {
    int digits = 0;
    long v = 0;
    while (*s >= '0' && *s <= '9' && digits < 10) v = v * 10 + (*s++ - '0'), digits++;
    if (!digits || digits > 9) return 0;
    part[(*n)++] = v;
    if (!*s) return 1;
    if (*s != '.') return 0;
    s++;
  }
  return 0;
}
/* 1 when a is a newer version than b; junk is never newer */
static int version_newer(const char *a, const char *b) {
  long pa[4] = {0}, pb[4] = {0};
  int na, nb;
  if (!parse_version(a, pa, &na) || !parse_version(b, pb, &nb)) return 0;
  for (int i = 0; i < 4; ++i) {
    const long x = i < na ? pa[i] : 0, y = i < nb ? pb[i] : 0;
    if (x != y) return x > y;
  }
  return 0;
}
/* 4.0.5 (38.9): the live server takes the continuity fields of a downloads entry from SDK 4.0.5 bodies only (it answers 400
 * "from SDK 4.0.5" to an earlier sdk_version, which would drop the whole delta), so they go out once this SDK says 4.0.5
 * or later: the release's version bump turns them on (tests: tf__sdk_version_test) */
extern const char *tf__sdk_version_test;
static int continuity_sdk(void) {
  const char *v = tf__sdk_version_test ? tf__sdk_version_test : TF_SDK_VERSION;
  return !version_newer("4.0.5", v);
}
/* The verified config's optional "sdk_latest": {"version","severity","url"} for the app's platform. A newer version
 * than this SDK's is logged once per client, at warning level, in debug builds only; a missing or malformed field
 * (not an object, a version that is not dotted numbers, severity not a short lower-case word, url not https) is
 * ignored without an error. Tried and rejected: an error code or a callback of its own (the app needs nothing
 * more than the line in its debug log). */
void tf__client_check_latest(TfClient *c) {
  tf_mutex_lock(&c->lock);
  TfJson *j = c->config && c->config_exp > now_unix() ? tf_json_parse(c->config, strlen(c->config), NULL) : NULL;
  tf_mutex_unlock(&c->lock);
  const TfJson *l = tf_json_get(j, "sdk_latest");
  const char *v = tf_json_str(tf_json_get(l, "version")), *sev = tf_json_str(tf_json_get(l, "severity"));
  const char *url = tf_json_str(tf_json_get(l, "url"));
  int ok = l && l->type == TJ_OBJ && v && sev && url && *sev && strlen(sev) <= 32 && !strncmp(url, "https://", 8) && strlen(url) < 512;
  for (const char *p = sev; ok && *p; ++p) ok = (*p >= 'a' && *p <= 'z') || *p == '_' || *p == '-';
  for (const char *p = url; ok && *p; ++p) ok = (unsigned char)*p > 0x20 && (unsigned char)*p < 0x7f;
  if (ok && version_newer(v, TF_SDK_VERSION) && !c->latest_logged && c->o.debug_build) {
    char line[700];
    snprintf(line, sizeof line, "Quran Lab SDK %s is available (%s), you have %s: %s", v, sev, TF_SDK_VERSION, url);
    tf__client_log(c, TF_LOG_WARNING, line);
    c->latest_logged = 1;
  }
  /* kept for tf_client_diagnose, whatever the build */
  snprintf(c->latest, sizeof c->latest, "%s", ok && tf__is_model_version(v) ? v : "");
  tf_json_free(j);
}

const char *tf__client_config_json(TfClient *c) {
  if (!c || !c->config) return NULL;
  if (c->config_exp <= now_unix()) return NULL;
  return c->config;
}
/* 4.1.0: the reference pack the verified config in force names: 1 and *out; 0 when it names none (or
 * names one not well formed); -1 when no config is in force */
int tf__client_reference_pack(TfClient *c, TfRefPack *out) {
  memset(out, 0, sizeof *out);
  if (!c) return -1;
  tf_mutex_lock(&c->lock);
  const int rc = c->config && c->config_exp > now_unix() ? tf__reference_config_pack(c->config, out) : -1;
  tf_mutex_unlock(&c->lock);
  return rc;
}

/* SPEC 2a: when the server cannot give the pinned version to this SDK it answers its normal choice plus
 * "pin": {"version", "status": "unavailable"}; a debug build logs that once per answer. */
static void check_pin(TfClient *c) {
  if (!c->pin[0] || !c->o.debug_build) return;
  char status[32];
  if (tf__client_pin_status(c, status, sizeof status) && strcmp(status, "ok")) {
    char line[160];
    snprintf(line, sizeof line, "the pinned model version %s is %s for this SDK; Quran Lab's choice is used", c->pin, status);
    tf__client_log(c, TF_LOG_WARNING, line);
  }
}
/* the config's answer to the pin: its status ("unavailable", ...) copied into out and 1; 0 when the config has no
 * "pin" entry (the pin was honoured, or none was sent) */
int tf__client_pin_status(TfClient *c, char *out, size_t n) {
  tf_mutex_lock(&c->lock);
  TfJson *j = c->config && c->config_exp > now_unix() ? tf_json_parse(c->config, strlen(c->config), NULL) : NULL;
  tf_mutex_unlock(&c->lock);
  const char *st = tf_json_str(tf_json_get(tf_json_get(j, "pin"), "status"));
  if (st) snprintf(out, n, "%s", st);
  tf_json_free(j);
  return st != NULL;
}
/* the signed config's inference.context (SPEC section 3): the portal's Response time setting. Any string here; the
 * Model ignores one its build does not have. */
const char *tf__client_inference_context(TfClient *c, char *out, size_t n) {
  tf_mutex_lock(&c->lock);
  TfJson *j = c->config && c->config_exp > now_unix() ? tf_json_parse(c->config, strlen(c->config), NULL) : NULL;
  tf_mutex_unlock(&c->lock);
  const char *ctx = tf_json_str(tf_json_get(tf_json_get(j, "inference"), "context"));
  const int ok = ctx && *ctx && strlen(ctx) < n;
  if (ok) snprintf(out, n, "%s", ctx);
  tf_json_free(j);
  return ok ? out : NULL;
}
const char *tf__client_config_state(TfClient *c) {
  if (c->config && c->config_exp > now_unix()) return "fresh"; /* a verified config that has not expired is in force */
  return c->config_exp > 0 ? "stale" : "none";                 /* the stored config is past its expires_at */
}

/* flags.<name> of the verified config; `dflt` when absent */
int tf__client_flag(const TfClient *c, const char *name, int dflt) {
  tf_mutex_lock((TfMutex *)&c->lock);
  if (!c->config || c->config_exp <= now_unix()) {
    tf_mutex_unlock((TfMutex *)&c->lock);
    return dflt;
  }
  TfJson *j = tf_json_parse(c->config, strlen(c->config), NULL);
  tf_mutex_unlock((TfMutex *)&c->lock);
  const TfJson *f = tf_json_get(tf_json_get(j, "flags"), name);
  const int v = f && f->type == TJ_BOOL ? f->boolean : dflt;
  tf_json_free(j);
  return v;
}
/* flags.<name> of the verified config when it is a whole number lo to hi; `dflt` when it is absent, anything else (a
 * boolean, a string, a fraction, a number outside the range) or no config is in force */
int tf__client_flag_int(const TfClient *c, const char *name, int lo, int hi, int dflt) {
  tf_mutex_lock((TfMutex *)&c->lock);
  if (!c->config || c->config_exp <= now_unix()) {
    tf_mutex_unlock((TfMutex *)&c->lock);
    return dflt;
  }
  TfJson *j = tf_json_parse(c->config, strlen(c->config), NULL);
  tf_mutex_unlock((TfMutex *)&c->lock);
  const TfJson *f = tf_json_get(tf_json_get(j, "flags"), name);
  const int v = tf_json_is_int(f) && f->num >= lo && f->num <= hi ? (int)f->num : dflt;
  tf_json_free(j);
  return v;
}
/* 4.0.5 (SPLIT_40.md 35.2): flags.download_split, read at the start of each download from the config in force, and the
 * day's draw of whether this download is in its share */
void tf__client_split_switch(TfClient *c, TfSplitSwitch *out, int *in_share) {
  memset(out, 0, sizeof *out);
  if (in_share) *in_share = 0;
  if (!c) return;
  tf_mutex_lock(&c->lock);
  TfJson *j = c->config && c->config_exp > now_unix() ? tf_json_parse(c->config, strlen(c->config), NULL) : NULL;
  tf_mutex_unlock(&c->lock);
  tf__split_switch_parse(tf_json_get(tf_json_get(j, "flags"), "download_split"), out);
  tf_json_free(j);
  if (!in_share || out->share <= 0) return;
  uint8_t seed[16];
  char *p = spath(c, "split_seed"), *text = NULL;
  size_t n = 0;
  int have = p && !tf_read_file(p, &text, &n) && n == 16;
  if (have) memcpy(seed, text, 16);
  free(text);
  if (!have && p && !tf_random_bytes(seed, sizeof seed)) have = !tf_write_file(p, seed, sizeof seed); /* never sent */
  free(p);
  char day[11];
  day_utc(day, 0);
  *in_share = have && tf__split_in_share(out->share, seed, day);
}
/* flags.upload_trust[platform]: "off", "capped" or "attested"; "" when the config has no entry (desktop then uploads
 * at the capped tier) */
void tf__client_upload_trust(const TfClient *c, char *out, size_t n) {
  snprintf(out, n, "%s", "");
  tf_mutex_lock((TfMutex *)&c->lock);
  if (!c->config) {
    tf_mutex_unlock((TfMutex *)&c->lock);
    return;
  }
  TfJson *j = tf_json_parse(c->config, strlen(c->config), NULL);
  tf_mutex_unlock((TfMutex *)&c->lock);
  const char *t = tf_json_str(tf_json_get(tf_json_get(tf_json_get(j, "flags"), "upload_trust"), c->platform));
  if (t) snprintf(out, n, "%s", t);
  tf_json_free(j);
}

/* ------------------------------------------------------------------ telemetry v2 */
/* SDK 3.0.0 (SPEC section 6). What the SDK measures itself, per cohort (one per model version, build, context and
 * backend): sessions, minutes, chunks, aborted, fallbacks, self_test, latency_ms, rtf, cold_start_ms,
 * model_load_ms, thermal, margin, confidence (6.1, kept from 2.x), and takes, audio_s, speech_s, silence_s, tokens
 * per head and compute_s (6.2, each left out when zero). Nothing derived from scoring or settings is left: no
 * preset, word level, classes, madd or words per cohort. What the app reports through tf_session_report_recited
 * and tf_client_report_checks (6.3): ayahs, surah_ayahs, coverage, words, rule_checks, rule_flags, named in the
 * body's "reported" list so the portal labels them. Never audio, text, ids or times. */
#define NB(a) ((int)(sizeof(a) / sizeof((a)[0])))
static const char *const kFb[] = {"non_finite", "deadline", "ane_unavailable", "npu_unavailable", "model_load", "thermal", "memory", "other"};
static const char *const kLat[] = {"le_5", "le_10", "le_20", "le_40", "le_80", "le_160", "le_320", "gt_320"};
static const double kLatV[] = {5, 10, 20, 40, 80, 160, 320};
static const char *const kRtf[] = {"le_0_1", "le_0_25", "le_0_5", "le_1", "gt_1"};
static const double kRtfV[] = {0.1, 0.25, 0.5, 1};
static const char *const kMs[] = {"le_250", "le_500", "le_1000", "le_2000", "le_4000", "gt_4000"};
static const double kMsV[] = {250, 500, 1000, 2000, 4000};
static const char *const kMargin[] = {"le_0_5", "le_1", "le_2", "le_4", "le_8", "gt_8"};
static const double kMarginV[] = {0.5, 1, 2, 4, 8};
static const char *const kConf[] = {"le_0_5", "le_0_7", "le_0_8", "le_0_9", "le_0_95", "gt_0_95"};
static const double kConfV[] = {0.5, 0.7, 0.8, 0.9, 0.95};

typedef struct {
  char revision[32], build[41], context[16], backend[16];
  long long sessions, chunks, aborted, takes;
  double minutes;
  /* 6.2, whole units so that sums stay exact: ms of audio, of speech and of silence; microseconds of compute */
  long long audio_ms, speech_ms, silence_ms, compute_us;
  long long fb[8], st[2], lat[8], rtf[5], cold[6], load[6], thermal[2], margin[6], conf[6];
  long long tokens[TF_HEAD_COUNT];
} Cohort;
#define MAX_RULES 32 /* distinct rules a day; later ones are dropped (SPEC 6.3) */
#define MAX_DOWNLOADS 8 /* builds with a download a day (the server takes at most 8 entries) */
typedef struct {
  char name[25];
  long long checks, flags;
} Rule;
/* 4.0.5 (API_40.md 37.4): one (host, route) of the day's API requests since the last delta (Day.api) */
typedef struct {
  char host[TF_EP_HOST];
  int route, day_first;
  long long requests, fail[TF_CLS_N], total[9], new_conn, reused, connect[9], proto[3];
  struct {
    char to[TF_EP_HOST];
    int why;
    long long n;
  } mv[TF_API_MOVES];
  int n_mv;
} ApiEntry;
#define MAX_TAKE_IDS 32 /* the recited take ids a day keeps (local only: a take is counted once, 17.6) */
typedef struct {
  Cohort co[16];
  int n;
  long long launches, share_asked, share_yes, share_no;
  /* 4.0 (17.1): measured by the SDK; the app's fallback in app_ayahs and app_surah_ayahs */
  long long ayahs, words, surah_ayahs[115];
  long long app_ayahs, app_surah_ayahs[115];
  long long rt[6]; /* recited_takes: measured, context, none, app, recovered, dropped (17.8; flags.metrics.health false: off) */
  /* 17.9, the app's judgement (flags.metrics.judged false: off) */
  long long j_ayahs, j_correct, j_incorrect, j_mistakes, j_measured, j_unpaired, j_surah[115], c_surah[115];
  long long j_first, j_first_correct, j_repeat, j_repeat_correct, tenure[4][2];
  /* 17.8: measured ayahs per juz, measured ayahs again in a session, finished takes and closed sessions by their
   * seconds of audio, speech by the learner's local hour (ms), the lease's requests */
  long long juz[31], repeat_ayahs, take_n[8], session_n[7], hour_ms[24], lease_ok, lease_failed[6];
  unsigned long long ids[MAX_TAKE_IDS];
  int n_ids;
  Rule rules[MAX_RULES];
  int n_rules;
  /* model downloads: per build, the attempts that ended and the bytes fetched */
  struct {
    char revision[32], build[41];
    long long bytes, success, failed, resumed;
    long long fr[6]; /* 24.8 failure_reasons, kFailure's order */
    /* 4.0.5 (38.8): resumed_kb, resume_ms (9 counts), continued (start, call, system), restarted (38.6's reasons) */
    long long resumed_kb, resume_ms[9], cont[3], restarted[5];
  } dl[MAX_DOWNLOADS];
  int n_dl;
  /* 4.0.2 (STEERING_40.md 34.6): per models host, the day's model requests, kept from the first start; sent only
   * while tf__telemetry_hosts is set */
  struct {
    char host[TF_EP_HOST];
    long long files, bytes, requests, unreachable, hedged, slow_switches, ttfb[9], kbps[10];
    /* 4.0.5 (SPLIT_40.md 35.9): probes, would_probe, gain's 6 counts, the bytes wasted (sent as kB), arms (count ended,
     * count failed, acted ended, acted failed); on disk always, in a delta while tf__telemetry_split is set */
    long long probes, would_probe, gain[6], wasted_b, arms[4];
    /* 4.0.5 (34.9.1): fail by class, proto (h1, h2, h3); day_first is set only as a delta is sealed (34.9.4) */
    long long fail[TF_CLS_N], proto[3];
    int day_first;
    /* 34.9.7: the requests that left this host, by (to, why), and the files' and downloads' outcomes */
    struct {
      char to[TF_EP_HOST];
      int why;
      long long n;
    } mv[8];
    int n_mv;
    long long out[6], out_failed[TF_CLS_N]; /* moved, (failed: out_failed), cancelled, paused, ready, not_ready */
  } hs[TF_HOSTS_MAX];
  int n_hs;
  char hs_rid[33]; /* 34.9.2: the report id of a hosts-only seal in progress (the pending file's intent, for a restart) */
  /* ---- 4.0.5 (API_40.md 37.4, 37.5): the API requests per (host, route) since the last delta, and the first asks' times
   * to a ready model; on disk always, in a delta while tf__telemetry_api / tf__telemetry_ready are set. day_first only in
   * a delta (set when it is sealed) */
  ApiEntry api[TF_API_MAX];
  int n_api;
  long long ready_first[9], ready_later[9], ready_not;
  int has_ready, ready_day_first;
  /* 4.1.0 (ANALYTICS_40.md 22.7): the measured takes that held each ayah, by the ayah's place in the mushaf (0 to 6,235),
   * counted with ayahs in the same write. 25 kB: callers that hold more than one Day keep them on the heap */
  uint32_t ay[TF_AYAHS];
} Day;
/* 22.7: an ayah's place in the mushaf (0 to 6,235: Hafs, the table reportRecited checks), -1 for none */
static int ayah_at(int surah, int ayah) {
  if (surah < 1 || surah > 114 || ayah < 1 || ayah > tf__ayah_count(surah)) return -1;
  int at = ayah - 1;
  for (int k = 1; k < surah; ++k) at += tf__ayah_count(k);
  return at;
}
static void ayah_of(int at, int *surah, int *ayah) {
  int k = 1;
  while (k < 114 && at >= tf__ayah_count(k)) at -= tf__ayah_count(k++);
  *surah = k;
  *ayah = at + 1;
}
/* what a delta of the day would carry: 0 when nothing (with_api 0: leaving out the api entries) */
static long long day_content(const Day *d, int with_api) {
  long long any = d->n + d->launches + d->ayahs + d->words + d->share_asked + d->share_yes + d->share_no + d->n_rules + d->n_dl + d->app_ayahs + d->j_ayahs +
                  d->j_unpaired + d->repeat_ayahs + d->lease_ok + (tf__telemetry_hosts ? d->n_hs : 0) + (with_api && tf__telemetry_api ? d->n_api : 0) +
                  (tf__telemetry_ready ? d->has_ready : 0);
  for (int s = 1; s <= 114; ++s) any += d->surah_ayahs[s] + d->app_surah_ayahs[s];
  for (int i = 0; i < 6; ++i) any += d->rt[i];
  for (int i = 0; i < 31; ++i) any += d->juz[i];
  for (int i = 0; i < 24; ++i) any += d->hour_ms[i];
  for (int i = 0; i < 8; ++i) any += d->take_n[i];
  for (int i = 0; i < 7; ++i) any += d->session_n[i];
  for (int i = 0; i < 6; ++i) any += d->lease_failed[i];
  for (int i = 0; i < TF_AYAHS && !any; ++i) any += d->ay[i];
  return any;
}
static int day_empty(const Day *d) { return day_content(d, 1) == 0; }
/* 4.0.5 (API_40.md 37.4): an idle delta, whose only content would be api entries of the events route, none of them with a
 * failure. It is not sealed at a send point: its counts wait for a delta with anything else (a count of PLATFORM_CLIENT 6,
 * hosts, ready, api of another route), or for a failure, which sends them at the next send point; at 00:00 UTC they are
 * dropped, never sent alone. Without it every delta carried the send before it, and an idle Client posted forever. */
static int day_idle(const Day *d) {
  int events = -1;
  for (int r = 0; r < TF_API_ROUTES; ++r)
    if (!strcmp(tf__api_routes[r], "events")) events = r;
  if (!tf__telemetry_api || d->n_api <= 0 || day_content(d, 0)) return 0;
  for (int i = 0; i < d->n_api; ++i) {
    if (d->api[i].route != events) return 0;
    for (int k = 0; k < TF_CLS_N; ++k)
      if (d->api[i].fail[k]) return 0;
  }
  return 1;
}
static const char *const kRt[6] = {"measured", "context", "none", "app", "recovered", "dropped"};
/* 4.0.5 (38.8) */
static const char *const kContinued[3] = {"start", "call", "system"};
static const char *const kRestarted[5] = {"validator", "too_long", "hash", "map", "other"};
static const double kResumeMsV[8] = {250, 500, 1000, 2000, 5000, 10000, 30000, 60000};
/* 4.0.5 (34.9.1, 34.9.7): the HTTP versions, a move's whys (the classes, then slow and hedge), the outcomes */
static const char *const kProto[3] = {"h1", "h2", "h3"};
static const char *const kMoveWhy[TF_CLS_N + 2] = {"offline", "dns", "connect", "tls", "timeout", "no_answer", "http_3xx", "http_403", "http_404",
                                                   "http_429", "http_4xx", "http_503", "http_5xx", "cut", "bad_body", "slow", "hedge"};
static const char *const kOutcome[6] = {"moved", "failed", "cancelled", "paused", "ready", "not_ready"};
/* 17.8's histograms and causes, 17.9's keys and tenure buckets (the Apple SDK's RecitedDay, the same names) */
static const char *const kTakeS[8] = {"le_5", "le_15", "le_30", "le_60", "le_120", "le_300", "le_600", "gt_600"};
static const double kTakeSV[7] = {5, 15, 30, 60, 120, 300, 600};
static const char *const kSessionS[7] = {"le_60", "le_300", "le_600", "le_1200", "le_1800", "le_3600", "gt_3600"};
static const double kSessionSV[6] = {60, 300, 600, 1200, 1800, 3600};
static const char *const kLeaseCause[6] = {"offline", "refused", "expired", "clock", "attestation", "other"};
static const char *const kFailure[6] = {"network", "http", "hash_mismatch", "signature", "storage", "other"}; /* 24.8 */
static const char *const kTenure[4] = {"w1", "w2_4", "m2_3", "later"};
static const char *const kJudged[10] = {"ayahs", "correct", "incorrect", "mistakes", "first", "first_correct", "repeat", "repeat_correct", "measured", "unpaired"};
static long long *judged_slot(Day *d, int k) {
  long long *const s[10] = {&d->j_ayahs, &d->j_correct, &d->j_incorrect, &d->j_mistakes, &d->j_first, &d->j_first_correct, &d->j_repeat,
                            &d->j_repeat_correct, &d->j_measured, &d->j_unpaired};
  return s[k];
}
/* the facts sealed into a day's first delta (17.8 learner, learner_gap, streak) and once per week (17.9 trend) */
typedef struct {
  int learner, l[5];
  char gap[8], streak[8];
  int trend;
  char trend_v[16];
} Facts;
static _Thread_local const Facts *t_facts; /* day_body's, while finish_seal writes a delta */
static _Thread_local int t_ayah_keep = TF_AYAH_KEYS; /* 22.7.3: ayah_counts keys a delta keeps (finish_seal lowers it) */

static int bucket(double v, const double *lim, int n) {
  for (int i = 0; i < n; ++i)
    if (v <= lim[i]) return i;
  return n;
}
static void read_arr(const TfJson *o, const char *const *names, int n, long long *out) {
  for (int i = 0; i < n; ++i) {
    const TfJson *v = tf_json_get(o, names[i]);
    out[i] = v && v->type == TJ_NUM ? (long long)v->num : 0;
  }
}
static void write_arr(TfBuf *b, const char *key, const char *const *names, int n, const long long *v) {
  tf_buf_printf(b, ",\"%s\":{", key);
  for (int i = 0; i < n; ++i) tf_buf_printf(b, "%s\"%s\":%lld", i ? "," : "", names[i], v[i]);
  tf_buf_puts(b, "}");
}
static void copy_str(char *dst, size_t n, const TfJson *o, const char *k) {
  const char *s = tf_json_str(tf_json_get(o, k));
  snprintf(dst, n, "%s", s ? s : "");
}
static long long num(const TfJson *o, const char *k) {
  const TfJson *v = tf_json_get(o, k);
  return v && v->type == TJ_NUM ? (long long)v->num : 0;
}
static double numd(const TfJson *o, const char *k) {
  const TfJson *v = tf_json_get(o, k);
  return v && v->type == TJ_NUM ? v->num : 0;
}
/* 1 when name is a rule id: ^[a-z][a-z0-9_]{0,23}$ */
int tf__rule_name_ok(const char *name) {
  if (!name || !(name[0] >= 'a' && name[0] <= 'z')) return 0;
  size_t n = 1;
  for (; name[n]; ++n)
    if (n >= 24 || !((name[n] >= 'a' && name[n] <= 'z') || (name[n] >= '0' && name[n] <= '9') || name[n] == '_')) return 0;
  return 1;
}
static Rule *day_rule(Day *d, const char *name, int add) {
  for (int i = 0; i < d->n_rules; ++i)
    if (!strcmp(d->rules[i].name, name)) return &d->rules[i];
  if (!add || d->n_rules >= MAX_RULES || !tf__rule_name_ok(name)) return NULL;
  Rule *r = &d->rules[d->n_rules++];
  memset(r, 0, sizeof *r);
  snprintf(r->name, sizeof r->name, "%s", name);
  return r;
}

static void api_day_first(TfClient *c, const char *day, Day *d); /* 4.0.5 (37.3 item 7) */
static void day_load_file(const TfClient *c, const char *name, Day *d) {
  memset(d, 0, sizeof *d);
  char *p = spath(c, name), *text = NULL;
  size_t n;
  if (!p || tf_read_file(p, &text, &n)) {
    free(p);
    return;
  }
  free(p);
  TfJson *j = tf_json_parse(text, n, NULL);
  free(text);
  const TfJson *cs = tf_json_get(j, "cohorts");
  for (int i = 0; cs && cs->type == TJ_ARR && i < cs->n && d->n < 16; ++i) {
    const TfJson *o = &cs->kids[i];
    Cohort *x = &d->co[d->n++];
    copy_str(x->revision, sizeof x->revision, o, "revision");
    copy_str(x->build, sizeof x->build, o, "build");
    copy_str(x->context, sizeof x->context, o, "context");
    copy_str(x->backend, sizeof x->backend, o, "backend");
    x->sessions = num(o, "sessions");
    x->chunks = num(o, "chunks");
    x->aborted = num(o, "aborted");
    x->takes = num(o, "takes");
    x->minutes = numd(o, "minutes");
    x->audio_ms = num(o, "audio_ms");
    x->speech_ms = num(o, "speech_ms");
    x->silence_ms = num(o, "silence_ms");
    x->compute_us = num(o, "compute_us");
    read_arr(tf_json_get(o, "fallbacks"), kFb, 8, x->fb);
    static const char *const stn[] = {"pass", "fail"};
    read_arr(tf_json_get(o, "self_test"), stn, 2, x->st);
    read_arr(tf_json_get(o, "latency_ms"), kLat, 8, x->lat);
    read_arr(tf_json_get(o, "rtf"), kRtf, 5, x->rtf);
    read_arr(tf_json_get(o, "cold_start_ms"), kMs, 6, x->cold);
    read_arr(tf_json_get(o, "model_load_ms"), kMs, 6, x->load);
    static const char *const thn[] = {"transitions", "throttled_sessions"};
    read_arr(tf_json_get(o, "thermal"), thn, 2, x->thermal);
    read_arr(tf_json_get(o, "margin"), kMargin, 6, x->margin);
    read_arr(tf_json_get(o, "confidence"), kConf, 6, x->conf);
    for (int h = 0; h < TF_HEAD_COUNT; ++h) x->tokens[h] = num(tf_json_get(o, "tokens"), tf_head_info(h)->name);
  }
  d->launches = num(j, "launches");
  d->ayahs = num(j, "ayahs");
  d->words = num(j, "words");
  d->share_asked = num(j, "share_asked");
  const TfJson *dls = tf_json_get(j, "downloads");
  for (int i = 0; dls && dls->type == TJ_ARR && i < dls->n && d->n_dl < MAX_DOWNLOADS; ++i) {
    const TfJson *x = &dls->kids[i];
    const char *rv = tf_json_str(tf_json_get(x, "revision")), *bd = tf_json_str(tf_json_get(x, "build"));
    if (!rv || !bd) continue;
    memset(&d->dl[d->n_dl], 0, sizeof d->dl[0]);
    snprintf(d->dl[d->n_dl].revision, sizeof d->dl[0].revision, "%s", rv);
    snprintf(d->dl[d->n_dl].build, sizeof d->dl[0].build, "%s", bd);
    d->dl[d->n_dl].bytes = num(x, "bytes");
    d->dl[d->n_dl].success = num(x, "success");
    d->dl[d->n_dl].failed = num(x, "failed");
    d->dl[d->n_dl].resumed = num(x, "resumed");
    read_arr(tf_json_get(x, "failure_reasons"), kFailure, 6, d->dl[d->n_dl].fr);
    d->dl[d->n_dl].resumed_kb = num(x, "resumed_kb");
    const TfJson *rm = tf_json_get(x, "resume_ms");
    for (int k = 0; rm && rm->type == TJ_ARR && k < 9 && k < rm->n; ++k) d->dl[d->n_dl].resume_ms[k] = (long long)rm->kids[k].num;
    read_arr(tf_json_get(x, "continued"), kContinued, 3, d->dl[d->n_dl].cont);
    read_arr(tf_json_get(x, "restarted"), kRestarted, 5, d->dl[d->n_dl].restarted);
    d->n_dl++;
  }
  /* 34.6: the per-host counts kept on disk (any entry that is not one is left out) */
  const TfJson *hs = tf_json_get(j, "hosts");
  for (int i = 0; hs && hs->type == TJ_ARR && i < hs->n && d->n_hs < TF_HOSTS_MAX; ++i) {
    const TfJson *x = &hs->kids[i];
    const char *h = tf_json_str(tf_json_get(x, "host"));
    if (!h || strlen(h) >= TF_EP_HOST || !tf__ep_host_allowed(h, strlen(h))) continue;
    memset(&d->hs[d->n_hs], 0, sizeof d->hs[0]);
    snprintf(d->hs[d->n_hs].host, sizeof d->hs[0].host, "%s", h);
    d->hs[d->n_hs].files = num(x, "files");
    d->hs[d->n_hs].bytes = num(x, "bytes");
    d->hs[d->n_hs].requests = num(x, "requests");
    d->hs[d->n_hs].unreachable = num(x, "unreachable");
    d->hs[d->n_hs].hedged = num(x, "hedged");
    d->hs[d->n_hs].slow_switches = num(x, "slow_switches");
    d->hs[d->n_hs].probes = num(x, "probes");
    d->hs[d->n_hs].would_probe = num(x, "would_probe");
    d->hs[d->n_hs].wasted_b = num(x, "wasted_b");
    const TfJson *gn = tf_json_get(x, "gain"), *ar = tf_json_get(x, "arms");
    for (int k = 0; gn && gn->type == TJ_ARR && k < 6 && k < gn->n; ++k)
      d->hs[d->n_hs].gain[k] = gn->kids[k].type == TJ_NUM && gn->kids[k].num > 0 ? (long long)gn->kids[k].num : 0;
    for (int a = 0; a < 2; ++a) {
      const TfJson *pair = tf_json_get(ar, a ? "acted" : "count");
      for (int k = 0; pair && pair->type == TJ_ARR && k < 2 && k < pair->n; ++k)
        d->hs[d->n_hs].arms[a * 2 + k] = pair->kids[k].type == TJ_NUM && pair->kids[k].num > 0 ? (long long)pair->kids[k].num : 0;
    }
    /* 4.0.5 (34.9.1, 34.9.7) */
    read_arr(tf_json_get(x, "fail"), tf__cls_names, TF_CLS_N, d->hs[d->n_hs].fail);
    read_arr(tf_json_get(x, "proto"), kProto, 3, d->hs[d->n_hs].proto);
    const TfJson *oc = tf_json_get(x, "outcome");
    read_arr(oc, kOutcome, 6, d->hs[d->n_hs].out);
    read_arr(tf_json_get(oc, "failed"), tf__cls_names, TF_CLS_N, d->hs[d->n_hs].out_failed);
    const TfJson *mv = tf_json_get(x, "moves");
    for (int k = 0; mv && mv->type == TJ_ARR && k < mv->n && d->hs[d->n_hs].n_mv < 8; ++k) {
      const char *to = tf_json_str(tf_json_get(&mv->kids[k], "to")), *why = tf_json_str(tf_json_get(&mv->kids[k], "why"));
      const long long n = num(&mv->kids[k], "n");
      int w = -1;
      for (int q = 0; why && q < TF_CLS_N + 2; ++q)
        if (!strcmp(why, kMoveWhy[q])) w = q;
      if (!to || strlen(to) >= TF_EP_HOST || !tf__ep_host_allowed(to, strlen(to)) || w < 0 || n < 1) continue;
      const int m = d->hs[d->n_hs].n_mv++;
      snprintf(d->hs[d->n_hs].mv[m].to, TF_EP_HOST, "%s", to);
      d->hs[d->n_hs].mv[m].why = w;
      d->hs[d->n_hs].mv[m].n = n;
    }
    const TfJson *tb = tf_json_get(x, "ttfb_ms"), *kb = tf_json_get(x, "kbps");
    for (int k = 0; tb && tb->type == TJ_ARR && k < 9 && k < tb->n; ++k)
      d->hs[d->n_hs].ttfb[k] = tb->kids[k].type == TJ_NUM && tb->kids[k].num > 0 ? (long long)tb->kids[k].num : 0;
    for (int k = 0; kb && kb->type == TJ_ARR && k < 10 && k < kb->n; ++k)
      d->hs[d->n_hs].kbps[k] = kb->kids[k].type == TJ_NUM && kb->kids[k].num > 0 ? (long long)kb->kids[k].num : 0;
    d->n_hs++;
  }
  copy_str(d->hs_rid, sizeof d->hs_rid, j, "hosts_rid");
  /* 4.0.5 (37.4, 37.5): the API counts and the ready times kept on disk (an entry that is not one is left out) */
  const TfJson *ap = tf_json_get(j, "api");
  for (int i = 0; ap && ap->type == TJ_ARR && i < ap->n && d->n_api < TF_API_MAX; ++i) {
    const TfJson *x = &ap->kids[i];
    const char *h = tf_json_str(tf_json_get(x, "host")), *rt = tf_json_str(tf_json_get(x, "route"));
    int route = -1;
    for (int k = 0; rt && k < TF_API_ROUTES; ++k)
      if (!strcmp(rt, tf__api_routes[k])) route = k;
    if (!h || strlen(h) >= TF_EP_HOST || !tf__ep_host_allowed(h, strlen(h)) || route < 0) continue;
    ApiEntry *e = &d->api[d->n_api++];
    memset(e, 0, sizeof *e);
    snprintf(e->host, sizeof e->host, "%s", h);
    e->route = route;
    e->requests = num(x, "requests");
    e->new_conn = num(x, "new_conn");
    e->reused = num(x, "reused");
    const TfJson *fl = tf_json_get(x, "fail"), *pr = tf_json_get(x, "proto"), *tb = tf_json_get(x, "total_ms"), *cb = tf_json_get(x, "connect_ms");
    for (int k = 0; k < TF_CLS_N; ++k) e->fail[k] = num(fl, tf__cls_names[k]);
    static const char *const pk[3] = {"h1", "h2", "h3"};
    for (int k = 0; k < 3; ++k) e->proto[k] = num(pr, pk[k]);
    for (int k = 0; tb && tb->type == TJ_ARR && k < 9 && k < tb->n; ++k) e->total[k] = tb->kids[k].type == TJ_NUM && tb->kids[k].num > 0 ? (long long)tb->kids[k].num : 0;
    for (int k = 0; cb && cb->type == TJ_ARR && k < 9 && k < cb->n; ++k)
      e->connect[k] = cb->kids[k].type == TJ_NUM && cb->kids[k].num > 0 ? (long long)cb->kids[k].num : 0;
    const TfJson *mv = tf_json_get(x, "moves");
    for (int k = 0; mv && mv->type == TJ_ARR && k < mv->n && e->n_mv < TF_API_MOVES; ++k) {
      const char *to = tf_json_str(tf_json_get(&mv->kids[k], "to")), *why = tf_json_str(tf_json_get(&mv->kids[k], "why"));
      int w = -1;
      for (int q = 0; why && q < TF_CLS_N; ++q)
        if (!strcmp(why, tf__cls_names[q])) w = q;
      if (!to || strlen(to) >= TF_EP_HOST || w < 0) continue;
      snprintf(e->mv[e->n_mv].to, TF_EP_HOST, "%s", to);
      e->mv[e->n_mv].why = w;
      e->mv[e->n_mv++].n = num(&mv->kids[k], "n");
    }
  }
  const TfJson *ry = tf_json_get(j, "ready");
  if (ry && ry->type == TJ_OBJ) {
    d->has_ready = 1;
    const TfJson *rf = tf_json_get(ry, "first"), *rl = tf_json_get(ry, "later");
    for (int k = 0; rf && rf->type == TJ_ARR && k < 9 && k < rf->n; ++k) d->ready_first[k] = rf->kids[k].type == TJ_NUM ? (long long)rf->kids[k].num : 0;
    for (int k = 0; rl && rl->type == TJ_ARR && k < 9 && k < rl->n; ++k) d->ready_later[k] = rl->kids[k].type == TJ_NUM ? (long long)rl->kids[k].num : 0;
    d->ready_not = num(ry, "not_ready");
  }
  d->share_yes = num(j, "share_yes");
  d->share_no = num(j, "share_no");
  static const char *const smaps[4] = {"surah_ayahs", "app_surah_ayahs", "judged_surah_ayahs", "correct_surah_ayahs"};
  long long *const sdst[4] = {d->surah_ayahs, d->app_surah_ayahs, d->j_surah, d->c_surah};
  for (int m = 0; m < 4; ++m) {
    const TfJson *sa = tf_json_get(j, smaps[m]);
    for (int i = 0; sa && sa->type == TJ_OBJ && i < sa->n; ++i) {
      const int s = atoi(sa->kids[i].key);
      if (s >= 1 && s <= 114 && sa->kids[i].type == TJ_NUM) sdst[m][s] = (long long)sa->kids[i].num;
    }
  }
  d->app_ayahs = num(j, "app_ayahs");
  read_arr(tf_json_get(j, "recited_takes"), kRt, 6, d->rt);
  const TfJson *jd = tf_json_get(j, "judged");
  d->j_ayahs = num(jd, "ayahs");
  d->j_correct = num(jd, "correct");
  d->j_incorrect = num(jd, "incorrect");
  d->j_mistakes = num(jd, "mistakes");
  d->j_measured = num(jd, "measured");
  d->j_unpaired = num(jd, "unpaired");
  {
    const TfJson *jd2 = tf_json_get(j, "judged");
    for (int k = 4; k < 8; ++k) *judged_slot(d, k) = num(jd2, kJudged[k]);
    const TfJson *tn = tf_json_get(j, "judged_tenure");
    for (int k = 0; k < 4; ++k) {
      d->tenure[k][0] = num(tf_json_get(tn, kTenure[k]), "judged");
      d->tenure[k][1] = num(tf_json_get(tn, kTenure[k]), "correct");
    }
    const TfJson *jz = tf_json_get(j, "juz_ayahs"), *hm = tf_json_get(j, "hour_speech_ms");
    for (int i = 0; jz && jz->type == TJ_OBJ && i < jz->n; ++i) {
      const int k = atoi(jz->kids[i].key);
      if (k >= 1 && k <= 30 && jz->kids[i].type == TJ_NUM) d->juz[k] = (long long)jz->kids[i].num;
    }
    for (int i = 0; hm && hm->type == TJ_OBJ && i < hm->n; ++i) {
      const int k = atoi(hm->kids[i].key);
      if (k >= 0 && k <= 23 && hm->kids[i].type == TJ_NUM) d->hour_ms[k] = (long long)hm->kids[i].num;
    }
    d->repeat_ayahs = num(j, "repeat_ayahs");
    read_arr(tf_json_get(j, "take_s"), kTakeS, 8, d->take_n);
    read_arr(tf_json_get(j, "session_s"), kSessionS, 7, d->session_n);
    const TfJson *ls = tf_json_get(j, "lease");
    d->lease_ok = num(ls, "ok");
    read_arr(tf_json_get(ls, "failed"), kLeaseCause, 6, d->lease_failed);
  }
  const TfJson *ti = tf_json_get(j, "take_ids");
  for (int i = 0; ti && ti->type == TJ_ARR && i < ti->n && d->n_ids < MAX_TAKE_IDS; ++i)
    if (tf_json_str(&ti->kids[i])) d->ids[d->n_ids++] = strtoull(ti->kids[i].str, NULL, 16);
  /* 22.7: "<surah>:<ayah>" -> count; a key that is no Hafs ayah is left out */
  const TfJson *ac = tf_json_get(j, "ayah_counts");
  for (int i = 0; ac && ac->type == TJ_OBJ && i < ac->n; ++i) {
    int su = 0, ay = 0;
    const int at = ac->kids[i].key && sscanf(ac->kids[i].key, "%d:%d", &su, &ay) == 2 ? ayah_at(su, ay) : -1;
    if (at >= 0 && ac->kids[i].type == TJ_NUM && ac->kids[i].num > 0) d->ay[at] = ac->kids[i].num > 4e9 ? 4000000000u : (uint32_t)ac->kids[i].num;
  }
  const TfJson *rc = tf_json_get(j, "rule_checks"), *rf = tf_json_get(j, "rule_flags");
  for (int i = 0; rc && rc->type == TJ_OBJ && i < rc->n; ++i) {
    Rule *r = rc->kids[i].type == TJ_NUM ? day_rule(d, rc->kids[i].key, 1) : NULL;
    if (!r) continue;
    r->checks = (long long)rc->kids[i].num;
    r->flags = num(rf, r->name);
  }
  tf_json_free(j);
}

static void day_load(const TfClient *c, const char *day, Day *d) {
  char name[64];
  snprintf(name, sizeof name, "telemetry-%s.json", day);
  day_load_file(c, name, d);
}

static void write_count(TfBuf *b, const char *key, long long v) {
  if (v) tf_buf_printf(b, ",\"%s\":%lld", key, v);
}
/* whole milliseconds sent as seconds (ms / 1000); left out when zero */
static void write_ms_as_s(TfBuf *b, const char *key, long long ms) {
  if (ms <= 0) return;
  tf_buf_printf(b, ",\"%s\":", key);
  tf_buf_num(b, (double)ms / 1000.0);
}
/* 22.7 (4.1.0): ayah_counts, "<surah>:<ayah>" in mushaf order. On disk every count. In a delta (22.7.3) at most `keep`
 * keys: the largest counts, of equal counts the earlier ayah; ayah_counts_dropped says how many ayahs were left out (keys,
 * not their counts), each count at most 10,000,000. Never listed in reported. */
typedef struct {
  uint32_t n;
  int at;
} AyahCount;
static int cmp_ayah_count(const void *a, const void *b) {
  const AyahCount *x = (const AyahCount *)a, *y = (const AyahCount *)b;
  if (x->n != y->n) return x->n > y->n ? -1 : 1;
  return x->at - y->at;
}
static void write_ayah_counts(TfBuf *b, const Day *d, int disk, int keep) {
  int nz = 0;
  for (int i = 0; i < TF_AYAHS; ++i) nz += d->ay[i] > 0;
  if (!nz) return;
  uint8_t *kept = NULL;
  int dropped = 0;
  if (!disk && nz > keep) {
    AyahCount *v = (AyahCount *)malloc(sizeof(AyahCount) * (size_t)nz);
    kept = (uint8_t *)calloc(TF_AYAHS, 1);
    if (!v || !kept) {
      free(v);
      free(kept);
      return; /* out of memory: no ayah_counts in this delta */
    }
    int k = 0;
    for (int i = 0; i < TF_AYAHS; ++i)
      if (d->ay[i]) v[k].n = d->ay[i], v[k].at = i, ++k;
    qsort(v, (size_t)nz, sizeof *v, cmp_ayah_count);
    for (int i = 0; i < keep && i < nz; ++i) kept[v[i].at] = 1;
    dropped = nz - (keep > 0 ? keep : 0);
    free(v);
  }
  int first = 1;
  for (int i = 0; i < TF_AYAHS; ++i) {
    if (!d->ay[i] || (kept && !kept[i])) continue;
    int su, ay;
    ayah_of(i, &su, &ay);
    tf_buf_printf(b, "%s\"%d:%d\":%lu", first ? ",\"ayah_counts\":{" : ",", su, ay,
                  (unsigned long)(disk || d->ay[i] <= 10000000u ? d->ay[i] : 10000000u));
    first = 0;
  }
  if (!first) tf_buf_puts(b, "}");
  if (!first && dropped > 0) tf_buf_printf(b, ",\"ayah_counts_dropped\":%d", dropped);
  free(kept);
}

/* the v2 body for a day (closed schema: exactly these fields; zero counts and empty objects are left out, the
 * vectors' telemetry_30.json). report_id NULL: the pending counts on disk, not a delta to send; there the 6.2
 * sums are kept in their whole units (audio_ms, speech_ms, silence_ms, compute_us) so that a day's deltas add up
 * exactly, and a sealed delta carries them as seconds. */
static char *day_body(const TfClient *c, const char *day, const Day *d, const char *report_id) {
  TfBuf b;
  tf_buf_init(&b);
  tf_buf_printf(&b, "{\"v\":2,\"day\":\"%s\",\"product\":\"native\",\"platform\":", day);
  tf_buf_json_str(&b, c->platform);
  tf_buf_printf(&b, ",\"sdk_version\":\"%s\",\"app_version\":", TF_SDK_VERSION);
  tf_buf_json_str(&b, c->app_version);
  tf_buf_printf(&b, ",\"device\":{\"class\":\"x86_64\",\"soc\":\"x86_64\",\"os_major\":%d,\"ram_tier\":\"%s\"},\"cohorts\":[", os_major(),
                ram_tier());
  for (int i = 0; i < d->n; ++i) {
    const Cohort *x = &d->co[i];
    if (i) tf_buf_puts(&b, ",");
    /* SPEC 2a: "revision" carries the model version, "build" the build id */
    tf_buf_puts(&b, "{\"revision\":");
    tf_buf_json_str(&b, x->revision);
    if (x->build[0]) {
      tf_buf_puts(&b, ",\"build\":");
      tf_buf_json_str(&b, x->build);
    }
    tf_buf_puts(&b, ",\"context\":");
    tf_buf_json_str(&b, x->context);
    tf_buf_puts(&b, ",\"backend\":");
    tf_buf_json_str(&b, x->backend);
    tf_buf_printf(&b, ",\"sessions\":%lld,\"minutes\":", x->sessions);
    tf_buf_num(&b, round(x->minutes * 100) / 100);
    tf_buf_printf(&b, ",\"chunks\":%lld,\"aborted\":%lld", x->chunks, x->aborted);
    write_arr(&b, "fallbacks", kFb, 8, x->fb);
    static const char *const stn[] = {"pass", "fail"};
    write_arr(&b, "self_test", stn, 2, x->st);
    write_arr(&b, "latency_ms", kLat, 8, x->lat);
    write_arr(&b, "rtf", kRtf, 5, x->rtf);
    write_arr(&b, "cold_start_ms", kMs, 6, x->cold);
    write_arr(&b, "model_load_ms", kMs, 6, x->load);
    static const char *const thn[] = {"transitions", "throttled_sessions"};
    write_arr(&b, "thermal", thn, 2, x->thermal);
    write_arr(&b, "margin", kMargin, 6, x->margin);
    write_arr(&b, "confidence", kConf, 6, x->conf);
    write_count(&b, "takes", x->takes);
    if (report_id) {
      write_ms_as_s(&b, "audio_s", x->audio_ms);
      write_ms_as_s(&b, "speech_s", x->speech_ms);
      write_ms_as_s(&b, "silence_s", x->silence_ms);
    } else {
      write_count(&b, "audio_ms", x->audio_ms);
      write_count(&b, "speech_ms", x->speech_ms);
      write_count(&b, "silence_ms", x->silence_ms);
      write_count(&b, "compute_us", x->compute_us);
    }
    int first = 1;
    for (int h = 0; h < TF_HEAD_COUNT; ++h)
      if (x->tokens[h]) {
        tf_buf_printf(&b, "%s\"%s\":%lld", first ? ",\"tokens\":{" : ",", tf_head_info(h)->name, x->tokens[h]);
        first = 0;
      }
    if (!first) tf_buf_puts(&b, "}");
    if (report_id) write_ms_as_s(&b, "compute_s", (x->compute_us + 500) / 1000); /* microseconds, rounded to ms */
    tf_buf_puts(&b, "}");
  }
  tf_buf_puts(&b, "]");
  int first = 1, any_surah = 0;
  /* downloads: revision carries the model version, build the build id; left out when there was none */
  for (int i = 0; i < d->n_dl; ++i) {
    tf_buf_printf(&b, "%s{\"revision\":\"%s\",\"build\":\"%s\",\"profile\":\"%s-cpu\",\"bytes\":%lld,\"success\":%lld,\"failed\":%lld,\"resumed\":%lld",
                  i ? "," : ",\"downloads\":[", d->dl[i].revision, d->dl[i].build, tf__client_platform(c), d->dl[i].bytes, d->dl[i].success, d->dl[i].failed,
                  d->dl[i].resumed);
    long long any_fr = 0;
    for (int k = 0; k < 6; ++k) any_fr += d->dl[i].fr[k];
    if (any_fr) write_arr(&b, "failure_reasons", kFailure, 6, d->dl[i].fr); /* 24.8, the reasons with a count */
    /* 4.0.5 (38.8): each left out when 0; in a delta while the server takes them, on disk always */
    if (!report_id || (tf__telemetry_continuity && continuity_sdk())) {
      long long any_rm = 0, any_c = 0, any_r = 0;
      for (int k = 0; k < 9; ++k) any_rm += d->dl[i].resume_ms[k];
      for (int k = 0; k < 3; ++k) any_c += d->dl[i].cont[k];
      for (int k = 0; k < 5; ++k) any_r += d->dl[i].restarted[k];
      write_count(&b, "resumed_kb", d->dl[i].resumed_kb);
      if (any_rm) {
        tf_buf_puts(&b, ",\"resume_ms\":[");
        for (int k = 0; k < 9; ++k) tf_buf_printf(&b, "%s%lld", k ? "," : "", d->dl[i].resume_ms[k]);
        tf_buf_puts(&b, "]");
      }
      for (int pass = 0; pass < 2; ++pass) {
        if (!(pass ? any_r : any_c)) continue;
        const long long *v = pass ? d->dl[i].restarted : d->dl[i].cont;
        const char *const *names = pass ? kRestarted : kContinued;
        int first = 1;
        tf_buf_printf(&b, ",\"%s\":{", pass ? "restarted" : "continued");
        for (int k = 0; k < (pass ? 5 : 3); ++k)
          if (v[k] > 0) {
            tf_buf_printf(&b, "%s\"%s\":%lld", first ? "" : ",", names[k], v[k]);
            first = 0;
          }
        tf_buf_puts(&b, "}");
      }
    }
    tf_buf_puts(&b, "}");
  }
  if (d->n_dl) tf_buf_puts(&b, "]");
  /* 34.6: kept on disk always; in a delta to send only while tf__telemetry_hosts is set (the server's /v1/events is a
   * closed object that does not take `hosts` yet) */
  if (d->n_hs && (!report_id || tf__telemetry_hosts)) {
    tf_buf_puts(&b, ",\"hosts\":[");
    for (int i = 0; i < d->n_hs; ++i) {
      tf_buf_printf(&b, "%s{\"role\":\"models\",\"host\":", i ? "," : "");
      tf_buf_json_str(&b, d->hs[i].host);
      tf_buf_printf(&b, ",\"files\":%lld,\"bytes\":%lld,\"requests\":%lld,\"unreachable\":%lld,\"hedged\":%lld,\"slow_switches\":%lld,\"ttfb_ms\":[",
                    d->hs[i].files, d->hs[i].bytes, d->hs[i].requests, d->hs[i].unreachable, d->hs[i].hedged, d->hs[i].slow_switches);
      for (int k = 0; k < 9; ++k) tf_buf_printf(&b, "%s%lld", k ? "," : "", d->hs[i].ttfb[k]);
      tf_buf_puts(&b, "],\"kbps\":[");
      for (int k = 0; k < 10; ++k) tf_buf_printf(&b, "%s%lld", k ? "," : "", d->hs[i].kbps[k]);
      tf_buf_puts(&b, "]");
      /* 4.0.5 (35.9): the five fields of section 35, in every entry once the server takes them; kept on disk always */
      if (!report_id || tf__telemetry_split) {
        tf_buf_printf(&b, ",\"probes\":%lld,\"would_probe\":%lld,\"gain\":[", d->hs[i].probes, d->hs[i].would_probe);
        for (int k = 0; k < 6; ++k) tf_buf_printf(&b, "%s%lld", k ? "," : "", d->hs[i].gain[k]);
        if (report_id) tf_buf_printf(&b, "],\"wasted\":%lld", d->hs[i].wasted_b / 1000);
        else tf_buf_printf(&b, "],\"wasted_b\":%lld", d->hs[i].wasted_b);
        tf_buf_printf(&b, ",\"arms\":{\"count\":[%lld,%lld],\"acted\":[%lld,%lld]}", d->hs[i].arms[0], d->hs[i].arms[1], d->hs[i].arms[2],
                      d->hs[i].arms[3]);
      }
      /* 4.0.5 (34.9.1): in every entry of a delta (closed objects, the keys with a count); on disk when any */
      if (!report_id || tf__telemetry_hosts49) {
        for (int pass = 0; pass < 2; ++pass) {
          const long long *v = pass ? d->hs[i].proto : d->hs[i].fail;
          const int n = pass ? 3 : TF_CLS_N;
          const char *const *names = pass ? kProto : tf__cls_names;
          int any = 0, first = 1;
          for (int k = 0; k < n; ++k) any |= v[k] > 0;
          if (!any && !report_id) continue;
          tf_buf_printf(&b, ",\"%s\":{", pass ? "proto" : "fail");
          for (int k = 0; k < n; ++k)
            if (v[k] > 0) {
              tf_buf_printf(&b, "%s\"%s\":%lld", first ? "" : ",", names[k], v[k]);
              first = 0;
            }
          tf_buf_puts(&b, "}");
        }
        if (report_id) tf_buf_printf(&b, ",\"day_first\":%d", d->hs[i].day_first ? 1 : 0);
      }
      /* 34.9.7: moves and outcome, each when it has a count */
      if (!report_id || tf__telemetry_moves) {
        if (d->hs[i].n_mv) {
          tf_buf_puts(&b, ",\"moves\":[");
          for (int k = 0; k < d->hs[i].n_mv; ++k) {
            tf_buf_puts(&b, k ? ",{\"to\":" : "{\"to\":");
            tf_buf_json_str(&b, d->hs[i].mv[k].to);
            tf_buf_printf(&b, ",\"why\":\"%s\",\"n\":%lld}", kMoveWhy[d->hs[i].mv[k].why], d->hs[i].mv[k].n);
          }
          tf_buf_puts(&b, "]");
        }
        long long anyo = 0;
        for (int k = 0; k < 6; ++k) anyo += d->hs[i].out[k];
        for (int k = 0; k < TF_CLS_N; ++k) anyo += d->hs[i].out_failed[k];
        if (anyo) {
          int first = 1;
          tf_buf_puts(&b, ",\"outcome\":{");
          for (int k = 0; k < 6; ++k) {
            if (k == 1) {
              int f1 = 1;
              for (int q = 0; q < TF_CLS_N; ++q)
                if (d->hs[i].out_failed[q] > 0) {
                  tf_buf_printf(&b, "%s%s\"%s\":%lld", f1 ? (first ? "\"failed\":{" : ",\"failed\":{") : ",", "", tf__cls_names[q], d->hs[i].out_failed[q]);
                  f1 = 0;
                  first = 0;
                }
              if (!f1) tf_buf_puts(&b, "}");
              continue;
            }
            if (d->hs[i].out[k] > 0) {
              tf_buf_printf(&b, "%s\"%s\":%lld", first ? "" : ",", kOutcome[k], d->hs[i].out[k]);
              first = 0;
            }
          }
          tf_buf_puts(&b, "}");
        }
      }
      tf_buf_puts(&b, "}");
    }
    tf_buf_puts(&b, "]");
  }
  /* 4.0.5 (API_40.md 37.4): `api`, every field in every entry; on disk always, in a delta while the server takes it */
  if (d->n_api && (!report_id || tf__telemetry_api)) {
    tf_buf_puts(&b, ",\"api\":[");
    for (int i = 0; i < d->n_api; ++i) {
      const ApiEntry *e = &d->api[i];
      tf_buf_printf(&b, "%s{\"host\":", i ? "," : "");
      tf_buf_json_str(&b, e->host);
      tf_buf_printf(&b, ",\"route\":\"%s\",\"requests\":%lld,\"fail\":{", tf__api_routes[e->route], e->requests);
      int f = 1;
      for (int k = 0; k < TF_CLS_N; ++k)
        if (e->fail[k] > 0) {
          tf_buf_printf(&b, "%s\"%s\":%lld", f ? "" : ",", tf__cls_names[k], e->fail[k]);
          f = 0;
        }
      tf_buf_puts(&b, "},\"total_ms\":[");
      for (int k = 0; k < 9; ++k) tf_buf_printf(&b, "%s%lld", k ? "," : "", e->total[k]);
      tf_buf_printf(&b, "],\"new_conn\":%lld,\"reused\":%lld,\"connect_ms\":[", e->new_conn, e->reused);
      for (int k = 0; k < 9; ++k) tf_buf_printf(&b, "%s%lld", k ? "," : "", e->connect[k]);
      tf_buf_puts(&b, "],\"proto\":{");
      static const char *const pk[3] = {"h1", "h2", "h3"};
      f = 1;
      for (int k = 0; k < 3; ++k)
        if (e->proto[k] > 0) {
          tf_buf_printf(&b, "%s\"%s\":%lld", f ? "" : ",", pk[k], e->proto[k]);
          f = 0;
        }
      tf_buf_puts(&b, "},\"moves\":[");
      for (int k = 0; k < e->n_mv; ++k) {
        tf_buf_printf(&b, "%s{\"to\":", k ? "," : "");
        tf_buf_json_str(&b, e->mv[k].to);
        tf_buf_printf(&b, ",\"why\":\"%s\",\"n\":%lld}", tf__cls_names[e->mv[k].why], e->mv[k].n);
      }
      tf_buf_puts(&b, "]");
      if (report_id) tf_buf_printf(&b, ",\"day_first\":%d", e->day_first);
      tf_buf_puts(&b, "}");
    }
    tf_buf_puts(&b, "]");
  }
  /* 4.0.5 (API_40.md 37.5): `ready`, all four fields */
  if (d->has_ready && (!report_id || tf__telemetry_ready)) {
    tf_buf_puts(&b, ",\"ready\":{\"first\":[");
    for (int k = 0; k < 9; ++k) tf_buf_printf(&b, "%s%lld", k ? "," : "", d->ready_first[k]);
    tf_buf_puts(&b, "],\"later\":[");
    for (int k = 0; k < 9; ++k) tf_buf_printf(&b, "%s%lld", k ? "," : "", d->ready_later[k]);
    tf_buf_printf(&b, "],\"not_ready\":%lld", d->ready_not);
    if (report_id) tf_buf_printf(&b, ",\"day_first\":%d", d->ready_day_first);
    tf_buf_puts(&b, "}");
  }
  if (report_id) tf_buf_printf(&b, ",\"report_id\":\"%s\"", report_id);
  else if (d->hs_rid[0]) tf_buf_printf(&b, ",\"hosts_rid\":\"%s\"", d->hs_rid);
  write_count(&b, "launches", d->launches);
  write_count(&b, "ayahs", d->ayahs > 0 ? d->ayahs : 0);
  write_count(&b, "app_ayahs", d->app_ayahs > 0 ? d->app_ayahs : 0);
  write_count(&b, "words", d->words > 0 ? d->words : 0);
  /* 4.0: surah_ayahs measured by the SDK (never listed in reported), app_surah_ayahs the app's fallback (listed);
   * coverage is not sent any more (17.1) */
  int any_app_surah = 0;
  for (int pass = 0; pass < 2; ++pass) {
    const long long *v = pass ? d->app_surah_ayahs : d->surah_ayahs;
    first = 1;
    for (int s = 1; s <= 114; ++s)
      if (v[s] > 0) {
        tf_buf_printf(&b, "%s\"%d\":%lld", first ? (pass ? ",\"app_surah_ayahs\":{" : ",\"surah_ayahs\":{") : ",", s, v[s]);
        first = 0;
        if (pass) any_app_surah = 1;
        else any_surah = 1;
      }
    if (!first) tf_buf_puts(&b, "}");
  }
  (void)any_surah;
  write_ayah_counts(&b, d, report_id == NULL, t_ayah_keep); /* 22.7: no group of flags.metrics touches it */
  /* 17.8 and 17.9, by group (the draft: absent = on; the signed config's flags.metrics.<group> false turns one off,
   * and then nothing of it is sent): juz (juz_ayahs), hours (hour_speech_s), lengths (take_s, session_s), learner
   * (learner, learner_gap, streak), repeats (repeat_ayahs), health (recited_takes, lease), judged (judged,
   * judged_surah_ayahs, correct_surah_ayahs, judged_tenure, trend). On disk every count is kept as counted (speech in
   * ms); the learner facts and the trend exist only in a sealed delta (finish_seal). recited_takes has its counts
   * that are not zero; `context` from the Core's result (R5), `dropped` never (the Core does not count it). */
  const int disk = report_id == NULL;
#define ON(g) (disk || tf__client_metric_on(c, g))
  if (ON("juz")) {
    first = 1;
    for (int k = 1; k <= 30; ++k)
      if (d->juz[k] > 0) {
        tf_buf_printf(&b, "%s\"%d\":%lld", first ? ",\"juz_ayahs\":{" : ",", k, d->juz[k]);
        first = 0;
      }
    if (!first) tf_buf_puts(&b, "}");
  }
  if (ON("hours")) {
    first = 1;
    for (int h = 0; h < 24; ++h)
      if (d->hour_ms[h] > 0) {
        tf_buf_printf(&b, "%s\"%d\":", first ? (disk ? ",\"hour_speech_ms\":{" : ",\"hour_speech_s\":{") : ",", h);
        if (disk) tf_buf_printf(&b, "%lld", d->hour_ms[h]);
        else tf_buf_num(&b, d->hour_ms[h] > 86400000LL ? 86400.0 : (double)d->hour_ms[h] / 1000.0);
        first = 0;
      }
    if (!first) tf_buf_puts(&b, "}");
  }
  if (ON("lengths")) {
    long long any = 0;
    for (int k = 0; k < 8; ++k) any += d->take_n[k];
    if (any) write_arr(&b, "take_s", kTakeS, 8, d->take_n);
    any = 0;
    for (int k = 0; k < 7; ++k) any += d->session_n[k];
    if (any) write_arr(&b, "session_s", kSessionS, 7, d->session_n);
  }
  if (ON("repeats")) write_count(&b, "repeat_ayahs", d->repeat_ayahs);
  if (ON("health")) {
    first = 1;
    for (int i = 0; i < 6; ++i)
      if (d->rt[i] > 0) {
        tf_buf_printf(&b, "%s\"%s\":%lld", first ? ",\"recited_takes\":{" : ",", kRt[i], d->rt[i]);
        first = 0;
      }
    if (!first) tf_buf_puts(&b, "}");
    long long failed = 0;
    for (int i = 0; i < 6; ++i) failed += d->lease_failed[i];
    if (d->lease_ok || failed) {
      tf_buf_puts(&b, ",\"lease\":{");
      if (d->lease_ok) tf_buf_printf(&b, "\"ok\":%lld", d->lease_ok);
      first = 1;
      for (int i = 0; i < 6; ++i)
        if (d->lease_failed[i] > 0) {
          tf_buf_printf(&b, "%s\"%s\":%lld", first ? (d->lease_ok ? ",\"failed\":{" : "\"failed\":{") : ",", kLeaseCause[i], d->lease_failed[i]);
          first = 0;
        }
      if (!first) tf_buf_puts(&b, "}");
      tf_buf_puts(&b, "}");
    }
  }
  const int judged = (d->j_ayahs > 0 || d->j_unpaired > 0) && ON("judged");
  int any_tenure = 0;
  if (judged) {
    first = 1;
    for (int k = 0; k < 10; ++k)
      if (*judged_slot((Day *)d, k) > 0) {
        tf_buf_printf(&b, "%s\"%s\":%lld", first ? ",\"judged\":{" : ",", kJudged[k], *judged_slot((Day *)d, k));
        first = 0;
      }
    if (!first) tf_buf_puts(&b, "}");
    for (int pass = 0; pass < 2; ++pass) {
      const long long *v = pass ? d->c_surah : d->j_surah;
      first = 1;
      for (int s = 1; s <= 114; ++s)
        if (v[s] > 0) {
          tf_buf_printf(&b, "%s\"%d\":%lld", first ? (pass ? ",\"correct_surah_ayahs\":{" : ",\"judged_surah_ayahs\":{") : ",", s, v[s]);
          first = 0;
        }
      if (!first) tf_buf_puts(&b, "}");
    }
    first = 1;
    for (int k = 0; k < 4; ++k)
      if (d->tenure[k][0] > 0) {
        tf_buf_printf(&b, "%s\"%s\":{\"judged\":%lld,\"correct\":%lld}", first ? ",\"judged_tenure\":{" : ",", kTenure[k], d->tenure[k][0],
                      d->tenure[k][1] < d->tenure[k][0] ? d->tenure[k][1] : d->tenure[k][0]);
        first = 0;
        any_tenure = 1;
      }
    if (!first) tf_buf_puts(&b, "}");
  }
  const Facts *fx = disk ? NULL : t_facts;
  if (fx && fx->learner && ON("learner")) {
    tf_buf_printf(&b, ",\"learner\":{\"active\":%d,\"new\":%d,\"d1\":%d,\"d7\":%d,\"d30\":%d},\"learner_gap\":{\"%s\":1},\"streak\":{\"%s\":1}", fx->l[0],
                  fx->l[1], fx->l[2], fx->l[3], fx->l[4], fx->gap, fx->streak);
  }
  const int trend = fx && fx->trend && ON("judged");
  if (trend) tf_buf_printf(&b, ",\"trend\":{\"%s\":1}", fx->trend_v);
#undef ON
  if (disk && d->n_ids) {
    tf_buf_puts(&b, ",\"take_ids\":[");
    for (int i = 0; i < d->n_ids; ++i) tf_buf_printf(&b, "%s\"%016llx\"", i ? "," : "", d->ids[i]);
    tf_buf_puts(&b, "]");
  }
  /* every flags key is a checks key with a count no larger (the report call refuses flagged > checked) */
  int any_checks = 0, any_flags = 0;
  for (int f = 0; f < 2; ++f) {
    first = 1;
    for (int k = 0; k < d->n_rules; ++k) {
      const long long v = f ? d->rules[k].flags : d->rules[k].checks;
      if (v <= 0) continue;
      tf_buf_printf(&b, "%s\"%s\":%lld", first ? (f ? ",\"rule_flags\":{" : ",\"rule_checks\":{") : ",", d->rules[k].name, v);
      first = 0;
      if (f) any_flags = 1;
      else any_checks = 1;
    }
    if (!first) tf_buf_puts(&b, "}");
  }
  write_count(&b, "share_asked", d->share_asked);
  write_count(&b, "share_yes", d->share_yes);
  write_count(&b, "share_no", d->share_no);
  /* which of the fields above the app reported (only those present) */
  {
    const struct {
      const char *name;
      int present;
    } rep[] = {{"app_ayahs", d->app_ayahs > 0}, {"app_surah_ayahs", any_app_surah}, {"words", d->words > 0},
               {"rule_checks", any_checks},      {"rule_flags", any_flags},           {"judged", judged && d->j_ayahs + d->j_unpaired > 0},
               {"judged_surah_ayahs", judged && d->j_ayahs > 0}, {"correct_surah_ayahs", judged && d->j_correct > 0},
               {"judged_tenure", any_tenure},    {"trend", trend}};
    first = 1;
    for (int i = 0; i < NB(rep); ++i)
      if (rep[i].present) {
        tf_buf_printf(&b, "%s\"%s\"", first ? ",\"reported\":[" : ",", rep[i].name);
        first = 0;
      }
    if (!first) tf_buf_puts(&b, "]");
  }
  tf_buf_puts(&b, "}");
  return tf_buf_take(&b);
}

static void day_save(const TfClient *c, const char *day, const Day *d) {
  char name[64];
  snprintf(name, sizeof name, "telemetry-%s.json", day);
  char *p = spath(c, name), *body = day_body(c, day, d, NULL);
  if (p && body) tf_write_file(p, body, strlen(body));
  free(p);
  free(body);
}

/* SDK 4.0: always on for every app; the signed config's flags.analytics false is the only off */
int tf__telemetry_test_off;
int tf__client_telemetry_on(const TfClient *c) { return !tf__telemetry_test_off && tf__client_flag(c, "analytics", 1); }

/* +n to one of today's top-level counters: launches, share_asked, share_yes, share_no */
void tf__telemetry_add(TfClient *c, const char *field, long long n) {
  if (!c || !tf__client_telemetry_on(c)) return;
  tf_mutex_lock(&c->tlock);
  char day[11];
  day_utc(day, 0);
  Day d;
  day_load(c, day, &d);
  if (!strcmp(field, "launches")) d.launches += n;
  else if (!strcmp(field, "share_asked")) d.share_asked += n;
  else if (!strcmp(field, "share_yes")) d.share_yes += n;
  else if (!strcmp(field, "share_no")) d.share_no += n;
  day_save(c, day, &d);
  tf_mutex_unlock(&c->tlock);
}

void tf__client_count_download(TfClient *c, const char *version, const char *build, long long bytes, int ok, int resumed) {
  if (!c || !version || !build || !tf__client_telemetry_on(c)) return;
  tf_mutex_lock(&c->tlock);
  char day[11];
  day_utc(day, 0);
  Day d;
  day_load(c, day, &d);
  int k = 0;
  while (k < d.n_dl && (strcmp(d.dl[k].revision, version) || strcmp(d.dl[k].build, build))) ++k;
  if (k == d.n_dl && d.n_dl < MAX_DOWNLOADS) {
    memset(&d.dl[k], 0, sizeof d.dl[k]);
    snprintf(d.dl[k].revision, sizeof d.dl[k].revision, "%s", version);
    snprintf(d.dl[k].build, sizeof d.dl[k].build, "%s", build);
    d.n_dl++;
  }
  if (k < d.n_dl) {
    d.dl[k].bytes += bytes > 0 ? bytes : 0;
    d.dl[k].success += ok != 0;
    d.dl[k].failed += ok == 0;
    d.dl[k].resumed += resumed != 0;
    if (!ok) {
      /* 24.8: the failure's reason (the cause the failed call ended on; none known: other) */
      const char *fr = tf__rep_failure_reason(tf__cause_reason());
      for (int i = 0; i < 6; ++i) d.dl[k].fr[i] += !strcmp(kFailure[i], fr);
    }
    day_save(c, day, &d);
  }
  tf_mutex_unlock(&c->tlock);
}

/* 38.8: under 250, 500, ... 60000 ms, and over; a time on a bound goes in the bucket above it */
int tf__resume_bucket(long long ms) {
  int b = 0;
  while (b < 8 && (double)ms >= kResumeMsV[b]) ++b;
  return b;
}
/* 38.8, the reference's downloads_problem: the server's check of the continuity fields of a downloads entry */
static int cont_count(const TfJson *v) { return v && tf_json_is_int(v) && v->num >= 0 && v->num <= 10000000; }
const char *tf__downloads_problem(const TfJson *e) {
  static char why[48];
  static const char *const plain[2] = {"resumed_kb", "handed"};
  for (int i = 0; i < 2; ++i)
    if (tf_json_get(e, plain[i]) && !cont_count(tf_json_get(e, plain[i]))) return plain[i];
  const TfJson *rm = tf_json_get(e, "resume_ms");
  long long rsum = 0;
  if (rm) {
    if (rm->type != TJ_ARR || rm->n != 9) return "resume_ms";
    for (int k = 0; k < 9; ++k) {
      if (!cont_count(&rm->kids[k])) return "resume_ms";
      rsum += (long long)rm->kids[k].num;
    }
  }
  long long csum = 0, cstart = 0;
  for (int pass = 0; pass < 2; ++pass) {
    const TfJson *o = tf_json_get(e, pass ? "restarted" : "continued");
    if (!o) continue;
    if (o->type != TJ_OBJ) return pass ? "restarted" : "continued";
    for (int k = 0; k < o->n; ++k) {
      int known = 0;
      for (int q = 0; q < (pass ? 5 : 3) && !known; ++q) known = !strcmp(o->kids[k].key, pass ? kRestarted[q] : kContinued[q]);
      if (!known || !cont_count(&o->kids[k])) {
        snprintf(why, sizeof why, "%s.%s", pass ? "restarted" : "continued", o->kids[k].key);
        return why;
      }
      if (!pass) {
        csum += (long long)o->kids[k].num;
        if (!strcmp(o->kids[k].key, "start")) cstart = (long long)o->kids[k].num;
      }
    }
  }
  if (rsum > cstart) return "resume_ms";
  const TfJson *kb = tf_json_get(e, "resumed_kb");
  if (kb && kb->num > 0 && !csum) return "resumed_kb";
  return NULL;
}
/* 4.0.5 (CONTINUITY_40.md 38.8): the downloads entry's continuity fields, kept from the first start and sent from an SDK
 * that says 4.0.5 or later (the live server takes them so, 38.9, checked with a self-test body) */
int tf__telemetry_continuity = 1;
const char *tf__sdk_version_test;
void tf__client_count_continuity(TfClient *c, const char *version, const char *build, const char *field, long long n) {
  if (!c || !version || !build || !field || !tf__client_telemetry_on(c)) return;
  tf_mutex_lock(&c->tlock);
  char day[11];
  day_utc(day, 0);
  Day d;
  day_load(c, day, &d);
  int k = 0;
  while (k < d.n_dl && (strcmp(d.dl[k].revision, version) || strcmp(d.dl[k].build, build))) ++k;
  if (k == d.n_dl && d.n_dl < MAX_DOWNLOADS) {
    memset(&d.dl[k], 0, sizeof d.dl[k]);
    snprintf(d.dl[k].revision, sizeof d.dl[k].revision, "%s", version);
    snprintf(d.dl[k].build, sizeof d.dl[k].build, "%s", build);
    d.n_dl++;
  }
  if (k < d.n_dl) {
    if (!strcmp(field, "resumed_kb")) {
      d.dl[k].resumed_kb += n > 0 ? n : 0;
    } else if (!strcmp(field, "resume_ms")) {
      d.dl[k].resume_ms[tf__resume_bucket(n)]++;
    } else if (!strncmp(field, "continued.", 10)) {
      for (int i = 0; i < 3; ++i) d.dl[k].cont[i] += !strcmp(field + 10, kContinued[i]);
    } else if (!strncmp(field, "restarted.", 10)) {
      for (int i = 0; i < 5; ++i) d.dl[k].restarted[i] += !strcmp(field + 10, kRestarted[i]) ? n : 0;
    }
    day_save(c, day, &d);
  }
  tf_mutex_unlock(&c->tlock);
}
/* 4.0.2 (STEERING_40.md 34.6): per models host per UTC day, sent in `hosts` (the live server takes it);
 * 0 keeps them on the device and sends none */
int tf__telemetry_hosts = 1;
double (*tf__dl_clock)(void);
double tf__dl_now(void) { return tf__dl_clock ? tf__dl_clock() : tf__now_s(); }
static const double kTtfbMs[8] = {100, 250, 500, 1000, 1500, 3000, 6000, 10000};
static const double kKbps[9] = {32, 64, 128, 256, 512, 1024, 2048, 4096, 8192};
/* 4.0.5 (34.9.3, 34.9.4): what the day's sends of host counts left: the hosts sealed in an entry (day_first), the sends
 * after a download (DL_SENDS) and the move pairs counted (34.9.7: at most 32 a day). Kept in <storage>/hosts-days.json
 * for the days still open (today and yesterday), written when it changes. */
int tf__telemetry_hosts49 = 1;
int tf__telemetry_moves = 1; /* 34.9.7: the live /v1/events takes moves and outcome (checked with a self-test body) */
int tf__dl_sends_max = 4;
typedef struct {
  char day[11];
  char sealed[TF_HOSTS_MAX][TF_EP_HOST];
  int n_sealed, dl_sends;
  struct {
    char from[TF_EP_HOST], to[TF_EP_HOST];
    int why;
  } pair[32];
  int n_pair;
} HostsDay;
static void hday_load(const TfClient *c, const char *day, HostsDay *h) {
  memset(h, 0, sizeof *h);
  snprintf(h->day, sizeof h->day, "%s", day);
  char *p = spath(c, "hosts-days.json"), *text = NULL;
  size_t n = 0;
  TfJson *j = p && !tf_read_file(p, &text, &n) ? tf_json_parse(text, n, NULL) : NULL;
  free(p);
  free(text);
  const TfJson *days = tf_json_get(j, "days");
  for (int i = 0; days && days->type == TJ_ARR && i < days->n; ++i) {
    const TfJson *x = &days->kids[i];
    const char *dd = tf_json_str(tf_json_get(x, "day"));
    if (!dd || strcmp(dd, day)) continue;
    const TfJson *se = tf_json_get(x, "sealed"), *pr = tf_json_get(x, "pairs");
    for (int k = 0; se && se->type == TJ_ARR && k < se->n && h->n_sealed < TF_HOSTS_MAX; ++k)
      if (tf_json_str(&se->kids[k]) && strlen(se->kids[k].str) < TF_EP_HOST) snprintf(h->sealed[h->n_sealed++], TF_EP_HOST, "%s", se->kids[k].str);
    h->dl_sends = (int)num(x, "dl_sends");
    for (int k = 0; pr && pr->type == TJ_ARR && k < pr->n && h->n_pair < 32; ++k) {
      const TfJson *q = &pr->kids[k];
      if (q->type != TJ_ARR || q->n != 3 || !tf_json_str(&q->kids[0]) || !tf_json_str(&q->kids[1]) || q->kids[2].type != TJ_NUM) continue;
      if (strlen(q->kids[0].str) >= TF_EP_HOST || strlen(q->kids[1].str) >= TF_EP_HOST) continue;
      snprintf(h->pair[h->n_pair].from, TF_EP_HOST, "%s", q->kids[0].str);
      snprintf(h->pair[h->n_pair].to, TF_EP_HOST, "%s", q->kids[1].str);
      h->pair[h->n_pair++].why = (int)q->kids[2].num;
    }
  }
  tf_json_free(j);
}
static void hday_write(TfBuf *b, const HostsDay *h) {
  tf_buf_printf(b, "{\"day\":\"%s\",\"dl_sends\":%d,\"sealed\":[", h->day, h->dl_sends);
  for (int i = 0; i < h->n_sealed; ++i) {
    if (i) tf_buf_puts(b, ",");
    tf_buf_json_str(b, h->sealed[i]);
  }
  tf_buf_puts(b, "],\"pairs\":[");
  for (int i = 0; i < h->n_pair; ++i) {
    tf_buf_puts(b, i ? ",[" : "[");
    tf_buf_json_str(b, h->pair[i].from);
    tf_buf_puts(b, ",");
    tf_buf_json_str(b, h->pair[i].to);
    tf_buf_printf(b, ",%d]", h->pair[i].why);
  }
  tf_buf_puts(b, "]}");
}
/* this day's state, and the other day still open (today's and yesterday's) kept beside it */
static void hday_save(const TfClient *c, const HostsDay *h) {
  char today[11], yday[11];
  day_utc(today, 0);
  day_utc(yday, -86400);
  HostsDay other;
  const char *od = !strcmp(h->day, today) ? yday : today;
  hday_load(c, od, &other);
  TfBuf b;
  tf_buf_init(&b);
  tf_buf_puts(&b, "{\"v\":1,\"days\":[");
  hday_write(&b, h);
  if ((!strcmp(h->day, today) || !strcmp(h->day, yday)) && (other.n_sealed || other.dl_sends || other.n_pair)) {
    tf_buf_puts(&b, ",");
    hday_write(&b, &other);
  }
  tf_buf_puts(&b, "]}\n");
  char *p = spath(c, "hosts-days.json");
  if (p && b.p) tf_write_file(p, b.p, b.n);
  free(p);
  tf_buf_free(&b);
}
static int hday_sealed(const HostsDay *h, const char *host) {
  for (int i = 0; i < h->n_sealed; ++i)
    if (!strcmp(h->sealed[i], host)) return 1;
  return 0;
}
/* 34.9.4: the entries of a delta about to be sealed get day_first, 1 for a host's first entry sealed that day */
static void hday_mark(const TfClient *c, const char *day, Day *d) {
  HostsDay h;
  hday_load(c, day, &h);
  for (int i = 0; i < d->n_hs; ++i) {
    d->hs[i].day_first = !hday_sealed(&h, d->hs[i].host);
    if (d->hs[i].day_first && h.n_sealed < TF_HOSTS_MAX) snprintf(h.sealed[h.n_sealed++], TF_EP_HOST, "%s", d->hs[i].host);
  }
  if (d->n_hs) hday_save(c, &h);
}
/* the entry of `host` in the day's pending counts, made when the day has room: 34.6's 8 hosts a day are counted across all
 * of its sends (34.9.3 item 6: a ninth is counted nowhere); -1 when there is none */
static int host_entry(const TfClient *c, const char *day, Day *d, const char *host) {
  int k = 0;
  while (k < d->n_hs && strcmp(d->hs[k].host, host)) ++k;
  if (k < d->n_hs) return k;
  HostsDay h;
  hday_load(c, day, &h);
  int others = 0;
  for (int i = 0; i < h.n_sealed; ++i) {
    int pending = 0;
    for (int q = 0; q < d->n_hs && !pending; ++q) pending = !strcmp(d->hs[q].host, h.sealed[i]);
    others += !pending;
  }
  if (!hday_sealed(&h, host) && d->n_hs + others >= TF_HOSTS_MAX) return -1;
  if (d->n_hs >= TF_HOSTS_MAX) return -1;
  memset(&d->hs[k], 0, sizeof d->hs[k]);
  snprintf(d->hs[k].host, sizeof d->hs[k].host, "%s", host);
  d->n_hs++;
  return k;
}
static int host_ok(const char *host) { return host && strlen(host) < TF_EP_HOST && tf__ep_host_allowed(host, strlen(host)); }
void tf__client_count_move(TfClient *c, const char *from, const char *to, int why) {
  if (!c || !host_ok(from) || !host_ok(to) || !strcmp(from, to) || why < 0 || why >= TF_CLS_N + 2 || !tf__client_telemetry_on(c)) return;
  tf_mutex_lock(&c->tlock);
  char day[11];
  day_utc(day, 0);
  Day d;
  day_load(c, day, &d);
  HostsDay h;
  hday_load(c, day, &h);
  int seen = 0;
  for (int i = 0; i < h.n_pair && !seen; ++i) seen = !strcmp(h.pair[i].from, from) && !strcmp(h.pair[i].to, to) && h.pair[i].why == why;
  const int k = seen || h.n_pair < 32 ? host_entry(c, day, &d, from) : -1; /* 34.9.7 item 4: at most 32 pairs a day */
  if (k >= 0) {
    int m = 0;
    while (m < d.hs[k].n_mv && (strcmp(d.hs[k].mv[m].to, to) || d.hs[k].mv[m].why != why)) ++m;
    if (m == d.hs[k].n_mv && m < 8) {
      snprintf(d.hs[k].mv[m].to, TF_EP_HOST, "%s", to);
      d.hs[k].mv[m].why = why;
      d.hs[k].mv[m].n = 0;
      d.hs[k].n_mv++;
    }
    if (m < d.hs[k].n_mv) {
      d.hs[k].mv[m].n++;
      if (!seen) {
        snprintf(h.pair[h.n_pair].from, TF_EP_HOST, "%s", from);
        snprintf(h.pair[h.n_pair].to, TF_EP_HOST, "%s", to);
        h.pair[h.n_pair++].why = why;
        hday_save(c, &h);
      }
      day_save(c, day, &d);
    }
  }
  tf_mutex_unlock(&c->tlock);
}
void tf__client_count_outcome(TfClient *c, const char *host, const char *what, int cls) {
  if (!c || !host_ok(host) || !what || !tf__client_telemetry_on(c)) return;
  int w = -1;
  for (int i = 0; i < 6; ++i)
    if (!strcmp(what, kOutcome[i])) w = i;
  if (w < 0) return;
  tf_mutex_lock(&c->tlock);
  char day[11];
  day_utc(day, 0);
  Day d;
  day_load(c, day, &d);
  const int k = host_entry(c, day, &d, host);
  if (k >= 0) {
    if (w == 1) d.hs[k].out_failed[cls >= 0 && cls < TF_CLS_N ? cls : TF_CLS_NO_ANSWER]++;
    else d.hs[k].out[w]++;
    day_save(c, day, &d);
  }
  tf_mutex_unlock(&c->tlock);
}
void tf__client_count_host(TfClient *c, const char *host, int unreachable, double ttfb_ms, long long bytes, double body_s, int file_done, int cls,
                           int proto) {
  if (!c || !host || strlen(host) >= TF_EP_HOST || !tf__ep_host_allowed(host, strlen(host)) || !tf__client_telemetry_on(c)) return;
  tf_mutex_lock(&c->tlock);
  char day[11];
  day_utc(day, 0);
  Day d;
  day_load(c, day, &d);
  const int k = host_entry(c, day, &d, host);
  if (k >= 0) {
    if (cls >= 0 && cls < TF_CLS_N) d.hs[k].fail[cls]++; /* 34.9.1: the request's class, when it ends */
    if (file_done == 3) {
      day_save(c, day, &d);
      tf_mutex_unlock(&c->tlock);
      return;
    }
    if (proto >= 1 && proto <= 3 && file_done < 2) d.hs[k].proto[proto - 1]++;
    d.hs[k].files += file_done != 0;
    if (file_done < 2) { /* 2: a file's last byte noted alone, no request of its own */
      d.hs[k].requests++;
      d.hs[k].unreachable += unreachable != 0;
      d.hs[k].bytes += bytes > 0 ? bytes : 0;
      if (ttfb_ms >= 0) {
        int b = 0;
        while (b < 8 && ttfb_ms >= kTtfbMs[b]) ++b;
        d.hs[k].ttfb[b]++;
      }
      /* each transfer of at least 256 KiB: its average rate over its body, in kB/s (1000 bytes) */
      if (bytes >= 256 * 1024 && body_s > 0) {
        const double kbs = (double)bytes / 1000.0 / body_s;
        int b = 0;
        while (b < 9 && kbs >= kKbps[b]) ++b;
        d.hs[k].kbps[b]++;
      }
    }
    day_save(c, day, &d);
  }
  tf_mutex_unlock(&c->tlock);
}
/* 4.0.5 (SPLIT_40.md 35.9): 0 until the server takes the five fields of section 35 (a closed body: an SDK must not send
 * them earlier); they are counted and kept from the first start all the same */
int tf__telemetry_split = 0;
void tf__client_count_split(TfClient *c, const char *host, const char *field, long long n) {
  if (!c || !host || !field || strlen(host) >= TF_EP_HOST || !tf__ep_host_allowed(host, strlen(host)) || !tf__client_telemetry_on(c)) return;
  tf_mutex_lock(&c->tlock);
  char day[11];
  day_utc(day, 0);
  Day d;
  day_load(c, day, &d);
  const int k = host_entry(c, day, &d, host);
  if (k >= 0) {
    if (!strcmp(field, "hedged")) d.hs[k].hedged += n;
    else if (!strcmp(field, "slow_switches")) d.hs[k].slow_switches += n;
    else if (!strcmp(field, "probes")) d.hs[k].probes += n;
    else if (!strcmp(field, "would_probe")) d.hs[k].would_probe += n;
    else if (!strcmp(field, "gain") && n >= 0 && n < 6) d.hs[k].gain[n]++;
    else if (!strcmp(field, "wasted") && n > 0) d.hs[k].wasted_b += n;
    else if (!strcmp(field, "arms_count")) d.hs[k].arms[n ? 1 : 0]++;
    else if (!strcmp(field, "arms_acted")) d.hs[k].arms[n ? 3 : 2]++;
    else if (!strcmp(field, "bad_body")) d.hs[k].fail[TF_CLS_BAD_BODY] += n; /* 35.7 item 3: the decide's count */
    day_save(c, day, &d);
  }
  tf_mutex_unlock(&c->tlock);
}
/* ------------------------------------------------------------------ 4.0.5, API_40.md section 37 */
int tf__telemetry_api = 1, tf__telemetry_ready = 1; /* the live server takes both */
const char *const tf__api_routes[TF_API_ROUTES] = {"config", "challenge", "attest", "assert", "register", "lease", "events", "issues", "sharing"};
int tf__api_route(const char *method, const char *path) {
  static const struct {
    const char *m, *p;
    int r;
  } k[] = {{"GET", "/v1/config", 0},  {"GET", "/v1/attest/challenge", 1}, {"POST", "/v1/attest", 2}, {"POST", "/v1/attest/assert", 3},
           {"POST", "/v1/register", 4}, {"POST", "/v1/model-key", 5},      {"POST", "/v1/events", 6}, {"POST", "/v1/issues", 7}};
  if (!method || !path) return -1;
  const size_t n = strcspn(path, "?");
  for (size_t i = 0; i < sizeof k / sizeof k[0]; ++i)
    if (!strcmp(method, k[i].m) && strlen(k[i].p) == n && !strncmp(path, k[i].p, n)) return k[i].r;
  static const char *const share[2] = {"/v1/uploads", "/v1/contributions"};
  for (int i = 0; i < 2; ++i) {
    const size_t sl = strlen(share[i]);
    if (n >= sl && !strncmp(path, share[i], sl) && (n == sl || path[sl] == '/')) return 8;
  }
  return -1;
}
static int bucket_of(double v, const double *b) {
  int i = 0;
  while (i < 8 && v >= b[i]) ++i;
  return i;
}
int tf__api_bucket_ms(double ms) {
  static const double b[8] = {50, 100, 200, 300, 500, 1000, 2000, 5000};
  return bucket_of(ms, b);
}
int tf__api_bucket_s(double sec) {
  static const double b[8] = {1, 2, 5, 10, 30, 60, 120, 300};
  return bucket_of(sec, b);
}
/* The day's state of 37.4's bounds and day_first, kept beside the day's telemetry (api-days.json) for the last three UTC
 * days: the (host, route) pairs counted (the 12), the (to, why) of each pair's moves (the 4), the routes sealed (each
 * route's first sealed entry of the day says day_first 1) and whether a ready count was sealed. */
#define API_DAYS 3
typedef struct {
  char day[11];
  int n_pairs, n_moves, ready_sealed;
  unsigned sealed;
  struct {
    char host[TF_EP_HOST];
    int route;
  } pairs[TF_API_MAX];
  struct {
    int pair, why;
    char to[TF_EP_HOST];
  } moves[TF_API_MAX * TF_API_MOVES];
} ApiDay;
static void api_days_load(const TfClient *c, ApiDay *d, int *n) {
  *n = 0;
  char *p = spath(c, "api-days.json"), *text = NULL;
  size_t tn = 0;
  TfJson *j = p && !tf_read_file(p, &text, &tn) ? tf_json_parse(text, tn, NULL) : NULL;
  free(p);
  free(text);
  const TfJson *ds = tf_json_get(j, "days");
  for (int i = 0; ds && ds->type == TJ_ARR && i < ds->n && *n < API_DAYS; ++i) {
    const TfJson *x = &ds->kids[i];
    const char *day = tf_json_str(tf_json_get(x, "day"));
    if (!day || strlen(day) != 10) continue;
    ApiDay *a = &d[(*n)++];
    memset(a, 0, sizeof *a);
    snprintf(a->day, sizeof a->day, "%s", day);
    a->sealed = (unsigned)num(x, "sealed");
    a->ready_sealed = num(x, "ready_sealed") != 0;
    const TfJson *pr = tf_json_get(x, "pairs"), *mv = tf_json_get(x, "moves");
    for (int k = 0; pr && pr->type == TJ_ARR && k < pr->n && a->n_pairs < TF_API_MAX; ++k) {
      const TfJson *e = &pr->kids[k];
      if (e->type != TJ_ARR || e->n != 2 || !tf_json_str(&e->kids[0]) || strlen(e->kids[0].str) >= TF_EP_HOST || e->kids[1].type != TJ_NUM) continue;
      snprintf(a->pairs[a->n_pairs].host, TF_EP_HOST, "%s", e->kids[0].str);
      a->pairs[a->n_pairs++].route = (int)e->kids[1].num;
    }
    for (int k = 0; mv && mv->type == TJ_ARR && k < mv->n && a->n_moves < TF_API_MAX * TF_API_MOVES; ++k) {
      const TfJson *e = &mv->kids[k];
      if (e->type != TJ_ARR || e->n != 3 || e->kids[0].type != TJ_NUM || !tf_json_str(&e->kids[1]) || strlen(e->kids[1].str) >= TF_EP_HOST ||
          e->kids[2].type != TJ_NUM)
        continue;
      a->moves[a->n_moves].pair = (int)e->kids[0].num;
      snprintf(a->moves[a->n_moves].to, TF_EP_HOST, "%s", e->kids[1].str);
      a->moves[a->n_moves++].why = (int)e->kids[2].num;
    }
  }
  tf_json_free(j);
}
static void api_days_save(const TfClient *c, const ApiDay *d, int n) {
  TfBuf b;
  tf_buf_init(&b);
  tf_buf_puts(&b, "{\"v\":1,\"days\":[");
  for (int i = 0; i < n; ++i) {
    const ApiDay *a = &d[i];
    tf_buf_printf(&b, "%s{\"day\":\"%s\",\"sealed\":%u,\"ready_sealed\":%d,\"pairs\":[", i ? "," : "", a->day, a->sealed, a->ready_sealed);
    for (int k = 0; k < a->n_pairs; ++k) {
      tf_buf_printf(&b, "%s[", k ? "," : "");
      tf_buf_json_str(&b, a->pairs[k].host);
      tf_buf_printf(&b, ",%d]", a->pairs[k].route);
    }
    tf_buf_puts(&b, "],\"moves\":[");
    for (int k = 0; k < a->n_moves; ++k) {
      tf_buf_printf(&b, "%s[%d,", k ? "," : "", a->moves[k].pair);
      tf_buf_json_str(&b, a->moves[k].to);
      tf_buf_printf(&b, ",%d]", a->moves[k].why);
    }
    tf_buf_puts(&b, "]}");
  }
  tf_buf_puts(&b, "]}\n");
  char *p = spath(c, "api-days.json");
  if (p && b.p) tf_write_file(p, b.p, b.n);
  free(p);
  tf_buf_free(&b);
}
/* the state of `day` (made when absent; the oldest of three goes) */
static ApiDay *api_day_of(ApiDay *d, int *n, const char *day) {
  for (int i = 0; i < *n; ++i)
    if (!strcmp(d[i].day, day)) return &d[i];
  int at = *n < API_DAYS ? (*n)++ : 0;
  if (at == 0 && *n == API_DAYS)
    for (int i = 1; i < API_DAYS; ++i)
      if (strcmp(d[i].day, d[at].day) < 0) at = i;
  memset(&d[at], 0, sizeof d[at]);
  snprintf(d[at].day, sizeof d[at].day, "%s", day);
  return &d[at];
}
/* 37.3 item 7, 37.5 item 6: a delta of `day` being sealed: day_first 1 on the first entry of each route sealed that day,
 * whichever host, and on the day's first ready (the tlock held) */
static void api_day_first(TfClient *c, const char *day, Day *d) {
  const int api = tf__telemetry_api && d->n_api, ready = tf__telemetry_ready && d->has_ready;
  if (!api && !ready) return;
  ApiDay *s = (ApiDay *)calloc(API_DAYS, sizeof *s);
  if (!s) return;
  int n = 0;
  api_days_load(c, s, &n);
  ApiDay *a = api_day_of(s, &n, day);
  for (int i = 0; api && i < d->n_api; ++i) {
    const unsigned bit = 1u << d->api[i].route;
    d->api[i].day_first = !(a->sealed & bit);
    a->sealed |= bit;
  }
  if (ready) {
    d->ready_day_first = !a->ready_sealed;
    a->ready_sealed = 1;
  }
  api_days_save(c, s, n);
  free(s);
}
static int api_host_ok(const char *host) { return host && strlen(host) < TF_EP_HOST && tf__ep_host_allowed(host, strlen(host)); }
/* the day's entry of (host, route), made when the day has room for the pair; NULL when not (the tlock held) */
static ApiEntry *api_entry(Day *d, ApiDay *a, const char *host, int route, int *pair, int *changed) {
  int k = 0;
  while (k < a->n_pairs && (a->pairs[k].route != route || strcmp(a->pairs[k].host, host))) ++k;
  if (k == a->n_pairs) {
    if (a->n_pairs >= TF_API_MAX) return NULL; /* a 13th pair of the day is not counted */
    snprintf(a->pairs[k].host, TF_EP_HOST, "%s", host);
    a->pairs[k].route = route;
    a->n_pairs++;
    *changed = 1;
  }
  *pair = k;
  int i = 0;
  while (i < d->n_api && (d->api[i].route != route || strcmp(d->api[i].host, host))) ++i;
  if (i == d->n_api) {
    if (d->n_api >= TF_API_MAX) return NULL;
    memset(&d->api[i], 0, sizeof d->api[i]);
    snprintf(d->api[i].host, TF_EP_HOST, "%s", host);
    d->api[i].route = route;
    d->n_api++;
  }
  return &d->api[i];
}
void tf__client_count_api(TfClient *c, const char *host, int route, int cls, double total_ms, int conn_new, double connect_ms, int proto) {
  if (!c || route < 0 || route >= TF_API_ROUTES || !api_host_ok(host) || !tf__client_telemetry_on(c)) return;
  ApiDay *s = (ApiDay *)calloc(API_DAYS, sizeof *s);
  if (!s) return;
  tf_mutex_lock(&c->tlock);
  char day[11];
  day_utc(day, 0);
  Day d;
  day_load(c, day, &d);
  int n = 0, pair = -1, changed = 0;
  api_days_load(c, s, &n);
  ApiDay *a = api_day_of(s, &n, day);
  ApiEntry *e = api_entry(&d, a, host, route, &pair, &changed);
  if (e) {
    e->requests++;
    if (cls >= 0 && cls < TF_CLS_N) e->fail[cls]++;
    if (total_ms >= 0) e->total[tf__api_bucket_ms(total_ms)]++;
    if (conn_new == 1) {
      e->new_conn++;
      if (connect_ms >= 0) e->connect[tf__api_bucket_ms(connect_ms)]++;
    } else if (conn_new == 0) {
      e->reused++;
    }
    if (proto >= 1 && proto <= 3) e->proto[proto - 1]++;
    day_save(c, day, &d);
  }
  if (changed) api_days_save(c, s, n);
  tf_mutex_unlock(&c->tlock);
  free(s);
}
void tf__client_count_api_move(TfClient *c, const char *host, int route, const char *to, int why) {
  if (!c || route < 0 || route >= TF_API_ROUTES || why < 0 || why >= TF_CLS_N || !api_host_ok(host) || !api_host_ok(to) || !strcmp(host, to) ||
      !tf__client_telemetry_on(c))
    return;
  ApiDay *s = (ApiDay *)calloc(API_DAYS, sizeof *s);
  if (!s) return;
  tf_mutex_lock(&c->tlock);
  char day[11];
  day_utc(day, 0);
  Day d;
  day_load(c, day, &d);
  int n = 0, pair = -1, changed = 0;
  api_days_load(c, s, &n);
  ApiDay *a = api_day_of(s, &n, day);
  ApiEntry *e = api_entry(&d, a, host, route, &pair, &changed);
  int seen = 0, distinct = 0;
  for (int k = 0; e && k < a->n_moves; ++k)
    if (a->moves[k].pair == pair) {
      distinct++;
      seen |= a->moves[k].why == why && !strcmp(a->moves[k].to, to);
    }
  if (e && !seen && distinct < TF_API_MOVES && a->n_moves < TF_API_MAX * TF_API_MOVES) {
    a->moves[a->n_moves].pair = pair;
    a->moves[a->n_moves].why = why;
    snprintf(a->moves[a->n_moves].to, TF_EP_HOST, "%s", to);
    a->n_moves++;
    changed = 1;
    seen = 1;
  }
  if (e && seen) { /* a move of a 5th (to, why) of the day is not counted */
    int k = 0;
    while (k < e->n_mv && (e->mv[k].why != why || strcmp(e->mv[k].to, to))) ++k;
    if (k == e->n_mv && e->n_mv < TF_API_MOVES) {
      snprintf(e->mv[k].to, TF_EP_HOST, "%s", to);
      e->mv[k].why = why;
      e->mv[k].n = 0;
      e->n_mv++;
    }
    if (k < e->n_mv) e->mv[k].n++;
    day_save(c, day, &d);
  }
  if (changed) api_days_save(c, s, n);
  tf_mutex_unlock(&c->tlock);
  free(s);
}
void tf__client_count_ready_kind(TfClient *c, int kind, double seconds) {
  if (!c || !tf__client_telemetry_on(c)) return;
  tf_mutex_lock(&c->tlock);
  char day[11];
  day_utc(day, 0);
  Day d;
  day_load(c, day, &d);
  d.has_ready = 1;
  if (kind == 2) d.ready_not++;
  else if (kind == 0) d.ready_first[tf__api_bucket_s(seconds < 0 ? 0 : seconds)]++;
  else d.ready_later[tf__api_bucket_s(seconds < 0 ? 0 : seconds)]++;
  day_save(c, day, &d);
  tf_mutex_unlock(&c->tlock);
}
void tf__client_count_ready(TfClient *c, int ok, double seconds) {
  if (c) tf__client_count_ready_kind(c, !ok ? 2 : c->launch_new ? 0 : 1, seconds);
}

/* 34.6's check, as the server's (tools/steering40.py telemetry_problem): NULL when `hosts` may be sent, else why not */
const char *tf__hosts_problem(const TfJson *hosts) {
  static const char *const fields[] = {"role", "host", "files", "bytes", "requests", "unreachable", "hedged", "slow_switches", "ttfb_ms", "kbps"};
  static const char *const more[] = {"fail", "proto", "day_first", "moves", "outcome"}; /* 34.9 (4.0.4) */
  if (!hosts || hosts->type != TJ_ARR || hosts->n > TF_HOSTS_MAX) return "hosts: a list of at most 8";
  int moves = 0;
  for (int i = 0; i < hosts->n; ++i) {
    const TfJson *h = &hosts->kids[i];
    if (h->type != TJ_OBJ) return "exactly the ten fields";
    for (int f = 0; f < 10; ++f)
      if (!tf_json_get(h, fields[f])) return "exactly the ten fields";
    for (int k = 0; k < h->n; ++k) {
      int known = 0;
      for (int f = 0; f < 10 && !known; ++f) known = !strcmp(h->kids[k].key, fields[f]);
      for (int f = 0; f < 5 && !known; ++f) known = !strcmp(h->kids[k].key, more[f]);
      if (!known) return "the ten fields, and only fail, proto, day_first, moves and outcome beside them";
    }
    const char *role = tf_json_str(tf_json_get(h, "role")), *host = tf_json_str(tf_json_get(h, "host"));
    if (!role || strcmp(role, "models")) return "role: models";
    if (!host || !tf__ep_host_allowed(host, strlen(host))) return "host: a host of the allow-list";
    for (int j = 0; j < i; ++j)
      if (!strcmp(tf_json_str(tf_json_get(&hosts->kids[j], "host")) ? tf_json_str(tf_json_get(&hosts->kids[j], "host")) : "", host)) return "a host twice";
    for (int f = 2; f < 8; ++f) {
      const TfJson *v = tf_json_get(h, fields[f]);
      if (!tf_json_is_int(v) || v->num < 0) return "a whole number, 0 or more";
    }
    for (int f = 8; f < 10; ++f) {
      const TfJson *v = tf_json_get(h, fields[f]);
      if (!v || v->type != TJ_ARR || v->n != (f == 8 ? 9 : 10)) return "a bucket list of its length";
      for (int k = 0; k < v->n; ++k)
        if (!tf_json_is_int(&v->kids[k]) || v->kids[k].num < 0) return "a bucket list of whole numbers";
    }
    /* 34.9.1: closed objects of their keys */
    for (int pass = 0; pass < 2; ++pass) {
      const TfJson *v = tf_json_get(h, pass ? "proto" : "fail");
      if (!v) continue;
      if (v->type != TJ_OBJ) return "fail and proto: objects";
      for (int k = 0; k < v->n; ++k) {
        int known = 0;
        for (int q = 0; q < (pass ? 3 : TF_CLS_N) && !known; ++q) known = !strcmp(v->kids[k].key, pass ? kProto[q] : tf__cls_names[q]);
        if (!known || !tf_json_is_int(&v->kids[k]) || v->kids[k].num < 0) return "fail and proto: their keys, whole numbers";
      }
    }
    const TfJson *df = tf_json_get(h, "day_first");
    if (df && (df->type != TJ_NUM || (df->num != 0 && df->num != 1))) return "day_first: 0 or 1";
    /* 34.9.7 */
    const TfJson *mv = tf_json_get(h, "moves");
    if (mv) {
      if (mv->type != TJ_ARR) return "moves: a list";
      for (int k = 0; k < mv->n; ++k) {
        const TfJson *m = &mv->kids[k];
        const char *to = tf_json_str(tf_json_get(m, "to")), *why = tf_json_str(tf_json_get(m, "why"));
        const TfJson *n = tf_json_get(m, "n");
        if (m->type != TJ_OBJ || m->n != 3 || !to || !why || !n) return "moves: exactly to, why and n";
        if (!tf__ep_host_allowed(to, strlen(to)) || !strcmp(to, host)) return "moves.to: another host of the allow-list";
        int w = 0;
        for (int q = 0; q < TF_CLS_N + 2 && !w; ++q) w = !strcmp(why, kMoveWhy[q]);
        if (!w) return "moves.why: a class of 34.9.1, slow or hedge";
        if (!tf_json_is_int(n) || n->num < 1) return "moves.n: 1 or more";
        for (int q = 0; q < k; ++q)
          if (!strcmp(tf_json_str(tf_json_get(&mv->kids[q], "to")) ? tf_json_str(tf_json_get(&mv->kids[q], "to")) : "", to) &&
              !strcmp(tf_json_str(tf_json_get(&mv->kids[q], "why")) ? tf_json_str(tf_json_get(&mv->kids[q], "why")) : "", why))
            return "moves: a (to, why) twice";
      }
      moves += mv->n;
      if (moves > 32) return "more than 32 moves in the body";
    }
    const TfJson *oc = tf_json_get(h, "outcome");
    if (oc) {
      if (oc->type != TJ_OBJ) return "outcome: an object";
      for (int k = 0; k < oc->n; ++k) {
        int known = 0;
        for (int q = 0; q < 6 && !known; ++q) known = !strcmp(oc->kids[k].key, kOutcome[q]);
        if (!known) return "outcome: its keys";
        const TfJson *v = &oc->kids[k];
        if (!strcmp(v->key, "failed")) {
          if (v->type != TJ_OBJ) return "outcome.failed: an object of the classes";
          for (int q = 0; q < v->n; ++q) {
            int kc = 0;
            for (int z = 0; z < TF_CLS_N && !kc; ++z) kc = !strcmp(v->kids[q].key, tf__cls_names[z]);
            if (!kc || !tf_json_is_int(&v->kids[q]) || v->kids[q].num < 0) return "outcome.failed: the classes, whole numbers";
          }
        } else if (!tf_json_is_int(v) || v->num < 0) {
          return "outcome: whole numbers, 0 or more";
        }
      }
    }
  }
  return NULL;
}

/* tests (steering_40.json hosts_send): adds a step's counts to a host's entry of today, as requests would */
void tf__client_hosts_add_test(TfClient *c, const char *host, const TfJson *add) {
  if (!c || !host_ok(host) || !tf__client_telemetry_on(c)) return;
  tf_mutex_lock(&c->tlock);
  char day[11];
  day_utc(day, 0);
  Day d;
  day_load(c, day, &d);
  const int k = host_entry(c, day, &d, host);
  if (k >= 0) {
    d.hs[k].requests += num(add, "requests");
    d.hs[k].files += num(add, "files");
    d.hs[k].bytes += num(add, "bytes");
    d.hs[k].unreachable += num(add, "unreachable");
    d.hs[k].hedged += num(add, "hedged");
    d.hs[k].slow_switches += num(add, "slow_switches");
    long long t[TF_CLS_N];
    const TfJson *tb = tf_json_get(add, "ttfb_ms"), *kb = tf_json_get(add, "kbps");
    for (int q = 0; tb && q < 9 && q < tb->n; ++q) d.hs[k].ttfb[q] += (long long)tb->kids[q].num;
    for (int q = 0; kb && q < 10 && q < kb->n; ++q) d.hs[k].kbps[q] += (long long)kb->kids[q].num;
    memset(t, 0, sizeof t);
    read_arr(tf_json_get(add, "fail"), tf__cls_names, TF_CLS_N, t);
    for (int q = 0; q < TF_CLS_N; ++q) d.hs[k].fail[q] += t[q];
    memset(t, 0, sizeof t);
    read_arr(tf_json_get(add, "proto"), kProto, 3, t);
    for (int q = 0; q < 3; ++q) d.hs[k].proto[q] += t[q];
    day_save(c, day, &d);
  }
  tf_mutex_unlock(&c->tlock);
}
void tf__client_test_config(TfClient *c, const char *json) {
  tf_mutex_lock(&c->lock);
  free(c->config);
  c->config = dupstr(json);
  c->config_exp = now_unix() + 86400;
  c->config_gen++;
  tf_mutex_unlock(&c->lock);
}
/* App-reported (SPEC 6.3), counted into today's sums as the app's fallback (4.0: app_ayahs). Validated by the
 * caller. */
void tf__client_count_recited(TfClient *c, int surah, int ayah_from, int ayah_to) {
  TfRecitedCount k;
  memset(&k, 0, sizeof k);
  k.source = 2;
  k.surah = surah;
  k.first = ayah_from;
  k.last = ayah_to;
  tf__client_count_take_range(c, &k);
}
/* One take's recited range into the day (its own day: a take finished after a restart counts on the day it began):
 * measured (ayahs, surah_ayahs), the app's (app_ayahs, app_surah_ayahs), or nothing, and the app's judgement (17.9;
 * each rule of an incorrect ayah adds 1 to rule_checks and rule_flags). A take id is counted once: the day keeps the
 * ids it counted in the same write as the counts. */
/* the session's sets of ayahs (17.8 repeat_ayahs; 17.9 first and repeat): key surah * 300 + ayah, in memory */
static int sess_bit(uint8_t *set, int surah, int ayah) {
  const int k = surah * 300 + ayah;
  const int was = set[k >> 3] >> (k & 7) & 1;
  set[k >> 3] |= (uint8_t)(1u << (k & 7));
  return was;
}

/* The app's outcomes of a take (17.9) on the ayahs counted for it (`measured`: the detector's range; else the app's
 * own): the whole-range outcome on every ayah per_ayah does not name; a per_ayah entry outside the measured range is
 * dropped (unpaired). Each judged ayah counts toward first or repeat in its session, the install's tenure and its UTC
 * week (judged_tenure, trend; the week's counts go to the Core's journal in one call per take). A take counted
 * through a refrain tie has no sure ayah number: its outcomes count toward the surah and the totals, not toward first
 * or repeat. A range outcome's mistakes count once for the range (as in the Apple SDK); each rule of an incorrect
 * ayah adds 1 to that rule's checks and flags. The Apple SDK's judge(), ported. */
static void judge(TfClient *c, Day *d, TfLearner *j, const char *day, const TfRecitedCount *r, int measured) {
  const TfRecited *a = r->app;
  if (!a || !a->surah || (!a->whole.set && !a->n_per)) return;
  for (int i = 0; measured && i < a->n_per; ++i)
    if (a->surah != r->surah || a->per[i].ayah < r->first || a->per[i].ayah > r->last) d->j_unpaired++;
  if (a->whole.set && !a->whole.correct) d->j_mistakes += a->whole.mistakes;
  const int ten = tf__learner_tenure(j, day);
  int wk_judged = 0, wk_correct = 0;
  for (int ay = r->first; ay <= r->last; ++ay) {
    const TfPerAyah *pe = NULL;
    for (int i = 0; a->surah == r->surah && i < a->n_per; ++i)
      if (a->per[i].ayah == ay) pe = &a->per[i];
    const TfOutcomeX *o = pe ? &pe->o : a->whole.set ? &a->whole : NULL;
    if (!o) continue;
    const int tie = r->ties > 0;
    const int first = !tie && !sess_bit(c->sess_judged, r->surah, ay);
    d->j_ayahs++;
    d->j_surah[r->surah]++;
    d->tenure[ten][0]++;
    wk_judged++;
    wk_correct += o->correct ? 1 : 0;
    if (measured) d->j_measured++;
    if (first) d->j_first++;
    else if (!tie) d->j_repeat++;
    if (o->correct) {
      d->j_correct++;
      if (first) d->j_first_correct++;
      else if (!tie) d->j_repeat_correct++;
      d->c_surah[r->surah]++;
      d->tenure[ten][1]++;
    } else {
      d->j_incorrect++;
      if (pe) d->j_mistakes += pe->o.mistakes;
      for (int i = 0; i < o->n_rules; ++i) {
        int dup = 0;
        for (int k = 0; k < i; ++k) dup |= !strcmp(o->rules[k], o->rules[i]);
        Rule *ru = dup ? NULL : day_rule(d, o->rules[i], 1);
        if (ru) {
          ru->checks++;
          ru->flags++;
        }
      }
    }
  }
  tf__learner_judged(c, j, day, wk_judged, wk_correct);
}

/* A take counted through a refrain tie (R5: equally good ranges besides the one counted) counts toward a juz only when
 * every copy lies in that juz (17.8). Without the session context every copy is in the counted surah (a tie across
 * surahs counts nothing), so a surah inside one juz settles it; a take the context decided may have copies elsewhere. */
static int tie_in_one_juz(const TfRecitedCount *r) {
  return !r->context && tf__juz_of(r->surah, 1) == tf__juz_of(r->surah, tf__ayah_count(r->surah));
}

/* One take's recited range into the day (its own day: a take finished after a restart counts on the day it began):
 * measured (ayahs, surah_ayahs, juz_ayahs, repeat_ayahs), the app's (app_ayahs, app_surah_ayahs), or nothing, and
 * the app's judgement (17.9). `late`: the app's report of a measured take that came after the take ended: its outcomes
 * only. A take id is counted once: the day keeps the ids it counted in the same write as the counts. Each count is
 * kept whatever the switches; a group switched off is not sent (day_body). */
void tf__client_count_take_range(TfClient *c, const TfRecitedCount *r) {
  if (!c || !r || !tf__client_telemetry_on(c)) return;
  /* 22.7.2 item 4 (4.1.0): a range outside the ayah table counts nothing (until 4.1.0 an ayah up to 286 counted) */
  const int n = r->source && tf__recited_ok(r->surah, r->first, r->last) ? r->last - r->first + 1 : 0;
  tf_mutex_lock(&c->tlock);
  char day[11];
  if (r->day && strlen(r->day) == 10) snprintf(day, sizeof day, "%s", r->day);
  else day_utc(day, 0);
  Day d;
  day_load(c, day, &d);
  int seen = 0;
  for (int i = 0; r->take_id && i < d.n_ids; ++i) seen |= d.ids[i] == r->take_id;
  if (!seen) {
    TfLearner j;
    tf__learner_load(c, &j);
    if (n && r->source == 1 && !r->late) {
      d.ayahs += n;
      d.surah_ayahs[r->surah] += n;
      d.rt[0]++;
      if (r->context) d.rt[1]++;
      /* a take counted through a refrain tie: in a juz only when every copy is (tie_in_one_juz), never a repeat; 22.7: every
       * ayah of the range once in ayah_counts, whatever the tie */
      const int tie = r->ties > 0, in_juz = !tie || tie_in_one_juz(r);
      for (int ay = r->first; ay <= r->last; ++ay) {
        if (in_juz) d.juz[tf__juz_of(r->surah, ay)]++;
        if (!tie && sess_bit(c->sess_counted, r->surah, ay)) d.repeat_ayahs++;
        const int at = ayah_at(r->surah, ay);
        if (at >= 0 && d.ay[at] < 4000000000u) d.ay[at]++;
      }
    } else if (n && r->source == 2) {
      d.app_ayahs += n;
      d.app_surah_ayahs[r->surah] += n;
      d.rt[3]++;
    } else if (r->take_id) {
      d.rt[2]++;
    }
    if (r->recovered) d.rt[4]++;
    if (n) judge(c, &d, &j, day, r, r->source == 1);
    if (r->take_id) {
      if (d.n_ids == MAX_TAKE_IDS) {
        memmove(d.ids, d.ids + 1, sizeof d.ids[0] * (MAX_TAKE_IDS - 1));
        d.n_ids--;
      }
      d.ids[d.n_ids++] = r->take_id;
    }
    day_save(c, day, &d);
  }
  tf_mutex_unlock(&c->tlock);
}

/* 17.8 `lease`: one lease request's outcome (0 ok; 1 offline, 2 refused, 3 expired, 4 clock, 5 attestation, 6 other) */
void tf__client_count_lease(TfClient *c, int outcome) {
  if (!c || !tf__client_telemetry_on(c) || outcome < 0 || outcome > 6) return;
  tf_mutex_lock(&c->tlock);
  char day[11];
  day_utc(day, 0);
  Day d;
  day_load(c, day, &d);
  if (outcome == 0) d.lease_ok++;
  else d.lease_failed[outcome - 1]++;
  day_save(c, day, &d);
  tf_mutex_unlock(&c->tlock);
}

int tf__learner_test_kill; /* tests: the Client ends as a killed process would, its open session left on disk */
/* The analytics session ends (the Model closed, the Client ended, or a process that ended left one open, closed at the
 * next start): its seconds of audio into session_s, and the session's sets of counted and judged ayahs start again.
 * The journal is written first: a kill between the two writes loses the session rather than counting it twice. */
void tf__client_session_close(TfClient *c) {
  if (!c) return;
  tf_mutex_lock(&c->tlock);
  TfLearner j;
  tf__learner_load(c, &j);
  if (j.session_open) {
    const long long ms = j.session_ms;
    j.session_open = 0;
    j.session_ms = 0;
    tf__learner_save_session(c, &j);
    if (ms > 0 && tf__client_telemetry_on(c)) {
      char day[11];
      day_utc(day, 0);
      Day d;
      day_load(c, day, &d);
      d.session_n[bucket((double)ms / 1000.0, kSessionSV, 6)]++;
      day_save(c, day, &d);
    }
  }
  memset(c->sess_counted, 0, sizeof c->sess_counted);
  memset(c->sess_judged, 0, sizeof c->sess_judged);
  tf_mutex_unlock(&c->tlock);
}
TfRecitedWait *tf__client_recited_wait(TfClient *c) { return c ? &c->rwait : NULL; }
void tf__client_recited_lock(TfClient *c, int lock) {
  if (lock) tf_mutex_lock(&c->rlock);
  else tf_mutex_unlock(&c->rlock);
}
/* 1 when a take id is among the ids the last 8 days counted */
int tf__client_take_counted(TfClient *c, uint64_t take_id) {
  if (!c || !take_id) return 0;
  int seen = 0;
  tf_mutex_lock(&c->tlock);
  for (int back = 0; back < 8 && !seen; ++back) {
    char day[11];
    day_utc(day, -86400LL * back);
    Day d;
    day_load(c, day, &d);
    for (int i = 0; i < d.n_ids; ++i) seen |= d.ids[i] == take_id;
  }
  tf_mutex_unlock(&c->tlock);
  return seen;
}
/* flags.metrics.<group> of the verified config (17.8): on unless it is false. The whole of analytics is off apart
 * from this (tf__client_telemetry_on). */
int tf__client_metric_on(const TfClient *c, const char *group) {
  tf_mutex_lock((TfMutex *)&c->lock);
  if (!c->config || c->config_exp <= now_unix()) {
    tf_mutex_unlock((TfMutex *)&c->lock);
    return 1;
  }
  TfJson *j = tf_json_parse(c->config, strlen(c->config), NULL);
  tf_mutex_unlock((TfMutex *)&c->lock);
  const TfJson *f = tf_json_get(tf_json_get(tf_json_get(j, "flags"), "metrics"), group);
  const int v = !(f && f->type == TJ_BOOL && !f->boolean);
  tf_json_free(j);
  return v;
}
/* App-reported (SPEC 6.3): the app's own judge checked `checked` items of a rule and flagged `flagged` of them.
 * Validated by the caller. A call with checked 0 counts nothing and takes no place among the day's rules; a 33rd
 * rule of the day is dropped. Returns 1 when the report was dropped, else 0. */
int tf__client_count_checks(TfClient *c, const char *rule, int checked, int flagged) {
  if (!c || !tf__client_telemetry_on(c) || checked <= 0) return 0;
  tf_mutex_lock(&c->tlock);
  char day[11];
  day_utc(day, 0);
  Day d;
  day_load(c, day, &d);
  Rule *r = day_rule(&d, rule, 1);
  if (r) {
    r->checks += checked;
    r->flags += flagged;
    if (!strcmp(rule, "word")) d.words += checked;
    day_save(c, day, &d);
  }
  tf_mutex_unlock(&c->tlock);
  return r ? 0 : 1;
}

/* today's counts as the delta that would be sent now (a fixed report id of zeros), for the tests; caller frees */
char *tf__client_day_body(TfClient *c) {
  tf_mutex_lock(&c->tlock);
  char day[11];
  day_utc(day, 0);
  Day d;
  day_load(c, day, &d);
  char *body = day_body(c, day, &d, "00000000000000000000000000000000");
  tf_mutex_unlock(&c->tlock);
  return body;
}

#define TF_DELTA_S (15 * 60) /* a delta every 15 minutes while a client is open */
#define TF_CORE_TICK_S 10 /* the Core's tick: the recited journal is written at least this often (17.6) */
static void seal(TfClient *c, int include_today);

void tf__client_session_finished(TfClient *c, const TfSessionStats *st) {
  if (!c || !st) return;
  tf__sharing_session(c, st->end, st->speech_frames); /* 4.0: how the take ended and its speech (20.2) */
  if (!tf__client_telemetry_on(c)) return;
  tf_mutex_lock(&c->tlock);
  char day[11];
  day_utc(day, 0);
  Day d;
  day_load(c, day, &d);
  /* the cohort: model version, build, context, backend (always the CPU engine here) */
  Cohort key;
  memset(&key, 0, sizeof key);
  snprintf(key.backend, sizeof key.backend, "cpu");
  if (st->model) {
    snprintf(key.revision, sizeof key.revision, "%s", tf_model_version(st->model));
    snprintf(key.build, sizeof key.build, "%s", tf_model_build(st->model));
  } else {
    snprintf(key.revision, sizeof key.revision, "%s", st->version ? st->version : "");
    snprintf(key.build, sizeof key.build, "%s", st->build ? st->build : "");
  }
  snprintf(key.context, sizeof key.context, "%s", st->context ? st->context : "");
  Cohort *x = NULL;
  for (int i = 0; i < d.n; ++i)
    if (!strcmp(d.co[i].revision, key.revision) && !strcmp(d.co[i].build, key.build) && !strcmp(d.co[i].context, key.context) &&
        !strcmp(d.co[i].backend, key.backend))
      x = &d.co[i];
  if (!x) {
    if (d.n < 16) x = &d.co[d.n++];
    else { /* merged into the smallest */
      x = &d.co[0];
      for (int i = 1; i < d.n; ++i)
        if (d.co[i].sessions < x->sessions) x = &d.co[i];
    }
    if (!x->sessions) *x = key;
  }
  x->sessions++;
  x->minutes += st->audio_s / 60.0;
  x->chunks += st->chunks;
  x->aborted += st->aborted != 0;
  if (!st->aborted) {
    /* 6.2: a take counts when it ended with its Heads; a cancelled or failed one adds nothing here */
    x->takes++;
    x->audio_ms += st->audio_ms;
    x->speech_ms += 40LL * st->speech_frames;
    x->silence_ms += 40LL * st->silence_frames;
    x->compute_us += st->compute_us;
    for (int h = 0; h < TF_HEAD_COUNT; ++h) x->tokens[h] += st->tokens[h];
  }
  if (st->fallback > 0) {
    static const int map[] = {0, 0, 1, 4, 6, 5, 7};
    x->fb[map[st->fallback < 7 ? st->fallback : 6]]++;
  }
  if (st->chunks > 0 && st->compute_s > 0) {
    x->lat[bucket(1000.0 * st->compute_s / st->chunks, kLatV, 7)] += st->chunks;
    x->rtf[bucket(st->audio_s > 0 ? st->compute_s / st->audio_s : 9, kRtfV, 4)] += st->chunks;
  }
  if (st->cold_start && st->model_load_ms > 0) x->cold[bucket(st->model_load_ms, kMsV, 5)]++;
  if (st->model_load_ms > 0) x->load[bucket(st->model_load_ms, kMsV, 5)]++;
  if (st->decoded) {
    /* margin and confidence per emitted token, from the decoded layer */
    for (int i = 0; i < st->decoded->n_tokens; ++i) {
      const TfToken *t = &st->decoded->tokens[i];
      x->margin[bucket(t->margin, kMarginV, 5)]++;
      if (t->confidence == t->confidence) x->conf[bucket(t->confidence, kConfV, 5)]++;
    }
  }
  /* 4.0 (17.8): a take with audio makes the day active and adds to the open session; one that ended with its Heads
   * counts its length (take_s) and its speech by local hour (hour_speech_s) */
  if (st->audio_s > 0) {
    if (!st->aborted && st->audio_ms > 0) d.take_n[bucket((double)st->audio_ms / 1000.0, kTakeSV, 7)]++;
    for (int h = 0; !st->aborted && h < 24; ++h) d.hour_ms[h] += st->hour_ms[h] > 0 ? st->hour_ms[h] : 0;
    TfLearner j;
    tf__learner_load(c, &j);
    char local[11];
    tf__local_now(local, NULL);
    tf__learner_mark_active(c, &j, day, local); /* the Core's journal (R10) */
    j.session_open = 1;
    j.session_ms += (long long)(st->audio_s * 1000.0 + 0.5);
    tf__learner_save_session(c, &j);
  }
  day_save(c, day, &d);
  tf_mutex_unlock(&c->tlock);
  /* the next SDK call 15 minutes after the last delta is a send point: seal now; the timer (when running) sends */
  if (now_unix() - c->last_seal >= TF_DELTA_S) {
    seal(c, 1);
    tf_mutex_lock(&c->tm);
    c->t_send = 1;
    tf_cond_signal(&c->tcv);
    tf_mutex_unlock(&c->tm);
  }
}

static int list_days(const TfClient *c, char days[][11], int max) {
  int n = 0;
#ifdef _WIN32
  char *pat = spath(c, "telemetry-*.json");
  WIN32_FIND_DATAA fd;
  HANDLE h = pat ? FindFirstFileA(pat, &fd) : INVALID_HANDLE_VALUE;
  free(pat);
  if (h != INVALID_HANDLE_VALUE) {
    do {
      if (n < max && strlen(fd.cFileName) == 25) snprintf(days[n++], 11, "%.10s", fd.cFileName + 10);
    } while (FindNextFileA(h, &fd));
    FindClose(h);
  }
#else
  DIR *dd = opendir(c->dir);
  struct dirent *e;
  while (dd && (e = readdir(dd))) {
    if (n < max && !strncmp(e->d_name, "telemetry-", 10) && strlen(e->d_name) == 25) snprintf(days[n++], 11, "%.10s", e->d_name + 10);
  }
  if (dd) closedir(dd);
#endif
  return n;
}

static void drop_day(const TfClient *c, const char *day) {
  char name[64];
  snprintf(name, sizeof name, "telemetry-%s.json", day);
  char *p = spath(c, name);
  if (p) remove(p);
  free(p);
}

/* Sealing (2.0.1): the counts of a day since its last delta (telemetry-<day>.json) become a delta with a fresh random
 * report_id, frozen as the exact body to send (report-<day>-<sealed at>-<report_id>.json), so a retry sends the same
 * bytes. The pending file is first renamed to sealing-<day>-<sealed at>-<report_id>.json (atomic): a crash between
 * the two steps finishes the same seal under the same id later, never counting twice. Each day is sealed under its
 * own day, so no delta spans midnight; a day with nothing counted seals nothing. Tried and rejected: one file per
 * day rewritten until midnight (2.0.0: a day's counts reached the server only the next day). */
static int list_prefixed(const TfClient *c, const char *prefix, char names[][96], int max) {
  int n = 0;
  const size_t pl = strlen(prefix);
#ifdef _WIN32
  char pat[64];
  snprintf(pat, sizeof pat, "%s*.json", prefix);
  char *pp = spath(c, pat);
  WIN32_FIND_DATAA fd;
  HANDLE h = pp ? FindFirstFileA(pp, &fd) : INVALID_HANDLE_VALUE;
  free(pp);
  if (h != INVALID_HANDLE_VALUE) {
    do {
      if (n < max && strlen(fd.cFileName) < 96 && !strncmp(fd.cFileName, prefix, pl)) snprintf(names[n++], 96, "%s", fd.cFileName);
    } while (FindNextFileA(h, &fd));
    FindClose(h);
  }
#else
  DIR *dd = opendir(c->dir);
  struct dirent *e;
  while (dd && (e = readdir(dd)))
    if (n < max && strlen(e->d_name) < 96 && !strncmp(e->d_name, prefix, pl) && strstr(e->d_name, ".json")) snprintf(names[n++], 96, "%s", e->d_name);
  if (dd) closedir(dd);
#endif
  /* by name: by day, then by the time sealed */
  for (int i = 1; i < n; ++i)
    for (int k = i; k > 0 && strcmp(names[k], names[k - 1]) < 0; --k) {
      char t[96];
      memcpy(t, names[k], 96);
      memcpy(names[k], names[k - 1], 96);
      memcpy(names[k - 1], t, 96);
    }
  return n;
}
static void remove_named(const TfClient *c, const char *name) {
  char *p = spath(c, name);
  if (p) remove(p);
  free(p);
}
/* sealing-<day>-<t10>-<id32>.json: write the report from it, then remove it */
/* the learner facts and the trend a delta of `day` carries now (17.8, 17.9): from the journal, once, while their
 * group is on */
static void facts_for(TfClient *c, const TfLearner *j, const char *day, Facts *f) {
  memset(f, 0, sizeof *f);
  if (tf__client_metric_on(c, "learner")) f->learner = tf__learner_facts(j, day, f->l, f->gap, f->streak);
  char week[11];
  if (tf__client_metric_on(c, "judged")) f->trend = tf__learner_trend(j, day, f->trend_v, week);
}
/* what a written delta carried: its learner facts and its trend are marked sent in the journal (also after a kill
 * between the delta and the journal: the next seal repairs it from the delta before anything else) */
static void mark_from_report(TfClient *c, const char *rp) {
  char *text = NULL;
  size_t n = 0;
  TfJson *r = rp && !tf_read_file(rp, &text, &n) ? tf_json_parse(text, n, NULL) : NULL;
  free(text);
  const char *day = tf_json_str(tf_json_get(r, "day"));
  if (day && (tf_json_get(r, "learner") || tf_json_get(r, "trend"))) {
    TfLearner j;
    tf__learner_load(c, &j);
    if (tf_json_get(r, "learner")) tf__learner_mark_sent(c, &j, day);
    if (tf_json_get(r, "trend")) {
      char mon[11], last[11];
      tf__day_monday(day, mon);
      tf__day_str(tf__day_num(mon) - 7, last);
      if (!j.trend_week[0] || strcmp(j.trend_week, last) < 0) tf__learner_trend_sent(c, &j, last);
    }
  }
  tf_json_free(r);
}
static void finish_seal(TfClient *c, const char *sealing) {
  if (strlen(sealing) != 8 + 10 + 1 + 10 + 1 + 32 + 5) {
    remove_named(c, sealing);
    return;
  }
  char day[11], rid[33], rname[96];
  snprintf(day, sizeof day, "%.10s", sealing + 8);
  snprintf(rid, sizeof rid, "%.32s", sealing + 8 + 10 + 1 + 10 + 1);
  snprintf(rname, sizeof rname, "report-%s", sealing + 8);
  char *rp = spath(c, rname);
  int ok = rp && tf_file_exists(rp);
  Day *d = ok ? NULL : (Day *)malloc(sizeof *d); /* on the heap: a Day is large, and seal's callers hold one */
  if (!ok && !d) {
    free(rp);
    return; /* out of memory: the seal is finished later */
  }
  if (!ok) {
    day_load_file(c, sealing, d);
    api_day_first(c, day, d); /* 4.0.5 (37.3 item 7, 37.5 item 6) */
    TfLearner j;
    tf__learner_load(c, &j);
    Facts f;
    facts_for(c, &j, day, &f);
    t_facts = &f;
    hday_mark(c, day, d); /* 34.9.4 */
    char *body = day_empty(d) ? NULL : day_body(c, day, d, rid);
    /* 22.7.3 item 3 (4.1.0): a body over 65,536 bytes drops more of the smallest ayah counts until it fits */
    for (int keep = TF_AYAH_KEYS; body && strlen(body) > 65536 && strstr(body, "\"ayah_counts\":") && keep > 0;) {
      const size_t over = strlen(body) - 65536;
      keep -= (int)(over / 8) + 1; /* a key and its count take at least 8 bytes ("1:1":1,) */
      if (keep < 0) keep = 0;
      free(body);
      t_ayah_keep = keep;
      body = day_body(c, day, d, rid);
    }
    t_ayah_keep = TF_AYAH_KEYS;
    t_facts = NULL;
    ok = !body || (rp && !tf_write_file(rp, body, strlen(body)));
    free(body);
  }
  free(d);
  if (ok && rp && tf_file_exists(rp)) mark_from_report(c, rp);
  if (ok) remove_named(c, sealing);
  free(rp);
}
static void hosts_seal_recover(TfClient *c, const char *day);
static void drop_day(const TfClient *c, const char *day);
/* 37.4: the day's pending counts make an idle delta (on the heap: a Day is large, and seal's callers hold one) */
static int day_file_idle(const TfClient *c, const char *day) {
  Day *d = (Day *)malloc(sizeof *d);
  if (!d) return 0;
  day_load(c, day, d);
  const int idle = day_idle(d);
  free(d);
  return idle;
}
/* 4.1.0 (ANALYTICS_40.md 22.7.2 item 1, 17.6): a take id stays counted for its day across the day's deltas. The pending
 * counts a seal takes keep the ids they counted; the ids go on in a day file of their own (no count in it), which a seal
 * leaves as it is until the day is over 8 days old (tf__client_take_counted looks back 8 days). Before 4.1.0 a seal took
 * the ids with the counts, and a take finished again after it (the journal's recovery) counted again. */
static int day_file_ids_only(const TfClient *c, const char *day, int *n_ids) {
  Day *d = (Day *)malloc(sizeof *d);
  if (!d) return 0;
  day_load(c, day, d);
  const int only = day_empty(d);
  if (n_ids) *n_ids = d->n_ids;
  free(d);
  return only;
}
static void carry_ids(TfClient *c, const char *day, const char *sealing) {
  Day *d = (Day *)malloc(sizeof *d), *k = (Day *)calloc(1, sizeof *k);
  if (d && k) {
    day_load_file(c, sealing, d);
    memcpy(k->ids, d->ids, sizeof d->ids);
    k->n_ids = d->n_ids;
    if (k->n_ids) day_save(c, day, k);
  }
  free(k);
  free(d);
}
/* one day's pending counts into a sealed delta (under the telemetry lock); 1 when one was sealed */
static int seal_day(TfClient *c, const char *day, const char *today) {
  hosts_seal_recover(c, day);
  /* 37.4: an idle delta waits (today), or is dropped (a day that ended) */
  if (day_file_idle(c, day)) {
    if (strcmp(day, today)) drop_day(c, day);
    return 0;
  }
  /* 4.1.0: a day file that holds only the ids it counted has nothing to send; it goes once it is over 8 days old */
  int n_ids = 0;
  if (day_file_ids_only(c, day, &n_ids)) {
    char old[11];
    day_utc(old, -8LL * 86400);
    if (!n_ids || strcmp(day, old) < 0) drop_day(c, day);
    return 0;
  }
  uint8_t r[16];
  char rid[33], from[64], to[96];
  tf_random_bytes(r, sizeof r);
  tf_hex_encode(r, 16, rid);
  snprintf(from, sizeof from, "telemetry-%s.json", day);
  snprintf(to, sizeof to, "sealing-%s-%010lld-%s.json", day, now_unix() % 10000000000LL, rid);
  char *pf = spath(c, from), *pt = spath(c, to);
  int moved = pf && pt && !rename(pf, pt);
  free(pf);
  free(pt);
  if (moved) {
    carry_ids(c, day, to);
    finish_seal(c, to);
  }
  return moved;
}
static void seal(TfClient *c, int include_today) {
  tf_mutex_lock(&c->tlock);
  char names[64][96], today[11];
  day_utc(today, 0);
  hosts_seal_recover(c, today);
  int n = list_prefixed(c, "sealing-", names, 64);
  for (int i = 0; i < n; ++i) finish_seal(c, names[i]);
  char days[64][11];
  n = list_days(c, days, 64);
  for (int i = 0; i < n; ++i) {
    if (!include_today && !strcmp(days[i], today)) continue;
    seal_day(c, days[i], today);
  }
  c->last_seal = now_unix();
  tf_mutex_unlock(&c->tlock);
}
/* tests (tf40_tests per_ayah): one day sealed now, as a send point seals it; its delta's body (NULL: nothing sealed),
 * the report file removed so nothing is sent */
char *tf__client_test_seal(TfClient *c, const char *day) {
  tf_mutex_lock(&c->tlock);
  char today[11], pat[64], names[64][96];
  day_utc(today, 0);
  char *body = NULL;
  if (seal_day(c, day, today)) {
    snprintf(pat, sizeof pat, "report-%s-", day);
    const int n = list_prefixed(c, pat, names, 64);
    for (int i = 0; i < n; ++i) {
      char *p = spath(c, names[i]), *t = NULL;
      size_t tn = 0;
      if (p && !body && !tf_read_file(p, &t, &tn)) body = t;
      else free(t);
      if (p) remove(p);
      free(p);
    }
  }
  tf_mutex_unlock(&c->tlock);
  return body;
}
/* 4.0.5 (34.9.2, 34.9.3 item 2): the hosts-only seal is three writes: the pending counts with the seal's id (its intent),
 * the sealed body, the pending counts without their hosts. A process that ended between them is put right here: a body
 * written means its hosts leave the pending counts; none means they stay (never counted twice, at worst never) */
static void hosts_seal_recover(TfClient *c, const char *day) {
  Day *d = (Day *)malloc(sizeof *d); /* on the heap: its callers hold a Day */
  if (!d) return;
  day_load(c, day, d);
  if (!d->hs_rid[0]) {
    free(d);
    return;
  }
  char pat[64];
  snprintf(pat, sizeof pat, "report-%s-", day);
  char names[64][96];
  const int n = list_prefixed(c, pat, names, 64);
  int found = 0;
  for (int i = 0; i < n && !found; ++i) found = strstr(names[i], d->hs_rid) != NULL;
  if (found) d->n_hs = 0;
  d->hs_rid[0] = 0;
  day_save(c, day, d);
  free(d);
}
static int send_reports(TfClient *c);
void tf__client_download_end(TfClient *c, int ok) {
  if (!c || !c->key) return;
  int sealed = 0;
  if (tf__client_telemetry_on(c) && tf__telemetry_hosts && tf__telemetry_hosts49) {
    seal(c, 0); /* 34.9.3 item 4: a day that ended is sealed with its last delta, and goes out with this one, oldest first */
    tf_mutex_lock(&c->tlock);
    char day[11];
    day_utc(day, 0);
    hosts_seal_recover(c, day);
    Day *d = (Day *)malloc(sizeof *d), *hd = (Day *)calloc(1, sizeof *hd); /* on the heap: a Day is large */
    if (d) day_load(c, day, d);
    HostsDay h;
    hday_load(c, day, &h);
    /* nothing counted since the last seal: nothing sealed or sent, and the day's limit not used (34.9.2 item 4); past the
     * day's DL_SENDS sends, the counts wait for the next ordinary send point (34.9.3 item 5) */
    if (d && hd && d->n_hs && h.dl_sends < tf__dl_sends_max) {
      memcpy(hd->hs, d->hs, sizeof d->hs);
      hd->n_hs = d->n_hs;
      uint8_t r[16];
      char rid[33];
      tf_random_bytes(r, sizeof r);
      tf_hex_encode(r, 16, rid);
      snprintf(d->hs_rid, sizeof d->hs_rid, "%s", rid);
      day_save(c, day, d); /* the intent */
      h.dl_sends++;
      hday_save(c, &h);
      hday_mark(c, day, hd);
      char *body = day_body(c, day, hd, rid);
      char name[96];
      snprintf(name, sizeof name, "report-%s-%010lld-%s.json", day, now_unix() % 10000000000LL, rid);
      char *rp = spath(c, name);
      const int wrote = body && rp && !tf_write_file(rp, body, strlen(body));
      free(body);
      free(rp);
      if (wrote) d->n_hs = 0; /* the hosts are in the body now */
      d->hs_rid[0] = 0;
      day_save(c, day, d);
      sealed = wrote;
    }
    free(hd);
    free(d);
    tf_mutex_unlock(&c->tlock);
  }
  /* sent at once with what waits, oldest first; then a failed download's error reports (34.9.2 item 5) */
  if (!sealed && ok) return;
  if (tf__client_no_timer) { /* tests: no timer thread, the send on this thread */
    if (sealed) send_reports(c);
    if (!ok) tf__rep_send(c);
    return;
  }
  /* the timer sends it (one not started yet does at its start: the launch is a send point); never the app's thread */
  tf_mutex_lock(&c->tm);
  c->t_send = 1;
  c->t_force = 1;
  if (!ok) c->t_send_after = now_unix() + 1; /* the call's error is raised (and its report made) just after this */
  tf_cond_signal(&c->tcv);
  tf_mutex_unlock(&c->tm);
}

/* Sends the sealed deltas, oldest first. 202 (a duplicate too) deletes; 400 and 413 drop (never retry a refused
 * body; 400 also queues the bad_request issue); 401 renews the token once (in call) and keeps; 429, 5xx, 503 and
 * the network keep it, same bytes, and end the pass. Deltas older than 7 days are deleted unsent; the kill switch
 * (flags.analytics false) drops the whole queue. Returns the deltas accepted. */
static int send_reports(TfClient *c) {
  tf_mutex_lock(&c->send_lock);
  char names[256][96], oldest[11];
  const int n = list_prefixed(c, "report-", names, 256);
  day_utc(oldest, -7 * 86400);
  const int on = tf__client_telemetry_on(c);
  int sent = 0, kept = 0;
  for (int i = 0; i < n; ++i) {
    if (!on || strncmp(names[i] + 7, oldest, 10) < 0) {
      /* 24.1: a delta kept 7 days without being accepted is a dropped report (the switch off is not) */
      if (on) tf__rep_silent("events", "expired", 0, NULL, NULL);
      remove_named(c, names[i]);
      continue;
    }
    char *p = spath(c, names[i]), *body = NULL;
    size_t bn;
    const int rd = p ? tf_read_file(p, &body, &bn) : -1;
    free(p);
    if (rd) continue;
    Call k = {"POST", "/v1/events", body, 1, NULL};
    TfHttpResponse r;
    const int rc = call(c, &k, &r);
    free(body);
    if (rc) {
      kept = 1;
      break;
    }
    const int st = r.status;
    char ecode[33];
    tf__rep_answer_reason(st, r.body, r.body_n, ecode);
    tf_http_response_free(&r);
    if (st == 202) {
      remove_named(c, names[i]);
      sent++;
    } else if (st == 400 || st == 413) {
      remove_named(c, names[i]);
      tf__rep_silent("events", "http", st, NULL, ecode); /* 24.1: a telemetry report refused for good */
      if (st == 400) tf__client_report_issue(c, "other", "bad_request:events", NULL);
    } else {
      kept = 1;
      break;
    }
  }
  if (!on) {
    char days[64][11];
    const int nd = list_days(c, days, 64);
    for (int i = 0; i < nd; ++i) drop_day(c, days[i]);
  }
  /* the timer's backoff: 1 min, then 10 min (explicit send points ignore it) */
  c->fails = kept ? c->fails + 1 : 0;
  c->next_try = kept ? now_unix() + (c->fails <= 1 ? 60 : 600) : 0;
  tf_mutex_unlock(&c->send_lock);
  return sent;
}

/* tests (API_40.md 37.7 sends): seal what is counted, and hand back the sealed deltas, oldest first, taking them off the disk */
char *tf__client_take_reports(TfClient *c) {
  TfBuf b;
  tf_buf_init(&b);
  tf_buf_puts(&b, "[");
  if (c) {
    if (tf__client_telemetry_on(c)) {
      seal(c, 1);
    } else {
      char days[64][11];
      const int nd = list_days(c, days, 64);
      for (int i = 0; i < nd; ++i) drop_day(c, days[i]);
    }
    tf_mutex_lock(&c->send_lock);
    static char names[256][96];
    const int n = list_prefixed(c, "report-", names, 256);
    for (int i = 0; i < n; ++i) {
      char *p = spath(c, names[i]), *body = NULL;
      size_t bn = 0;
      if (p && !tf_read_file(p, &body, &bn)) {
        if (b.n > 1) tf_buf_puts(&b, ",");
        tf_buf_put(&b, body, bn);
      }
      free(body);
      free(p);
      remove_named(c, names[i]);
    }
    tf_mutex_unlock(&c->send_lock);
  }
  tf_buf_puts(&b, "]");
  return tf_buf_take(&b);
}

int tf__client_flush(TfClient *c, int include_today) {
  tf__clear_error();
  if (!c) return tf__fail(TF_ERR_INVALID_ARGUMENT, "no client");
  if (tf__client_telemetry_on(c)) seal(c, include_today);
  const int sent = send_reports(c);
  /* queued issues */
  char *ip = spath(c, "issues.json"), *text = NULL;
  size_t tn;
  if (ip && !tf_read_file(ip, &text, &tn)) {
    TfJson *q = tf_json_parse(text, tn, NULL);
    const TfJson *items = tf_json_get(q, "queue");
    TfBuf keep;
    tf_buf_init(&keep);
    int kept = 0;
    const int issues_on = tf__client_flag(c, "issues", 1);
    for (int i = 0; items && i < items->n; ++i) {
      TfBuf one;
      tf_buf_init(&one);
      tf_json_write(&one, &items->kids[i]);
      int ok = !issues_on;
      if (issues_on) {
        Call k = {"POST", "/v1/issues", one.p, 1, NULL};
        TfHttpResponse r;
        if (!call(c, &k, &r)) {
          ok = r.status == 202 || r.status == 400;
          tf_http_response_free(&r);
        }
      }
      if (!ok) {
        tf_buf_printf(&keep, "%s%s", kept ? "," : "", one.p);
        kept++;
      }
      tf_buf_free(&one);
    }
    const TfJson *sent_sigs = tf_json_get(q, "sent");
    TfBuf out;
    tf_buf_init(&out);
    tf_buf_printf(&out, "{\"queue\":[%s],\"sent\":", keep.p ? keep.p : "");
    tf_json_write(&out, sent_sigs);
    tf_buf_puts(&out, "}");
    tf_write_file(ip, out.p, out.n);
    tf_buf_free(&out);
    tf_buf_free(&keep);
    tf_json_free(q);
    free(text);
  }
  free(ip);
  tf__rep_send(c); /* 24.6: after the telemetry, the error reports */
  return sent;
}

/* ------------------------------------------------------------------ issues (no free text; deduped per day) */
static int report_issue(TfClient *c, const char *kind, const char *code, const char *revision);
int tf__client_report_issue(TfClient *c, const char *kind, const char *code, const char *message) {
  (void)message; /* the SDK never sends free text */
  return report_issue(c, kind, code, NULL);
}
/* 4.1.0 (UPDATE_41.md 44.4): an issue with the model's `revision` (a failed trial's: the new build's version) */
int tf__client_report_issue_rev(TfClient *c, const char *kind, const char *code, const char *revision) {
  return report_issue(c, kind, code, revision && tf__is_model_version(revision) ? revision : NULL);
}
static int report_issue(TfClient *c, const char *kind, const char *code, const char *revision) {
  static const char *const kinds[] = {"engine_failed", "model_load", "checksum_mismatch", "signature_invalid", "update_failed",
                                      "fallback", "self_test_failed", "audio_input", "other"};
  if (!c || !kind || !code) return tf__fail(TF_ERR_INVALID_ARGUMENT, "kind and code are required");
  int ok = 0;
  for (int i = 0; i < NB(kinds); ++i) ok |= !strcmp(kind, kinds[i]);
  for (const char *p = code; *p; ++p)
    if (!((*p >= 'A' && *p <= 'Z') || (*p >= 'a' && *p <= 'z') || (*p >= '0' && *p <= '9') || strchr("_.:-", *p))) ok = 0;
  if (!ok || !*code || strlen(code) > 64) return tf__fail(TF_ERR_INVALID_ARGUMENT, "kind or code is not allowed");
  char day[11];
  day_utc(day, 0);
  char sig[160];
  snprintf(sig, sizeof sig, "%s|%s|%s", day, kind, code);
  char *ip = spath(c, "issues.json"), *text = NULL;
  size_t tn;
  TfJson *q = NULL;
  if (ip && !tf_read_file(ip, &text, &tn)) q = tf_json_parse(text, tn, NULL);
  free(text);
  const TfJson *sent = tf_json_get(q, "sent");
  for (int i = 0; sent && sent->type == TJ_ARR && i < sent->n; ++i)
    if (tf_json_str(&sent->kids[i]) && !strcmp(sent->kids[i].str, sig)) {
      tf_json_free(q);
      free(ip);
      return 0; /* one report per signature per day */
    }
  TfBuf b;
  tf_buf_init(&b);
  tf_buf_puts(&b, "{\"queue\":[");
  const TfJson *queue = tf_json_get(q, "queue");
  for (int i = 0; queue && i < queue->n && i < 32; ++i) {
    tf_json_write(&b, &queue->kids[i]);
    tf_buf_puts(&b, ",");
  }
  tf_buf_printf(&b, "{\"day\":\"%s\",\"platform\":", day);
  tf_buf_json_str(&b, c->platform);
  tf_buf_printf(&b, ",\"sdk_version\":\"%s\",\"app_version\":", TF_SDK_VERSION);
  tf_buf_json_str(&b, c->app_version);
  tf_buf_printf(&b, ",\"os_version\":\"%d\",\"device_class\":\"x86_64\",\"backend\":\"exact\"", os_major());
  if (revision) tf_buf_printf(&b, ",\"revision\":\"%s\"", revision);
  tf_buf_puts(&b, ",\"kind\":");
  tf_buf_json_str(&b, kind);
  tf_buf_puts(&b, ",\"code\":");
  tf_buf_json_str(&b, code);
  tf_buf_puts(&b, "}],\"sent\":[");
  int k = 0;
  for (int i = 0; sent && sent->type == TJ_ARR && i < sent->n; ++i) {
    const char *s = tf_json_str(&sent->kids[i]);
    if (s && !strncmp(s, day, 10)) {
      tf_buf_printf(&b, "%s", k++ ? "," : "");
      tf_buf_json_str(&b, s);
    }
  }
  tf_buf_printf(&b, "%s", k ? "," : "");
  tf_buf_json_str(&b, sig);
  tf_buf_puts(&b, "]}");
  if (ip) tf_write_file(ip, b.p, b.n);
  tf_buf_free(&b);
  tf_json_free(q);
  free(ip);
  return 0;
}

/* ------------------------------------------------------------------ send points and the timer */
/* seal everything counted, send every sealed delta */
static int telemetry_send_point(TfClient *c) {
  seal(c, 1);
  const int sent = send_reports(c);
  tf__rep_send(c); /* 24.6: every telemetry send point sends the error reports after the telemetry */
  return sent;
}

int tf__client_background(TfClient *c) {
  tf__clear_error();
  if (!c) return tf__fail(TF_ERR_INVALID_ARGUMENT, "no client");
  /* 2.0.3: the shared recording does not wait for another take while the app is in the background */
  tf__share_background(c);
  tf__rep_foreground(0); /* no 30 s send while in the background (24.6) */
  if (!tf__client_telemetry_on(c)) {
    send_reports(c); /* drops the queue */
    tf__rep_send(c);
    return 0;
  }
  return telemetry_send_point(c);
}

/* The client's timer (started by tf__client_launch): every 15 minutes while the client is open it seals and sends a
 * delta (and registers once the UTC day changed); a seal by tf__client_session_finished wakes it to send. Failed
 * sends wait 1, then 10 minutes. */
static void timer_thread(void *arg) {
  TfClient *c = (TfClient *)arg;
  tf_mutex_lock(&c->tm);
  while (!c->t_quit) {
    const long long now = now_unix(), due = c->last_seal + TF_DELTA_S;
    if (c->t_send && now < due && now < c->t_send_after) {
      tf_cond_wait_ms(&c->tcv, &c->tm, 250);
      continue;
    }
    if (c->t_send || now >= due) {
      const int force = c->t_force;
      c->t_send = 0;
      c->t_force = 0;
      c->t_send_after = 0;
      tf_mutex_unlock(&c->tm);
      if (tf__client_telemetry_on(c)) {
        if (now >= due) seal(c, 1);
        if (force || !c->next_try || now_unix() >= c->next_try) send_reports(c);
      } else {
        c->last_seal = now;
      }
      tf__rep_send(c); /* 24.6: the error reports after the telemetry */
      char today[11];
      day_utc(today, 0);
      if (strcmp(c->register_day, today) && c->key) tf__client_register(c);
      tf_mutex_lock(&c->tm);
      continue;
    }
    /* SDK 4.0: the Core's tick (lease clock, the day's audio, the recited journal) and the lease's refresh when due */
    if (now >= c->next_tick) {
      tf_mutex_unlock(&c->tm);
      tf__store_tick(c);
      tf__recited_due(c); /* 4.1.0: a take's ayah search that waited 30 s for the app's report */
      if (tf__store_update_due(c)) tf__client_update_kick(c); /* 4.1.0 (44.2, 44.3): the update's work, on its own thread */
      c->next_tick = now_unix() + TF_CORE_TICK_S;
      tf_mutex_lock(&c->tm);
      continue;
    }
    /* 24.6: 30 s after an occurrence that made a new report (tf_report.c wakes this thread when it sets the time) */
    const long long rdue = tf__rep_due();
    if (rdue && now >= rdue) {
      tf_mutex_unlock(&c->tm);
      tf__rep_send(c);
      tf_mutex_lock(&c->tm);
      continue;
    }
    long long ms = (due - now) * 1000;
    if (rdue && (rdue - now) * 1000 < ms) ms = (rdue - now) * 1000;
    if (ms < 1000) ms = 1000;
    if (ms > TF_CORE_TICK_S * 1000LL) ms = TF_CORE_TICK_S * 1000LL;
    tf_cond_wait_ms(&c->tcv, &c->tm, (long)ms);
  }
  tf_mutex_unlock(&c->tm);
}
int tf__client_no_timer; /* tests: no timer thread (the replayed exchanges run on one thread) */
int tf__client_test_kill; /* tests: tf__client_close as a process that ended (no send point) */
void tf__client_timer_start(TfClient *c) {
  if (tf__client_no_timer) return;
  tf_mutex_lock(&c->tm);
  if (!c->t_on && !tf_thread_start(&c->tth, timer_thread, c)) c->t_on = 1;
  tf_mutex_unlock(&c->tm);
}
static void timer_stop(TfClient *c) {
  tf_mutex_lock(&c->tm);
  const int on = c->t_on;
  c->t_quit = 1;
  tf_cond_signal(&c->tcv);
  tf_mutex_unlock(&c->tm);
  if (on) tf_thread_join(c->tth);
  c->t_on = 0;
}

/* ------------------------------------------------------------------ launch */
int tf__client_launch(TfClient *c) {
  if (!c) return tf__fail(TF_ERR_INVALID_ARGUMENT, "no client");
  int rc = 0;
  if (tf__client_register(c)) rc = tf__error_code();
  if (tf__client_refresh_config(c) && !rc) rc = tf__error_code();
  tf__client_check_latest(c); /* the config in force (a stored one when the refresh failed) */
  /* launch is a send point: this launch and what earlier runs left */
  tf__client_flush(c, 1);
  tf__client_timer_start(c);
  /* shared sessions a previous run left (crash, restart, offline) go up in the background */
  if (tf__client_sharing_state(c)) tf__sharing_outbox_resume(c);
  return rc;
}
