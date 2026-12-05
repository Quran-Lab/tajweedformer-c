/* HTTP for the platform client and the model downloader: WinHTTP on Windows, libcurl elsewhere.
 * One synchronous request at a time per call; TLS is the system's (Schannel / libcurl's).
 *
 * NO request follows a redirect (SPEC 15.4, 3.1.3): the key, the app token, a recording's id and, on a PUT or a
 * 307, the body would go with it to the place the redirect names. Both transports are told so for every
 * request, here and nowhere else; a 3xx answer is the response. Quran Lab's hosts answer none.
 *
 * A model request (3.1.3) differs from the client's other calls in three ways, each asked for by the request:
 * - stall_ms: it ends when NO BYTE of the answer arrives for that long, and has no limit on its whole time, so a
 *   slow link that keeps delivering is never cut. What measures it is said at each transport below.
 * - conn: it goes on a connection that is kept for the whole download (TfHttpConn).
 * - on that connection HTTP/2 is asked for (WinHTTP: HTTP/3 too), and the answer says which protocol it came on.
 *
 * 4.0.5 (plan A2): an API request goes on its Client's pool (TfHttpPool): the connection of an earlier request to the
 * same host is used again, with HTTP/2 asked for, as the download's kept connection is. Until 4.0.5 each API request
 * opened its own session (WinHTTP, on HTTP/1.1) or curl handle and closed it, so every call paid a name lookup, TCP
 * and TLS: about three round trips where one does. Each answer also says whether its request opened a connection, how
 * long that took and how long the whole request took (API_40.md 37.3). */
#ifndef _CRT_SECURE_NO_WARNINGS
#define _CRT_SECURE_NO_WARNINGS
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "tf_internal.h"

int tf__http_opened;
static TfHttpTransport g_transport;
static void *g_transport_user;
const char *tf__http_proxy;
void tf_http_set_transport(TfHttpTransport t, void *user) {
  g_transport = t;
  g_transport_user = user;
}

void tf_http_response_free(TfHttpResponse *r) {
  if (!r) return;
  free(r->body);
  memset(r, 0, sizeof *r);
}

/* Why the last request of this thread got no answer it could take, for the error reports (24.2: the transport's
 * error name and its code as text, never its message): no connection, a timeout or stall, a cancel, or an answer
 * that was not the one asked for. A test's transport leaves it at "no connection". */
static _Thread_local int t_fail_kind;
static _Thread_local long t_fail_code_n; /* 4.0.5: the transport's code as a number (34.9.1's classes) */
static _Thread_local char t_fail_name[48], t_fail_code[16];
void tf__http_note(int kind, const char *name, long code) {
  t_fail_kind = kind;
  t_fail_code_n = code;
  snprintf(t_fail_name, sizeof t_fail_name, "%s", name ? name : "");
  if (code) snprintf(t_fail_code, sizeof t_fail_code, "%ld", code);
  else t_fail_code[0] = 0;
}
int tf__http_failure(const char **name, const char **code) {
  if (name) *name = t_fail_name[0] ? t_fail_name : NULL;
  if (code) *code = t_fail_code[0] ? t_fail_code : NULL;
  return t_fail_kind;
}
#ifndef _WIN32
#include <curl/curl.h>
/* libcurl's name of a failure (the enum's own name; curl_easy_strerror is a message and is never reported) */
static const char *curl_name(CURLcode cc) {
#define CN(x) \
  case x: return #x;
  switch (cc) {
    CN(CURLE_COULDNT_RESOLVE_PROXY) CN(CURLE_COULDNT_RESOLVE_HOST) CN(CURLE_COULDNT_CONNECT) CN(CURLE_OPERATION_TIMEDOUT)
    CN(CURLE_SSL_CONNECT_ERROR) CN(CURLE_GOT_NOTHING) CN(CURLE_SEND_ERROR) CN(CURLE_RECV_ERROR) CN(CURLE_PEER_FAILED_VERIFICATION)
    CN(CURLE_PARTIAL_FILE) CN(CURLE_WRITE_ERROR) CN(CURLE_ABORTED_BY_CALLBACK) CN(CURLE_HTTP2) CN(CURLE_HTTP2_STREAM)
  default: return "CURLcode";
  }
#undef CN
}
#endif

/* header lines we keep */
static void keep_header(TfHttpResponse *r, const char *line, size_t n) {
  const char *c = memchr(line, ':', n);
  if (!c) return;
  size_t kn = (size_t)(c - line);
  const char *v = c + 1;
  while (v < line + n && (*v == ' ' || *v == '\t')) v++;
  size_t vn = (size_t)(line + n - v);
  while (vn && (v[vn - 1] == '\r' || v[vn - 1] == '\n' || v[vn - 1] == ' ')) vn--;
#define HN(name) (kn == strlen(name) && !_tf_strnicmp(line, name, kn))
  if (HN("x-qlab-signature") && vn < sizeof r->signature) {
    memcpy(r->signature, v, vn);
    r->signature[vn] = 0;
  } else if (HN("x-qlab-key-id") && vn < sizeof r->key_id) {
    memcpy(r->key_id, v, vn);
    r->key_id[vn] = 0;
  } else if (HN("etag") && vn < sizeof r->etag) {
    memcpy(r->etag, v, vn);
    r->etag[vn] = 0;
  } else if (HN("content-length")) {
    r->content_length = atoll(v);
  } else if (HN("retry-after") && vn && vn < 8 && v[0] >= '0' && v[0] <= '9') {
    /* the delay form only (the lease route's 503 lease_unavailable sends 30), read as 1 to 21600 s (18.4.7); an
     * HTTP date is not read */
    const long s = atol(v);
    r->retry_after = s < 1 ? 1 : s > 21600 ? 21600 : (int)s;
  } else if (HN("content-range") && vn > 6 && !_tf_strnicmp(v, "bytes ", 6)) {
    /* bytes S-E/T (a 416 has a star in the place of S-E): the first byte of the body in the file, and the
     * file's size */
    const char *sl = memchr(v, '/', vn), *dash = memchr(v, '-', vn);
    r->range_start = v[6] >= '0' && v[6] <= '9' ? atoll(v + 6) : -1;
    r->range_end = dash && (!sl || dash < sl) && dash + 1 < v + vn && dash[1] >= '0' && dash[1] <= '9' ? atoll(dash + 1) : -1;
    r->range_total = sl && sl + 1 < v + vn && sl[1] >= '0' && sl[1] <= '9' ? atoll(sl + 1) : -1;
  }
#undef HN
}

int _tf_strnicmp(const char *a, const char *b, size_t n) {
  for (size_t i = 0; i < n; ++i) {
    int x = (unsigned char)a[i], y = (unsigned char)b[i];
    if (x >= 'A' && x <= 'Z') x += 32;
    if (y >= 'A' && y <= 'Z') y += 32;
    if (x != y) return x - y;
    if (!x) return 0;
  }
  return 0;
}

/* The file of a download once the status is known: a 206 to our Range continues the file; a 200 is the whole
 * file. A 200 to a request without a Range starts the file. A 200 to a request WITH a Range (the server did not
 * honour it) goes to download_whole when the request names one, so that the bytes already in the file stay
 * until the caller has seen that all of the whole file came. Any other status leaves the files alone (its body
 * goes to the response). 0 when no file is to be written, 1 when *f is open, -1 when it cannot be opened. */
static int open_download(const TfHttpRequest *q, int status, FILE **f) {
  *f = NULL;
  if (!q->download_file || (status != 200 && status != 206)) return 0;
  if (status == 200 && (q->range_from > 0 || q->range_to > 0) && q->download_whole) {
    *f = fopen(q->download_whole, "wb");
  } else if (status == 206 && (q->range_from > 0 || q->range_to > 0)) {
    /* 4.0.5: written in place from the range's first byte (before 4.0.5 appended: the same while the file ended there).
     * Another request of the file (SPLIT_40.md) may have written past it, and those bytes stay */
    *f = fopen(q->download_file, "r+b");
    if (!*f) *f = fopen(q->download_file, "w+b");
#ifdef _WIN32
    if (*f && _fseeki64(*f, q->range_from, SEEK_SET)) {
#else
    if (*f && fseeko(*f, (off_t)q->range_from, SEEK_SET)) {
#endif
      fclose(*f);
      *f = NULL;
    }
  } else {
    *f = fopen(q->download_file, "wb");
  }
  return *f ? 1 : -1;
}
/* how many bytes of body the file of a download may take, -1 for no limit (download_size) */
static long long download_cap(const TfHttpRequest *q, int status) {
  if (!q->download_file || q->download_size <= 0 || (status != 200 && status != 206)) return -1;
  if (status == 206) return (q->range_to > 0 ? q->range_to : q->download_size) - q->range_from;
  return q->download_size;
}
/* 4.0.5 (SPLIT_40.md 35.6): of `got` bytes that would be written at the file's byte `at`, how many may be (the rest is past
 * the request's stop); -1 when the request has no stop */
static long long stop_room(const TfHttpRequest *q, long long at, long long got) {
  if (!q->stop_at) return -1;
  const long long stop = *q->stop_at;
  if (stop < 0) return -1;
  return stop <= at ? 0 : stop - at < got ? stop - at : got;
}

/* resolving and sending a model request: 30 s each (the stall limit is about the answer) */
#define TF_HTTP_STEP_MS 30000
/* ENDPOINTS_40.md 28.3 item 6 (SDK 4.0.1): a host has 5 s to connect, on every request; then the next host is asked */
#define TF_HTTP_CONNECT_MS TF_EP_CONNECT_MS

#ifdef _WIN32
#include <windows.h>
#include <wchar.h>
#include <winhttp.h>

/* Windows 10 1607 and later; headers older than that (and some MinGW ones) do not name them */
#ifndef WINHTTP_OPTION_ENABLE_HTTP_PROTOCOL
#define WINHTTP_OPTION_ENABLE_HTTP_PROTOCOL 133
#endif
#ifndef WINHTTP_OPTION_HTTP_PROTOCOL_USED
#define WINHTTP_OPTION_HTTP_PROTOCOL_USED 134
#endif
#ifndef WINHTTP_PROTOCOL_FLAG_HTTP2
#define WINHTTP_PROTOCOL_FLAG_HTTP2 0x1
#endif
#ifndef WINHTTP_PROTOCOL_FLAG_HTTP3
#define WINHTTP_PROTOCOL_FLAG_HTTP3 0x2
#endif
#ifndef WINHTTP_OPTION_REDIRECT_POLICY
#define WINHTTP_OPTION_REDIRECT_POLICY 88
#endif
#ifndef WINHTTP_OPTION_REDIRECT_POLICY_NEVER
#define WINHTTP_OPTION_REDIRECT_POLICY_NEVER 0
#endif

struct TfHttpConn {
  HINTERNET ses, con;
  wchar_t host[256];
  INTERNET_PORT port;
};
TfHttpConn *tf__http_conn_open(void) { return (TfHttpConn *)calloc(1, sizeof(TfHttpConn)); }
void tf__http_conn_close(TfHttpConn *k) {
  if (!k) return;
  if (k->con) WinHttpCloseHandle(k->con);
  if (k->ses) WinHttpCloseHandle(k->ses);
  free(k);
}

/* 4.0.5: the API's pool on WinHTTP. One session for the Client, made at its first request with HTTP/2 (and HTTP/3) asked
 * for; WinHTTP keeps the connections of a session and puts a request on an idle one to the same server. A connection
 * handle per host is kept beside it (a host name and port; WinHttpConnect opens nothing on the network). Requests of
 * several threads go on the same session at once: WinHTTP is made for that. */
#define TF_POOL_HOSTS 8
struct TfHttpPool {
  SRWLOCK lock;
  HINTERNET ses;
  char proxy[160]; /* the test proxy the session was made with ("" for the system's) */
  struct {
    wchar_t host[256];
    INTERNET_PORT port;
    HINTERNET con;
  } h[TF_POOL_HOSTS];
  int n;
};
TfHttpPool *tf__http_pool_new(void) {
  TfHttpPool *p = (TfHttpPool *)calloc(1, sizeof *p);
  if (p) InitializeSRWLock(&p->lock);
  return p;
}
void tf__http_pool_free(TfHttpPool *p) {
  if (!p) return;
  for (int i = 0; i < p->n; ++i)
    if (p->h[i].con) WinHttpCloseHandle(p->h[i].con);
  if (p->ses) WinHttpCloseHandle(p->ses);
  free(p);
}
/* 37.3, the WinHTTP row: a request that reports CONNECTING_TO_SERVER opened a connection (its time from RESOLVING_NAME,
 * or from CONNECTING_TO_SERVER without a lookup, to SENDING_REQUEST); one that reports SENDING_REQUEST alone went on a
 * connection already open; one that reports neither says nothing (some systems give no callbacks) */
typedef struct {
  double resolving, connecting, sending;
} ConnNote;
static void CALLBACK conn_callback(HINTERNET h, DWORD_PTR ctx, DWORD status, LPVOID info, DWORD n) {
  (void)h, (void)info, (void)n;
  ConnNote *c = (ConnNote *)ctx;
  if (!c) return;
  const double now = tf__now_s();
  if (status == WINHTTP_CALLBACK_STATUS_RESOLVING_NAME && c->resolving <= 0) c->resolving = now;
  else if (status == WINHTTP_CALLBACK_STATUS_CONNECTING_TO_SERVER && c->connecting <= 0) c->connecting = now;
  else if (status == WINHTTP_CALLBACK_STATUS_SENDING_REQUEST && c->sending <= 0) c->sending = now;
}

static wchar_t *widen(const char *s) {
  const int n = MultiByteToWideChar(CP_UTF8, 0, s, -1, NULL, 0);
  wchar_t *w = (wchar_t *)malloc(sizeof(wchar_t) * (size_t)(n > 0 ? n : 1));
  if (w) MultiByteToWideChar(CP_UTF8, 0, s, -1, w, n > 0 ? n : 1);
  return w;
}

/* A session. `newer`: HTTP/2 and HTTP/3 are asked for (the session of a kept connection). HTTP/3 is a flag of
 * Windows 11 and Server 2022; where the system refuses the pair, HTTP/2 alone is asked for, and where it refuses
 * that too (before Windows 10 1607) the session stays on HTTP/1.1. None of the three is an error. */
static HINTERNET open_session(int newer) {
  HINTERNET ses;
  if (tf__http_proxy && *tf__http_proxy) {
    /* a test program's proxy (tf__http_proxy): every request through it, https by CONNECT, nothing bypasses it */
    wchar_t px[160];
    if (!MultiByteToWideChar(CP_UTF8, 0, tf__http_proxy, -1, px, (int)(sizeof px / sizeof px[0]))) return NULL;
    ses = WinHttpOpen(L"TajweedFormer-native/" TF_SDK_VERSION, WINHTTP_ACCESS_TYPE_NAMED_PROXY, px, WINHTTP_NO_PROXY_BYPASS, 0);
  } else {
    ses = WinHttpOpen(L"TajweedFormer-native/" TF_SDK_VERSION, WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, WINHTTP_NO_PROXY_NAME,
                      WINHTTP_NO_PROXY_BYPASS, 0);
  }
  if (ses) tf__http_opened++;
  if (ses && newer) {
    /* HTTP/3 is QUIC over UDP, which no CONNECT proxy carries: with a test proxy, HTTP/2 at most */
    DWORD flags = tf__http_proxy && *tf__http_proxy ? WINHTTP_PROTOCOL_FLAG_HTTP2 : WINHTTP_PROTOCOL_FLAG_HTTP2 | WINHTTP_PROTOCOL_FLAG_HTTP3;
    if (!WinHttpSetOption(ses, WINHTTP_OPTION_ENABLE_HTTP_PROTOCOL, &flags, sizeof flags)) {
      flags = WINHTTP_PROTOCOL_FLAG_HTTP2;
      WinHttpSetOption(ses, WINHTTP_OPTION_ENABLE_HTTP_PROTOCOL, &flags, sizeof flags);
    }
  }
  return ses;
}

/* requests that can be cancelled from another thread: WinHttpCloseHandle on a handle a synchronous call is using
 * makes that call fail at once (the documented way to cancel); the slot says who closes it. Only the request's
 * handle is closed: the session and the connection of a kept connection stay for whoever opened them. */
typedef struct {
  HINTERNET h;
  volatile int *cancel; /* may be NULL: a slot for the headers' bound alone */
  volatile int *cancel2; /* 4.0.5: the request's own flag beside the call's */
  double head_by;       /* 4.0.1 (28.3 item 6): tf__now_s by which the headers must be in; 0 for none (or they are) */
  int head_late;        /* the watchdog closed the handle for it */
} CancelSlot;
static CancelSlot g_slots[32];
static SRWLOCK g_slot_lock = SRWLOCK_INIT;
static int g_watchdog; /* the watchdog thread runs (under the lock) */
/* The headers' bound: one thread looks at the slots every 100 ms and closes the handle of a request whose headers are
 * late, which makes its synchronous call fail at once, as a cancel does. It ends when no request has a bound, so a
 * library that is unloaded leaves no thread of its own running for long. */
static DWORD WINAPI watchdog(LPVOID p) {
  (void)p;
  int idle = 0;
  for (;;) {
    Sleep(100);
    const double now = tf__now_s();
    int pending = 0;
    AcquireSRWLockExclusive(&g_slot_lock);
    for (int i = 0; i < 32; ++i) {
      if (!g_slots[i].h || g_slots[i].head_by <= 0) continue;
      if (now >= g_slots[i].head_by) {
        WinHttpCloseHandle(g_slots[i].h);
        g_slots[i].h = NULL;
        g_slots[i].head_late = 1;
      } else {
        pending = 1;
      }
    }
    idle = pending ? 0 : idle + 1;
    if (idle >= 10) {
      g_watchdog = 0;
      ReleaseSRWLockExclusive(&g_slot_lock);
      return 0;
    }
    ReleaseSRWLockExclusive(&g_slot_lock);
  }
}
/* the request's slot: its index; -1 when it is cancelled already; -2 when every slot is taken (no cancel, no bound) */
static int slot_add(HINTERNET h, volatile int *cancel, volatile int *cancel2, double head_by) {
  int at = -2;
  AcquireSRWLockExclusive(&g_slot_lock);
  if ((cancel && *cancel) || (cancel2 && *cancel2)) {
    at = -1;
  } else {
    for (int i = 0; i < 32; ++i)
      if (!g_slots[i].h && !g_slots[i].head_late) {
        g_slots[i].h = h;
        g_slots[i].cancel = cancel;
        g_slots[i].cancel2 = cancel2;
        g_slots[i].head_by = head_by;
        at = i;
        break;
      }
  }
  if (at >= 0 && head_by > 0 && !g_watchdog) {
    HANDLE t = CreateThread(NULL, 0, watchdog, NULL, 0, NULL);
    if (t) {
      g_watchdog = 1;
      CloseHandle(t);
    }
  }
  ReleaseSRWLockExclusive(&g_slot_lock);
  return at;
}
/* the headers are in: the bound is met */
static void slot_head_done(int at) {
  if (at < 0) return;
  AcquireSRWLockExclusive(&g_slot_lock);
  g_slots[at].head_by = 0;
  ReleaseSRWLockExclusive(&g_slot_lock);
}
static int slot_head_late(int at) {
  if (at < 0) return 0;
  AcquireSRWLockExclusive(&g_slot_lock);
  const int late = g_slots[at].head_late;
  ReleaseSRWLockExclusive(&g_slot_lock);
  return late;
}
/* 1: the caller still owns the handle (close it); 0: the canceller or the watchdog closed it */
static int slot_remove(int at) {
  AcquireSRWLockExclusive(&g_slot_lock);
  const int mine = g_slots[at].h != NULL;
  g_slots[at].h = NULL;
  g_slots[at].cancel = NULL;
  g_slots[at].cancel2 = NULL;
  g_slots[at].head_by = 0;
  g_slots[at].head_late = 0;
  ReleaseSRWLockExclusive(&g_slot_lock);
  return mine;
}
void tf__http_cancel(volatile int *flag) {
  if (!flag) return;
  AcquireSRWLockExclusive(&g_slot_lock);
  *flag = 1;
  for (int i = 0; i < 32; ++i)
    if (g_slots[i].h && (g_slots[i].cancel == flag || g_slots[i].cancel2 == flag)) {
      WinHttpCloseHandle(g_slots[i].h);
      g_slots[i].h = NULL;
    }
  ReleaseSRWLockExclusive(&g_slot_lock);
}

/* the system's name of a WinHTTP error (24.2 error_name: a token, never its message) */
static const char *winhttp_name(DWORD e) {
  switch (e) {
  case ERROR_WINHTTP_TIMEOUT: return "ERROR_WINHTTP_TIMEOUT";
  case ERROR_WINHTTP_NAME_NOT_RESOLVED: return "ERROR_WINHTTP_NAME_NOT_RESOLVED";
  case ERROR_WINHTTP_OPERATION_CANCELLED: return "ERROR_WINHTTP_OPERATION_CANCELLED";
  case ERROR_WINHTTP_CANNOT_CONNECT: return "ERROR_WINHTTP_CANNOT_CONNECT";
  case ERROR_WINHTTP_CONNECTION_ERROR: return "ERROR_WINHTTP_CONNECTION_ERROR";
  case ERROR_WINHTTP_INVALID_SERVER_RESPONSE: return "ERROR_WINHTTP_INVALID_SERVER_RESPONSE";
  case ERROR_WINHTTP_SECURE_FAILURE: return "ERROR_WINHTTP_SECURE_FAILURE";
  default: return "WinHTTP";
  }
}
/* why a WinHTTP call failed, as the thread's error: a cancel, a stall, or the system's code */
static int fail_winhttp(const TfHttpRequest *q, const char *what) {
  const DWORD e = GetLastError();
  if ((q->cancel && *q->cancel) || (q->cancel2 && *q->cancel2)) {
    tf__http_note(TF__FAIL_CANCELLED, "ERROR_WINHTTP_OPERATION_CANCELLED", 0);
    return tf__fail(TF__ERR_NETWORK, "cancelled");
  }
  tf__http_note(e == ERROR_WINHTTP_TIMEOUT ? TF__FAIL_TIMEOUT : TF__FAIL_NETWORK, winhttp_name(e), (long)e);
  if (e == ERROR_WINHTTP_TIMEOUT && q->stall_ms > 0) return tf__fail(TF__ERR_NETWORK, "%s: no byte for %d ms", what, q->stall_ms);
  return tf__fail(TF__ERR_NETWORK, "%s (%lu)", what, e);
}

static int http_native(const TfHttpRequest *q, TfHttpResponse *r) {
  int rc = -1, slot = -1;
  TfHttpConn *k = q->conn;
  TfHttpPool *pool = k ? NULL : q->pool;
  ConnNote cn;
  memset(&cn, 0, sizeof cn);
  HINTERNET ses = NULL, con = NULL, req = NULL;
  wchar_t *wurl = widen(q->url), *wmethod = widen(q->method ? q->method : "GET");
  FILE *down = NULL;
  char *upbuf = NULL;
  URL_COMPONENTS uc;
  memset(&uc, 0, sizeof uc);
  uc.dwStructSize = sizeof uc;
  wchar_t host[256], path[4096];
  uc.lpszHostName = host;
  uc.dwHostNameLength = 256;
  uc.lpszUrlPath = path;
  uc.dwUrlPathLength = 4096;
  wchar_t extra[4096];
  uc.lpszExtraInfo = extra;
  uc.dwExtraInfoLength = 4096;
  if (!wurl || !wmethod || !WinHttpCrackUrl(wurl, 0, 0, &uc)) {
    tf__fail(TF_ERR_INVALID_ARGUMENT, "bad URL");
    goto done;
  }
  wchar_t full[8192];
  _snwprintf(full, 8192, L"%s%s", path, extra);
  full[8191] = 0;
  if (k) {
    /* the kept connection: its session and its connection handle are made by the first request and used by
     * every later one (a request to another host or port, which a download never makes, gets a new handle) */
    if (!k->ses) k->ses = open_session(1);
    if (k->con && (wcscmp(k->host, host) || k->port != uc.nPort)) {
      WinHttpCloseHandle(k->con);
      k->con = NULL;
    }
    if (k->ses && !k->con) {
      k->con = WinHttpConnect(k->ses, host, uc.nPort, 0);
      wcsncpy(k->host, host, 255);
      k->host[255] = 0;
      k->port = uc.nPort;
    }
    ses = k->ses;
    con = k->con;
  } else if (pool) {
    /* 4.0.5: the Client's session and its connection handle for this host, made by the first request to it */
    const char *px = tf__http_proxy && *tf__http_proxy ? tf__http_proxy : "";
    AcquireSRWLockExclusive(&pool->lock);
    if (pool->ses && strcmp(pool->proxy, px)) { /* a test changed its proxy: a session of its own for it */
      for (int i = 0; i < pool->n; ++i)
        if (pool->h[i].con) WinHttpCloseHandle(pool->h[i].con);
      WinHttpCloseHandle(pool->ses);
      pool->ses = NULL;
      pool->n = 0;
    }
    if (!pool->ses) {
      pool->ses = open_session(1);
      snprintf(pool->proxy, sizeof pool->proxy, "%s", px);
    }
    int at = -1;
    for (int i = 0; i < pool->n && at < 0; ++i)
      if (pool->h[i].port == uc.nPort && !wcscmp(pool->h[i].host, host)) at = i;
    if (at < 0 && pool->ses) {
      /* more hosts than the pool keeps (a config names at most 8 a role): the last one's handle is replaced */
      at = pool->n < TF_POOL_HOSTS ? pool->n++ : TF_POOL_HOSTS - 1;
      if (pool->h[at].con) WinHttpCloseHandle(pool->h[at].con);
      pool->h[at].con = WinHttpConnect(pool->ses, host, uc.nPort, 0);
      wcsncpy(pool->h[at].host, host, 255);
      pool->h[at].host[255] = 0;
      pool->h[at].port = uc.nPort;
    }
    ses = pool->ses;
    con = at >= 0 ? pool->h[at].con : NULL;
    ReleaseSRWLockExclusive(&pool->lock);
  } else {
    ses = open_session(0);
    con = ses ? WinHttpConnect(ses, host, uc.nPort, 0) : NULL;
  }
  if (!ses) {
    tf__fail(TF__ERR_NETWORK, "WinHttpOpen failed (%lu)", GetLastError());
    goto done;
  }
  req = con ? WinHttpOpenRequest(con, wmethod, full, NULL, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES,
                                 uc.nScheme == INTERNET_SCHEME_HTTPS ? WINHTTP_FLAG_SECURE : 0)
            : NULL;
  if (!req) {
    tf__fail(TF__ERR_NETWORK, "cannot open the request (%lu)", GetLastError());
    goto done;
  }
  {
    /* SPEC 15.4: WinHTTP follows a redirect by itself (every one but https to plain http) and sends the
     * request's own headers on with it, and its body on a PUT and on a 307. Told never to, it hands the 3xx
     * answer back. A request whose policy cannot be set is not sent. (Before 3.1.3 nothing set it.) */
    DWORD never = WINHTTP_OPTION_REDIRECT_POLICY_NEVER;
    if (!WinHttpSetOption(req, WINHTTP_OPTION_REDIRECT_POLICY, &never, sizeof never)) {
      tf__fail(TF__ERR_NETWORK, "cannot turn redirects off for the request (%lu)", GetLastError());
      goto done;
    }
  }
  if (q->stall_ms > 0) {
    /* The stall limit is WinHTTP's receive timeout. It is a limit on ONE wait for the answer: the wait for the
     * response headers (WinHttpReceiveResponse), and each wait for the next bytes of the body
     * (WinHttpQueryDataAvailable, WinHttpReadData). Every wait that returns bytes starts a new one, so it measures
     * the time without a byte, never the time of the transfer. Resolving, connecting and sending have their own
     * limit.
     * WinHTTP looks at its waits about every four seconds, so a stalled request ends up to four seconds after
     * the limit, never before it. Measured on Windows 11 with test/net_stand_in.py (TF_NET_PROBE_STALL_MS): limits
     * of 0.5, 1.5, 5 and 10 s ended a stalled request after 4, 4, 8 and 12 s. With 30 s that is 30 to 34 s. */
    WinHttpSetTimeouts(req, TF_HTTP_STEP_MS, TF_HTTP_CONNECT_MS, TF_HTTP_STEP_MS, q->stall_ms);
  } else {
    const int to = (q->timeout_s > 0 ? q->timeout_s : 60) * 1000;
    WinHttpSetTimeouts(req, to, to < TF_HTTP_CONNECT_MS ? to : TF_HTTP_CONNECT_MS, to, to);
  }
  if (q->cancel || q->cancel2 || q->head_ms > 0) {
    /* 4.0.1 (28.3 item 6): the headers within head_ms of the request's start, whatever stage it stalls in */
    slot = slot_add(req, q->cancel, q->cancel2, q->head_ms > 0 ? tf__now_s() + q->head_ms / 1000.0 : 0);
    if (slot == -1) {
      tf__fail(TF__ERR_NETWORK, "cancelled");
      goto done;
    }
  }
  for (const char *const *h = q->headers; h && *h; ++h) {
    wchar_t *w = widen(*h);
    if (w) WinHttpAddRequestHeaders(req, w, (DWORD)-1L, WINHTTP_ADDREQ_FLAG_ADD | WINHTTP_ADDREQ_FLAG_REPLACE);
    free(w);
  }
  if (q->range_to > 0) {
    /* 4.0.5 (SPLIT_40.md): a bounded range, never with If-Range */
    wchar_t rh[80];
    _snwprintf(rh, 80, L"Range: bytes=%lld-%lld", q->range_from, q->range_to - 1);
    rh[79] = 0;
    WinHttpAddRequestHeaders(req, rh, (DWORD)-1L, WINHTTP_ADDREQ_FLAG_ADD | WINHTTP_ADDREQ_FLAG_REPLACE);
  } else if (q->range_from > 0) {
    wchar_t rh[64];
    _snwprintf(rh, 64, L"Range: bytes=%lld-", q->range_from);
    rh[63] = 0;
    WinHttpAddRequestHeaders(req, rh, (DWORD)-1L, WINHTTP_ADDREQ_FLAG_ADD | WINHTTP_ADDREQ_FLAG_REPLACE);
    if (q->if_range && *q->if_range) {
      char line[128];
      snprintf(line, sizeof line, "If-Range: %s", q->if_range);
      wchar_t *w = widen(line);
      if (w) WinHttpAddRequestHeaders(req, w, (DWORD)-1L, WINHTTP_ADDREQ_FLAG_ADD | WINHTTP_ADDREQ_FLAG_REPLACE);
      free(w);
    }
  }
  const void *body = q->body;
  size_t body_n = q->body_n;
  if (q->upload_file) {
    if (tf_read_file(q->upload_file, &upbuf, &body_n)) {
      tf__fail(TF__ERR_IO, "cannot read the upload file");
      goto done;
    }
    body = upbuf;
  }
  {
    /* 37.3: whether the request opens a connection, from the status callback (synchronous: on this thread) */
    DWORD_PTR ctx = (DWORD_PTR)&cn;
    if (WinHttpSetOption(req, WINHTTP_OPTION_CONTEXT_VALUE, &ctx, sizeof ctx))
      WinHttpSetStatusCallback(req, conn_callback,
                               WINHTTP_CALLBACK_FLAG_RESOLVE_NAME | WINHTTP_CALLBACK_FLAG_CONNECT_TO_SERVER | WINHTTP_CALLBACK_FLAG_SEND_REQUEST, 0);
  }
  const double t_send = tf__now_s();
  if (!WinHttpSendRequest(req, WINHTTP_NO_ADDITIONAL_HEADERS, 0, (LPVOID)body, (DWORD)body_n, (DWORD)body_n, 0) ||
      !WinHttpReceiveResponse(req, NULL)) {
    if (slot_head_late(slot)) {
      /* no answer within the headers' bound: a timeout before any answer (24.3 network), the next host is asked */
      tf__http_note(TF__FAIL_TIMEOUT, "ERROR_WINHTTP_TIMEOUT", (long)ERROR_WINHTTP_TIMEOUT);
      tf__fail(TF__ERR_NETWORK, "no answer within %d ms", q->head_ms);
    } else {
      fail_winhttp(q, "the request failed");
    }
    goto done;
  }
  slot_head_done(slot);
  if (cn.connecting > 0) {
    r->conn_new = 1;
    const double from = cn.resolving > 0 ? cn.resolving : cn.connecting;
    r->connect_ms = cn.sending > from ? (cn.sending - from) * 1000.0 : -1;
  } else if (cn.sending > 0) {
    r->conn_new = 0;
  }
  DWORD st = 0, sz = sizeof st;
  WinHttpQueryHeaders(req, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX, &st, &sz,
                      WINHTTP_NO_HEADER_INDEX);
  r->status = (int)st;
  DWORD hl = 0;
  WinHttpQueryHeaders(req, WINHTTP_QUERY_RAW_HEADERS_CRLF, WINHTTP_HEADER_NAME_BY_INDEX, NULL, &hl, WINHTTP_NO_HEADER_INDEX);
  if (hl) {
    wchar_t *hw = (wchar_t *)malloc(hl + 2);
    if (hw && WinHttpQueryHeaders(req, WINHTTP_QUERY_RAW_HEADERS_CRLF, WINHTTP_HEADER_NAME_BY_INDEX, hw, &hl, WINHTTP_NO_HEADER_INDEX)) {
      const int n8 = WideCharToMultiByte(CP_UTF8, 0, hw, (int)(hl / 2), NULL, 0, NULL, NULL);
      char *h8 = (char *)malloc((size_t)n8 + 1);
      if (h8) {
        WideCharToMultiByte(CP_UTF8, 0, hw, (int)(hl / 2), h8, n8, NULL, NULL);
        h8[n8] = 0;
        for (char *s = h8; *s;) {
          char *e = strstr(s, "\r\n");
          const size_t n = e ? (size_t)(e - s) : strlen(s);
          keep_header(r, s, n);
          if (!e) break;
          s = e + 2;
        }
        free(h8);
      }
    }
    free(hw);
  }
  {
    /* the protocol this answer came on; a system that does not know the question has no HTTP/2 either */
    DWORD used = 0, usz = sizeof used;
    if (!WinHttpQueryOption(req, WINHTTP_OPTION_HTTP_PROTOCOL_USED, &used, &usz)) used = 0;
    snprintf(r->protocol, sizeof r->protocol, "%s", used & WINHTTP_PROTOCOL_FLAG_HTTP3 ? "h3" : used & WINHTTP_PROTOCOL_FLAG_HTTP2 ? "h2" : "http/1.1");
  }
  /* not the answer that was asked for: nothing of it is written, and the request has failed */
  if (q->accept && !q->accept(q->bytes_user, r)) {
    tf__http_note(TF__FAIL_ANSWER, NULL, 0);
    tf__fail(TF__ERR_NETWORK, "the answer (HTTP %d) is not the one that was asked for", r->status);
    goto done;
  }
  const int to_file = open_download(q, r->status, &down);
  if (to_file < 0) {
    tf__fail(TF__ERR_IO, "cannot write the download");
    goto done;
  }
  if (q->on_head) q->on_head(q->bytes_user, r);
  TfBuf b;
  tf_buf_init(&b);
  long long got_all = 0, in_file = 0;
  const long long cap = download_cap(q, r->status);
  const long long base = r->status == 206 ? q->range_from : 0; /* the file's byte the body starts at */
  for (;;) {
    DWORD avail = 0;
    if (!WinHttpQueryDataAvailable(req, &avail)) {
      tf_buf_free(&b);
      fail_winhttp(q, "reading the response failed");
      goto done;
    }
    if (!avail) break;
    char buf[65536];
    DWORD got = 0;
    if (!WinHttpReadData(req, buf, avail > sizeof buf ? (DWORD)sizeof buf : avail, &got)) {
      /* before 3.1.3 a failed read ended the loop as if the body were complete */
      tf_buf_free(&b);
      fail_winhttp(q, "reading the response failed");
      goto done;
    }
    if (!got) break;
    got_all += got;
    if (to_file) {
      /* 4.0.5: the request's stop (SPLIT_40.md 35.6): what is past it is discarded, and the request ends there */
      const long long room = stop_room(q, base + in_file, (long long)got);
      if (room >= 0 && room < (long long)got) {
        const DWORD keep = (DWORD)room;
        if (keep && fwrite(buf, 1, keep, down) != keep) {
          tf_buf_free(&b);
          tf__fail(TF__ERR_IO, "writing the download failed");
          goto done;
        }
        in_file += keep;
        if (keep && q->on_data) q->on_data(q->bytes_user, buf, (size_t)keep);
        if (keep && q->on_bytes) q->on_bytes(q->bytes_user, (long long)keep);
        r->wasted += (long long)got - room;
        r->cut = 1;
        break;
      }
      /* a body that runs past the file's size is cut off there, and the request has failed */
      const int past = cap >= 0 && in_file + (long long)got > cap;
      const DWORD take = past ? (DWORD)(cap - in_file) : got;
      if (take && fwrite(buf, 1, take, down) != take) {
        tf_buf_free(&b);
        tf__fail(TF__ERR_IO, "writing the download failed");
        goto done;
      }
      in_file += take;
      if (take && q->on_data) q->on_data(q->bytes_user, buf, (size_t)take);
      if (take && q->on_bytes) q->on_bytes(q->bytes_user, (long long)take);
      if (past) {
        tf_buf_free(&b);
        tf__http_note(TF__FAIL_ANSWER, NULL, 0);
        tf__fail(TF__ERR_NETWORK, "the answer is longer than the file (cut off after %lld bytes)", in_file);
        goto done;
      }
    } else {
      tf_buf_put(&b, buf, got);
    }
  }
  /* WinHTTP reports a connection the server closed in the middle of the body as the end of the body. The length
   * the headers named says otherwise (before 3.1.3 the short body was taken for the whole answer). */
  if (!r->cut && r->content_length > got_all && r->status != 204 && r->status != 304 && strcmp(q->method ? q->method : "GET", "HEAD")) {
    tf_buf_free(&b);
    tf__fail(TF__ERR_NETWORK, "the connection ended after %lld of %lld bytes", got_all, r->content_length);
    goto done;
  }
  r->body_n = b.n;
  r->body = tf_buf_take(&b);
  r->total_ms = (tf__now_s() - t_send) * 1000.0;
  rc = 0;
done:
  if (down) fclose(down);
  free(upbuf);
  if (req && (slot < 0 || slot_remove(slot))) WinHttpCloseHandle(req);
  if (!k && !pool) {
    if (con) WinHttpCloseHandle(con);
    if (ses) WinHttpCloseHandle(ses);
  }
  free(wurl);
  free(wmethod);
  return rc;
}

#else
#include <curl/curl.h>

struct TfHttpConn {
  CURL *h; /* one easy handle: libcurl keeps its connections with the handle and uses them again */
};
TfHttpConn *tf__http_conn_open(void) { return (TfHttpConn *)calloc(1, sizeof(TfHttpConn)); }
void tf__http_conn_close(TfHttpConn *k) {
  if (!k) return;
  if (k->h) curl_easy_cleanup(k->h);
  free(k);
}

/* 4.0.5: the API's pool on libcurl. An easy handle keeps its connections (and its name lookups and TLS sessions) when it
 * is reset, so a handle that served a host goes back to that host's shelf and the next request to it takes it, and
 * with it the open connection. One request uses a handle at a time; a request that finds no idle handle for its host
 * makes one (a new connection), which then joins the shelf, at most TF_HTTP_POOL_IDLE a host.
 * Tried and rejected: one handle per host behind a lock (a lease would wait behind a 30 s telemetry send), and a
 * share object holding the connection cache (CURL_LOCK_DATA_CONNECT: libcurl does not support sharing connections
 * between threads that run transfers at once). */
#include <pthread.h>
#define TF_POOL_HOSTS 8
struct TfHttpPool {
  pthread_mutex_t lock;
  struct {
    char origin[320]; /* scheme://host:port */
    CURL *idle[TF_HTTP_POOL_IDLE];
    int n;
  } h[TF_POOL_HOSTS];
  int n;
};
TfHttpPool *tf__http_pool_new(void) {
  TfHttpPool *p = (TfHttpPool *)calloc(1, sizeof *p);
  if (p) pthread_mutex_init(&p->lock, NULL);
  return p;
}
void tf__http_pool_free(TfHttpPool *p) {
  if (!p) return;
  for (int i = 0; i < p->n; ++i)
    for (int k = 0; k < p->h[i].n; ++k) curl_easy_cleanup(p->h[i].idle[k]);
  pthread_mutex_destroy(&p->lock);
  free(p);
}
/* the URL's scheme, host and port (the shelf a handle belongs to) */
static void origin_of_url(const char *url, char out[320]) {
  const char *a = strstr(url, "://");
  const char *e = a ? strchr(a + 3, '/') : NULL;
  const size_t n = e ? (size_t)(e - url) : strlen(url);
  snprintf(out, 320, "%.*s", (int)(n < 319 ? n : 319), url);
}
static CURL *pool_take(TfHttpPool *p, const char *url) {
  char o[320];
  origin_of_url(url, o);
  CURL *h = NULL;
  pthread_mutex_lock(&p->lock);
  for (int i = 0; i < p->n && !h; ++i)
    if (!strcmp(p->h[i].origin, o) && p->h[i].n > 0) h = p->h[i].idle[--p->h[i].n];
  pthread_mutex_unlock(&p->lock);
  return h;
}
/* a handle back on its host's shelf (reset: no option of the request that used it is left in it); 0 when the shelf is
 * full and the caller cleans it up */
static int pool_give(TfHttpPool *p, const char *url, CURL *h) {
  char o[320];
  origin_of_url(url, o);
  int kept = 0;
  pthread_mutex_lock(&p->lock);
  int at = -1;
  for (int i = 0; i < p->n && at < 0; ++i)
    if (!strcmp(p->h[i].origin, o)) at = i;
  if (at < 0 && p->n < TF_POOL_HOSTS) {
    at = p->n++;
    snprintf(p->h[at].origin, sizeof p->h[at].origin, "%s", o);
    p->h[at].n = 0;
  }
  if (at >= 0 && p->h[at].n < TF_HTTP_POOL_IDLE) {
    p->h[at].idle[p->h[at].n++] = h;
    kept = 1;
  }
  pthread_mutex_unlock(&p->lock);
  return kept;
}

typedef struct {
  TfBuf body;
  FILE *file;
  TfHttpResponse *r;
  const TfHttpRequest *q;
  CURL *h;
  int head_done;      /* the status is known: the protocol is read, the file is open, on_head was called */
  int got_byte;       /* a byte of the answer has arrived */
  int io_failed;      /* the download's file could not be opened or written */
  int refused;        /* accept said this is not the answer that was asked for: nothing of it is written */
  int too_long;       /* the body ran past the file's size: cut off there */
  long long cap, in_file; /* how many bytes the file may take (-1: no limit), and has taken */
  int stalled;        /* the stall limit ended the transfer */
  int cut;            /* 4.0.5: the request reached its stop_at */
  long long wasted;   /* and discarded this many bytes past it */
  int head_late;      /* 4.0.1: no byte of the answer within the request's head_ms */
  int answering;      /* the request is on its way: the stall clock runs */
  double start, last; /* when the transfer began; when the last byte of the answer arrived (tf__now_s) */
} CurlCtx;

/* once per answer, when its status is known (at the first byte of the body, or after an answer without one) */
static void on_status(CurlCtx *c) {
  if (c->head_done) return;
  c->head_done = 1;
  long code = 0;
  curl_easy_getinfo(c->h, CURLINFO_RESPONSE_CODE, &code);
  c->r->status = (int)code;
#if LIBCURL_VERSION_NUM >= 0x073200 /* CURLINFO_HTTP_VERSION: 7.50.0 */
  long v = 0;
  curl_easy_getinfo(c->h, CURLINFO_HTTP_VERSION, &v);
  /* CURL_HTTP_VERSION_3 is 30 (7.66.0), CURL_HTTP_VERSION_2_0 is 3 */
  if (v > 0) snprintf(c->r->protocol, sizeof c->r->protocol, "%s", v >= 30 ? "h3" : v == CURL_HTTP_VERSION_2_0 ? "h2" : "http/1.1");
#endif
  if (c->q->accept && !c->q->accept(c->q->bytes_user, c->r)) {
    c->refused = 1;
    return;
  }
  c->cap = download_cap(c->q, c->r->status);
  if (open_download(c->q, c->r->status, &c->file) < 0) c->io_failed = 1;
  if (!c->io_failed && c->q->on_head) c->q->on_head(c->q->bytes_user, c->r);
}
static size_t on_header(char *p, size_t s, size_t n, void *u) {
  CurlCtx *c = (CurlCtx *)u;
  c->last = tf__now_s();
  c->got_byte = 1;
  keep_header(c->r, p, s * n);
  return s * n;
}
static size_t on_body(char *p, size_t s, size_t n, void *u) {
  CurlCtx *c = (CurlCtx *)u;
  c->last = tf__now_s();
  c->got_byte = 1;
  /* the body goes to the file only when the status says it is the file: before 3.1.3 the body of a refusal was
   * written into the partial file and its reason was never read, and a 200 to a Range was appended */
  on_status(c);
  if (c->io_failed || c->refused) return 0; /* ends the transfer */
  if (c->file) {
    /* 4.0.5: the request's stop (SPLIT_40.md 35.6): what is past it is discarded, and the request ends there */
    const long long base = c->r->status == 206 ? c->q->range_from : 0;
    const long long room = stop_room(c->q, base + c->in_file, (long long)(s * n));
    if (room >= 0 && room < (long long)(s * n)) {
      const size_t keep = (size_t)room;
      const size_t w = keep ? fwrite(p, 1, keep, c->file) : 0;
      c->in_file += (long long)w;
      if (w && c->q->on_data) c->q->on_data(c->q->bytes_user, p, w);
      if (w && c->q->on_bytes) c->q->on_bytes(c->q->bytes_user, (long long)w);
      if (w != keep) c->io_failed = 1;
      c->wasted += (long long)(s * n - keep);
      c->cut = 1;
      return 0; /* ends the transfer */
    }
    /* a body that runs past the file's size is cut off there, and the request has failed */
    size_t take = s * n;
    if (c->cap >= 0 && c->in_file + (long long)take > c->cap) {
      take = (size_t)(c->cap - c->in_file);
      c->too_long = 1;
    }
    const size_t w = take ? fwrite(p, 1, take, c->file) : 0;
    c->in_file += (long long)w;
    if (w && c->q->on_data) c->q->on_data(c->q->bytes_user, p, w);
    if (w && c->q->on_bytes) c->q->on_bytes(c->q->bytes_user, (long long)w);
    if (w != take) c->io_failed = 1;
    return c->too_long || c->io_failed ? 0 : s * n;
  }
  tf_buf_put(&c->body, p, s * n);
  return c->body.oom ? 0 : s * n;
}

void tf__http_cancel(volatile int *flag) {
  if (flag) __atomic_store_n(flag, 1, __ATOMIC_SEQ_CST);
}
/* libcurl calls this about once a second and whenever something happens on the connection */
static int on_progress(void *u, curl_off_t a, curl_off_t b, curl_off_t c2, curl_off_t d) {
  (void)a, (void)b, (void)c2, (void)d;
  CurlCtx *c = (CurlCtx *)u;
  if (c->q->cancel && __atomic_load_n(c->q->cancel, __ATOMIC_SEQ_CST)) return 1;
  if (c->q->cancel2 && __atomic_load_n(c->q->cancel2, __ATOMIC_SEQ_CST)) return 1;
  /* 4.0.1 (28.3 item 6): the answer's first byte within head_ms of the start (the connect, TLS and a proxy have the
   * connect timeout's 5 s inside it) */
  if (c->q->head_ms > 0 && !c->got_byte && (tf__now_s() - c->start) * 1000.0 > c->q->head_ms) {
    c->head_late = 1;
    return 1;
  }
  if (c->q->stall_ms > 0) {
    /* The stall limit: the time since the last byte of the answer arrived (a header line or a piece of the
     * body), and before the first byte the time since the connection was ready for the request (connecting has
     * its own limit).
     * libcurl's own low-speed limit is not used: it compares an average over several seconds with a rate, so it
     * would let a stall run for about five seconds more than asked and would cut a link that delivers less than
     * one byte a second, which is slow and not stalled. */
    const double now = tf__now_s();
    if (!c->answering) {
      double ready = 0;
      curl_easy_getinfo(c->h, CURLINFO_PRETRANSFER_TIME, &ready);
      if (c->got_byte || ready > 0 || (now - c->start) * 1000.0 > TF_HTTP_STEP_MS + 1000) {
        c->answering = 1;
        if (!c->got_byte) c->last = now; /* no byte of the answer yet: the clock starts here */
      }
    } else if ((now - c->last) * 1000.0 > c->q->stall_ms) {
      c->stalled = 1;
      return 1;
    }
  }
  return 0;
}

static int http_native(const TfHttpRequest *q, TfHttpResponse *r) {
  static int inited;
  if (!inited) {
    curl_global_init(CURL_GLOBAL_DEFAULT);
    inited = 1;
  }
  TfHttpConn *k = q->conn;
  TfHttpPool *pool = k ? NULL : q->pool;
  CURL *h = NULL;
  if (k) {
    /* the kept connection: the handle of the first request, with its options set anew for each one (a reset
     * keeps the handle's live connections) */
    if (k->h) {
      curl_easy_reset(k->h);
    } else {
      k->h = curl_easy_init();
      if (k->h) tf__http_opened++;
    }
    h = k->h;
  } else if (pool && (h = pool_take(pool, q->url)) != NULL) {
    /* 4.0.5: an idle handle of the Client's pool for this host, with its open connection */
  } else {
    h = curl_easy_init();
    if (h) tf__http_opened++;
  }
  if (!h) return tf__fail(TF__ERR_NETWORK, "curl_easy_init failed");
  CurlCtx c;
  memset(&c, 0, sizeof c);
  c.r = r;
  c.q = q;
  c.h = h;
  c.start = c.last = tf__now_s();
  c.cap = -1;
  tf_buf_init(&c.body);
  struct curl_slist *hs = NULL;
  for (const char *const *x = q->headers; x && *x; ++x) hs = curl_slist_append(hs, *x);
  hs = curl_slist_append(hs, "Expect:");
  char cond[128];
  if (q->range_from > 0 && q->range_to <= 0 && q->if_range && *q->if_range) {
    snprintf(cond, sizeof cond, "If-Range: %s", q->if_range);
    hs = curl_slist_append(hs, cond);
  }
  char *upbuf = NULL;
  size_t up_n = 0;
  curl_easy_setopt(h, CURLOPT_URL, q->url);
  curl_easy_setopt(h, CURLOPT_HTTPHEADER, hs);
  curl_easy_setopt(h, CURLOPT_USERAGENT, "TajweedFormer-native/" TF_SDK_VERSION);
  curl_easy_setopt(h, CURLOPT_NOSIGNAL, 1L);
  /* SPEC 15.4: libcurl follows no redirect unless it is asked to, and this library never asked. Said here all
   * the same, for every request: a 3xx answer is the response. The list of protocols a redirect may go to is
   * emptied as well where libcurl takes that (one that refuses an empty list keeps its own, which nothing
   * reaches while no redirect is followed) */
  curl_easy_setopt(h, CURLOPT_FOLLOWLOCATION, 0L);
#if LIBCURL_VERSION_NUM >= 0x075500 /* CURLOPT_REDIR_PROTOCOLS_STR: 7.85.0 */
  curl_easy_setopt(h, CURLOPT_REDIR_PROTOCOLS_STR, "");
#else
  curl_easy_setopt(h, CURLOPT_REDIR_PROTOCOLS, 0L);
#endif
  if (tf__http_proxy && *tf__http_proxy) { /* a test program's proxy: https through it by CONNECT */
    curl_easy_setopt(h, CURLOPT_PROXY, tf__http_proxy);
    curl_easy_setopt(h, CURLOPT_HTTPPROXYTUNNEL, 1L);
  }
  /* the connect (TCP and TLS) has 5 s (28.3 item 6), never more than the whole request */
  {
    const long whole = q->stall_ms > 0 ? 0 : (long)(q->timeout_s > 0 ? q->timeout_s : 600) * 1000;
    curl_easy_setopt(h, CURLOPT_CONNECTTIMEOUT_MS, whole && whole < TF_HTTP_CONNECT_MS ? whole : (long)TF_HTTP_CONNECT_MS);
  }
  /* with a stall limit there is no limit on the whole transfer (on_progress ends a stalled one) */
  curl_easy_setopt(h, CURLOPT_TIMEOUT, q->stall_ms > 0 ? 0L : (long)(q->timeout_s > 0 ? q->timeout_s : 600));
  curl_easy_setopt(h, CURLOPT_HEADERFUNCTION, on_header);
  curl_easy_setopt(h, CURLOPT_HEADERDATA, &c);
  curl_easy_setopt(h, CURLOPT_WRITEFUNCTION, on_body);
  curl_easy_setopt(h, CURLOPT_WRITEDATA, &c);
  if (q->cancel || q->cancel2 || q->stall_ms > 0 || q->head_ms > 0) { /* 4.0.1: the headers' bound is checked there too */
    curl_easy_setopt(h, CURLOPT_XFERINFOFUNCTION, on_progress);
    curl_easy_setopt(h, CURLOPT_XFERINFODATA, &c);
    curl_easy_setopt(h, CURLOPT_NOPROGRESS, 0L);
  }
#if LIBCURL_VERSION_NUM >= 0x072f00 /* CURL_HTTP_VERSION_2TLS: 7.47.0 */
  /* HTTP/2 over TLS where this libcurl has it; one built without it refuses the option and stays on HTTP/1.1 */
  if (k || pool) curl_easy_setopt(h, CURLOPT_HTTP_VERSION, (long)CURL_HTTP_VERSION_2TLS);
#endif
  /* 4.0.5: a kept connection is probed while idle, so one a middlebox dropped is found before a request needs it (libcurl
   * also checks a connection before it uses it again, and sends a request again on a new one when a reused connection
   * dies before any byte of the answer) */
  if (k || pool) curl_easy_setopt(h, CURLOPT_TCP_KEEPALIVE, 1L);
  const char *method = q->method ? q->method : "GET";
  if (q->upload_file) {
    if (tf_read_file(q->upload_file, &upbuf, &up_n)) {
      curl_slist_free_all(hs);
      if (!k) curl_easy_cleanup(h);
      return tf__fail(TF__ERR_IO, "cannot read the upload file");
    }
  }
  if (strcmp(method, "GET")) {
    curl_easy_setopt(h, CURLOPT_CUSTOMREQUEST, method);
    curl_easy_setopt(h, CURLOPT_POSTFIELDS, upbuf ? upbuf : (q->body ? (const char *)q->body : ""));
    curl_easy_setopt(h, CURLOPT_POSTFIELDSIZE_LARGE, (curl_off_t)(upbuf ? up_n : q->body_n));
  }
  if (q->range_to > 0) {
    char rg[64]; /* 4.0.5 (SPLIT_40.md): a bounded range, never with If-Range */
    snprintf(rg, sizeof rg, "%lld-%lld", q->range_from, q->range_to - 1);
    curl_easy_setopt(h, CURLOPT_RANGE, rg);
  } else if (q->range_from > 0) {
    char rg[48];
    snprintf(rg, sizeof rg, "%lld-", q->range_from);
    curl_easy_setopt(h, CURLOPT_RANGE, rg);
  }
  const CURLcode cc = curl_easy_perform(h);
  /* an answer without a body (or one that failed before its first byte): the status is read here */
  long code = 0;
  curl_easy_getinfo(h, CURLINFO_RESPONSE_CODE, &code);
  if (cc == CURLE_OK) on_status(&c);
  r->status = (int)code;
  /* 37.3, the libcurl row: NUM_CONNECTS above 0 opened a connection, whose time is APPCONNECT_TIME (TLS done, from the
   * start: the name lookup and TCP inside it), or CONNECT_TIME without TLS; TOTAL_TIME the whole request. Only for a
   * request that got a status: one without has no connection to count */
  if (code > 0) {
    long nc = 0;
    curl_easy_getinfo(h, CURLINFO_NUM_CONNECTS, &nc);
    r->conn_new = nc > 0;
#if LIBCURL_VERSION_NUM >= 0x073d00 /* the _T timings in microseconds: 7.61.0 */
    curl_off_t app = 0, con = 0, tot = 0;
    curl_easy_getinfo(h, CURLINFO_APPCONNECT_TIME_T, &app);
    curl_easy_getinfo(h, CURLINFO_CONNECT_TIME_T, &con);
    curl_easy_getinfo(h, CURLINFO_TOTAL_TIME_T, &tot);
    if (nc > 0) r->connect_ms = (app > 0 ? (double)app : (double)con) / 1000.0;
    if (cc == CURLE_OK) r->total_ms = (double)tot / 1000.0;
#else
    double app = 0, con = 0, tot = 0;
    curl_easy_getinfo(h, CURLINFO_APPCONNECT_TIME, &app);
    curl_easy_getinfo(h, CURLINFO_CONNECT_TIME, &con);
    curl_easy_getinfo(h, CURLINFO_TOTAL_TIME, &tot);
    if (nc > 0) r->connect_ms = (app > 0 ? app : con) * 1000.0;
    if (cc == CURLE_OK) r->total_ms = tot * 1000.0;
#endif
  }
  if (c.file) fclose(c.file);
  curl_slist_free_all(hs);
  /* the options above point into this call's stack: a kept handle is not left with them */
  if (k) {
    curl_easy_reset(h);
  } else if (pool) {
    curl_easy_reset(h);
    if (!pool_give(pool, q->url, h)) curl_easy_cleanup(h);
  } else {
    curl_easy_cleanup(h);
  }
  free(upbuf);
  if (c.io_failed) {
    tf_buf_free(&c.body);
    return tf__fail(TF__ERR_IO, "cannot write the download");
  }
  r->wasted = c.wasted;
  if (c.cut) {
    /* the request reached its stop (SPLIT_40.md 35.6): it ends there, done; what it brought past the stop is wasted */
    r->cut = 1;
    r->body_n = c.body.n;
    r->body = tf_buf_take(&c.body);
    return 0;
  }
  if (c.refused || c.too_long) {
    tf_buf_free(&c.body);
    tf__http_note(TF__FAIL_ANSWER, NULL, 0);
    if (c.refused) return tf__fail(TF__ERR_NETWORK, "the answer (HTTP %d) is not the one that was asked for", r->status);
    return tf__fail(TF__ERR_NETWORK, "the answer is longer than the file (cut off after %lld bytes)", c.in_file);
  }
  if (cc != CURLE_OK) {
    tf_buf_free(&c.body);
    if ((q->cancel && __atomic_load_n(q->cancel, __ATOMIC_SEQ_CST)) || (q->cancel2 && __atomic_load_n(q->cancel2, __ATOMIC_SEQ_CST))) {
      tf__http_note(TF__FAIL_CANCELLED, "CURLE_ABORTED_BY_CALLBACK", (long)cc);
      return tf__fail(TF__ERR_NETWORK, "cancelled");
    }
    tf__http_note(c.stalled || c.head_late || cc == CURLE_OPERATION_TIMEDOUT ? TF__FAIL_TIMEOUT : TF__FAIL_NETWORK, curl_name(cc), (long)cc);
    if (c.stalled) return tf__fail(TF__ERR_NETWORK, "the request failed: no byte for %d ms", q->stall_ms);
    if (c.head_late) return tf__fail(TF__ERR_NETWORK, "no answer within %d ms", q->head_ms);
    return tf__fail(TF__ERR_NETWORK, "%s", curl_easy_strerror(cc));
  }
  r->body_n = c.body.n;
  r->body = tf_buf_take(&c.body);
  return 0;
}
#endif

static void response_init(TfHttpResponse *r) {
  memset(r, 0, sizeof *r);
  r->content_length = r->range_start = r->range_total = r->range_end = -1;
  r->conn_new = -1;
  r->connect_ms = r->total_ms = -1;
}
int tf__http_native(const TfHttpRequest *q, TfHttpResponse *r) {
  response_init(r);
  return http_native(q, r);
}
/* 18.4.7.1: the answer the last request of this thread got (tf_lease.c reads how a lease attempt ended): its status,
 * 0 for none at all, and whether it is the API's refusal (a JSON body with an `error` string); a count per thread
 * tells whether an attempt made any request */
static _Thread_local int t_ans_status, t_ans_api_error;
static _Thread_local unsigned t_ans_seq;
static void note_answer(int rc, const TfHttpResponse *r) {
  t_ans_seq++;
  t_ans_status = rc ? 0 : r->status;
  t_ans_api_error = 0;
  if (!rc && r->status >= 400 && r->status < 500 && r->body && r->body_n && r->body_n < 65536) {
    TfJson *j = tf_json_parse(r->body, r->body_n, NULL);
    t_ans_api_error = j && j->type == TJ_OBJ && tf_json_str(tf_json_get(j, "error")) != NULL;
    tf_json_free(j);
  }
}
unsigned tf__http_answer(int *status, int *api_error) {
  if (status) *status = t_ans_status;
  if (api_error) *api_error = t_ans_api_error;
  return t_ans_seq;
}
void tf__http_answer_none(void) {
  t_ans_seq++;
  t_ans_status = t_ans_api_error = 0;
}
/* the thread's record of its last request (the failure and the answer), saved and put back: a request asked of several
 * hosts (tf_endpoints.c) ends as the answer it was taken on, or, when every host was unreachable, as the first host's */
void tf__http_state_save(TfHttpState *s) {
  s->kind = t_fail_kind;
  s->code_n = t_fail_code_n;
  memcpy(s->name, t_fail_name, sizeof s->name);
  memcpy(s->code, t_fail_code, sizeof s->code);
  s->status = t_ans_status;
  s->api_error = t_ans_api_error;
}
void tf__http_state_restore(const TfHttpState *s) {
  t_fail_kind = s->kind;
  t_fail_code_n = s->code_n;
  memcpy(t_fail_name, s->name, sizeof s->name);
  memcpy(t_fail_code, s->code, sizeof s->code);
  t_ans_status = s->status;
  t_ans_api_error = s->api_error;
}
int tf_http(const TfHttpRequest *q, TfHttpResponse *r) {
  tf__http_note(TF__FAIL_NETWORK, NULL, 0);
  int rc;
  if (!g_transport) {
    rc = tf__http_native(q, r);
  } else {
    response_init(r);
    rc = g_transport(q, r, g_transport_user);
  }
  note_answer(rc, r);
  return rc;
}

/* ------------------------------------------------------------------ 4.0.5: why a request failed (34.9.1, 37.3) */
const char *const tf__cls_names[TF_CLS_N] = {"offline", "dns", "connect", "tls", "timeout", "no_answer", "http_3xx", "http_403",
                                             "http_404", "http_429", "http_4xx", "http_503", "http_5xx", "cut", "bad_body"};
int tf__cls_of_status(int st) {
  if (st >= 200 && st < 300) return -1;
  if ((st >= 100 && st < 200) || (st >= 300 && st < 400)) return TF_CLS_HTTP_3XX;
  if (st == 403) return TF_CLS_HTTP_403;
  if (st == 404) return TF_CLS_HTTP_404;
  if (st == 429) return TF_CLS_HTTP_429;
  if (st >= 400 && st < 500) return TF_CLS_HTTP_4XX;
  if (st == 503) return TF_CLS_HTTP_503;
  if (st >= 500 && st < 600) return TF_CLS_HTTP_5XX;
  return TF_CLS_NO_ANSWER;
}
/* without a status, the platform's error (34.9.1's table, the C column) */
static int cls_of_error(long code, int kind) {
#ifdef _WIN32
  switch ((DWORD)code) {
  case ERROR_WINHTTP_NAME_NOT_RESOLVED: return TF_CLS_DNS;
  case ERROR_WINHTTP_CANNOT_CONNECT:
  case ERROR_WINHTTP_CONNECTION_ERROR: return TF_CLS_CONNECT; /* before the status */
  case ERROR_WINHTTP_SECURE_FAILURE: return TF_CLS_TLS;
  case ERROR_WINHTTP_TIMEOUT: return TF_CLS_TIMEOUT;
  default: break;
  }
#else
  switch ((CURLcode)code) {
  case CURLE_COULDNT_RESOLVE_HOST: return TF_CLS_DNS;
  case CURLE_COULDNT_CONNECT:
  case CURLE_COULDNT_RESOLVE_PROXY:
  case CURLE_SEND_ERROR:
  case CURLE_RECV_ERROR:
  case CURLE_GOT_NOTHING: return TF_CLS_CONNECT; /* refused, reset or closed before the status, a proxy that failed */
  case CURLE_SSL_CONNECT_ERROR:
  case CURLE_PEER_FAILED_VERIFICATION:
  case CURLE_SSL_CERTPROBLEM:
  case CURLE_SSL_CIPHER:
  case CURLE_SSL_CACERT_BADFILE:
  case CURLE_SSL_ENGINE_NOTFOUND:
  case CURLE_SSL_ENGINE_SETFAILED:
  case CURLE_SSL_ISSUER_ERROR:
  case CURLE_SSL_CRL_BADFILE: return TF_CLS_TLS;
  case CURLE_OPERATION_TIMEDOUT: return TF_CLS_TIMEOUT;
  default: break;
  }
#endif
  return kind == TF__FAIL_TIMEOUT ? TF_CLS_TIMEOUT : TF_CLS_NO_ANSWER;
}
int tf__http_class(int rc, const TfHttpResponse *r) {
  const int st = r ? r->status : 0;
  if (!rc) {
    if (st == 304) return -1;
    return st > 0 ? tf__cls_of_status(st) : TF_CLS_NO_ANSWER;
  }
  if (t_fail_kind == TF__FAIL_CANCELLED) return -1;
  if (st > 0) {
    if (st >= 200 && st < 300) return t_fail_kind == TF__FAIL_ANSWER ? TF_CLS_BAD_BODY : TF_CLS_CUT;
    return tf__cls_of_status(st);
  }
  return cls_of_error(t_fail_code_n, t_fail_kind);
}
int tf__http_proto(const TfHttpResponse *r) {
  if (!r || r->status <= 0 || !r->protocol[0]) return 0;
  if (!strcmp(r->protocol, "h3")) return 3;
  if (!strcmp(r->protocol, "h2")) return 2;
  return 1;
}

/* ------------------------------------------------------------------ the kind of connection */
int tf__connection_override = -1;
int tf__connection(void) { return tf__connection_override >= 0 ? tf__connection_override : TF__CONNECTION_UNKNOWN; }
const char *tf__connection_name(int kind) {
  static const char *const names[] = {"unmetered", "metered", "none", "unknown"};
  return kind >= 0 && kind <= 3 ? names[kind] : "unknown";
}
