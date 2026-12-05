/* The public Client (include/tajweedformer.h): one per process, the app's link to Quran Lab. It sits in front of
 * the platform client (tf_client.c: token, register, signed config, telemetry, issues), the model files
 * (tf_store.c) and sharing (tf_sharing.c, tf_share.c).
 *
 * tf_client_create never waits for the network: the launch sequence (register once a day, the signed config, the
 * telemetry earlier runs left, the uploads that are due) runs on a thread of the client, which then keeps the
 * 15-minute telemetry timer. tf_client_model is where the app waits: the config (a conditional request), the
 * download on a first run, the verification and the engine. */
#ifndef _CRT_SECURE_NO_WARNINGS
#define _CRT_SECURE_NO_WARNINGS
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "tf_internal.h"
#include "tf_thread.h"

typedef struct {
  TfMutex lock;
  TfThread launch;
  int launch_on;
  TfThread resume; /* 4.0.5 (38.5): the owed download, resumed at the Client's start */
  int resume_on;
  /* the downloads' lock: the resume holds it, and tf_client_model and tf_client_prefetch take it before the Api's lock,
   * so they join a resume in flight; the calls that only read (the storage report, the diagnosis) never wait for one.
   * resume_cancel ends the resume alone (tf_client_remove_models, the Client's destroy) */
  TfMutex dl_lock;
  volatile int resume_cancel;
  /* 38.5 item 7: the resume's progress, for a prefetch that joins it (under plock) */
  TfMutex plock;
  long long rp_done, rp_total;
  /* 4.1.0 (UPDATE_41.md): the update's thread (tf__store_update: the new build's download beside the build in use, its
   * window, its trial), started by the timer and by tf_client_model; upd_lock: one update's work at a time (a prefetch's
   * waits for it). Never the downloads' lock: an app's open never waits for an update */
  TfMutex upd_lock, ulock;
  TfThread upd;
  int upd_on;
  int closing; /* the Client's destroy began (under ulock): no update thread starts any more */
  volatile int upd_running;
  /* the update's stop: tf_client_remove_models sets it (the update's download and install end; its work ends before the
   * files go, under upd_lock), and so does the destroy */
  volatile int upd_cancel;
  /* the update's work is asked again (a prefetch fetched a config while the thread ran with an older one): the thread runs
   * once more before it ends */
  volatile int upd_again;
  TfMutex alock; /* upd_again and upd_running read and changed together: no prefetch's ask is lost at a thread's end */
  TfModel *model;      /* the Model tf_client_model gave out, while it is open */
  int orphan;          /* a Model outlived this Client (tf_client_destroy with it open): its files are not removed here */
  int refs;
  char *storage_json, *diag_json, *items_json;
  char d_version[24], d_build[41], d_context[32], d_reason[48], d_latest[24], d_protocol[12];
} Api;

static TfClient *g_client; /* the process's one Client */
static volatile char g_client_lock;
static void spin_lock(void) {
  while (__atomic_test_and_set(&g_client_lock, __ATOMIC_ACQUIRE)) {
  }
}
static void spin_unlock(void) { __atomic_clear(&g_client_lock, __ATOMIC_RELEASE); }

static Api *api(TfClient *c) { return c ? (Api *)*tf__client_api_slot(c) : NULL; }

/* The Api's lock, with a count of how often this thread holds it: a refusal that arrives inside tf_client_model
 * or tf_client_prefetch (which hold it over their requests) removes the models without taking it again. */
static _Thread_local int t_api_held;
static void api_lock(Api *a) {
  tf_mutex_lock(&a->lock);
  t_api_held++;
}
static void api_unlock(Api *a) {
  t_api_held--;
  tf_mutex_unlock(&a->lock);
}

/* SPEC 15.3: the server refused the key or the app, so the models leave this device. Now,
 * when no Model is open; else the removal is owed: tf_model_close comes here again once the Model is closed,
 * and the next start removes what is left before anything else. A Model that is open keeps running. */
void tf__client_purge_models(TfClient *c) {
  if (!c || (!*tf__client_gate(c) && !tf__client_purge_owed(c))) return;
  Api *a = api(c);
  if (!a) {
    tf__store_purge(c);
    return;
  }
  const int held = t_api_held > 0;
  if (!held) api_lock(a);
  if (!a->model && !a->orphan) tf__store_purge(c);
  if (!held) api_unlock(a);
}

/* the catalogue code of a failure, remembered on the client for the diagnosis */
static int fail(TfClient *c, int rc) {
  if (rc < 0) {
    rc = tf__raise(rc);
    tf__client_note_error(c, rc);
  }
  return rc;
}

void tf__client_cancel_calls(TfClient *c, int on);

static void launch_thread(void *arg) { tf__client_launch((TfClient *)arg); }
/* 4.0.5 (CONTINUITY_40.md 38.5): the owed download goes on at once, with nothing before its first request but the app
 * token; under the Api's lock, so an app's tf_client_model or tf_client_prefetch meanwhile joins it (it waits, then finds
 * the files in place) and never sends a second request for the same bytes */
static void resume_progress(void *user, long long done, long long total) {
  Api *a = (Api *)user;
  tf_mutex_lock(&a->plock);
  a->rp_done = done;
  a->rp_total = total;
  tf_mutex_unlock(&a->plock);
}
int tf__update_threads;                  /* tests: update threads started */
void (*tf__update_kick_test_hook)(void); /* tests: inside the kick, after its first check */
void (*tf__update_thread_test_hook)(void);
void (*tf__update_thread_end_hook)(void);
void (*tf__remove_busy_test_hook)(TfClient *c);
double tf__remove_wait_s = 10;
volatile int *tf__client_update_stop(TfClient *c) {
  Api *a = c ? api(c) : NULL;
  return a ? &a->upd_cancel : NULL;
}
static void update_thread(void *arg) {
  __atomic_add_fetch(&tf__update_threads, 1, __ATOMIC_SEQ_CST);
  TfClient *c = (TfClient *)arg;
  Api *a = api(c);
  tf_mutex_lock(&a->upd_lock);
  for (int runs = 0;; ++runs) {
    __atomic_store_n(&a->upd_again, 0, __ATOMIC_SEQ_CST);
    if (!tf__client_cancel_flag(c)[0]) tf__store_update(c, 1);
    if (tf__update_thread_test_hook) tf__update_thread_test_hook();
    /* the thread ends only with no ask pending, and says so under the same lock a prefetch asks under: an ask after this
     * finds the thread ended and starts another (tf_client_prefetch) */
    tf_mutex_lock(&a->alock);
    const int more = __atomic_load_n(&a->upd_again, __ATOMIC_SEQ_CST) && !tf__client_cancel_flag(c)[0] && runs < 3;
    if (!more) __atomic_store_n(&a->upd_running, 0, __ATOMIC_RELEASE);
    tf_mutex_unlock(&a->alock);
    if (!more) break;
  }
  if (tf__update_thread_end_hook) tf__update_thread_end_hook();
  tf_mutex_unlock(&a->upd_lock);
}
void tf__client_update_kick(TfClient *c) {
  Api *a = c ? api(c) : NULL;
  if (!a || tf__client_cancel_flag(c)[0]) return;
  if (tf__update_kick_test_hook) tf__update_kick_test_hook();
  tf_mutex_lock(&a->ulock);
  /* looked at again under the lock: a destroy that began after the first look has joined the thread and may free the Client */
  if (a->closing || tf__client_cancel_flag(c)[0]) {
    tf_mutex_unlock(&a->ulock);
    return;
  }
  if (a->upd_on && !__atomic_load_n(&a->upd_running, __ATOMIC_ACQUIRE)) {
    tf_thread_join(a->upd);
    a->upd_on = 0;
  }
  if (!a->upd_on) {
    __atomic_store_n(&a->upd_running, 1, __ATOMIC_RELEASE);
    if (!tf_thread_start(&a->upd, update_thread, c)) a->upd_on = 1;
    else __atomic_store_n(&a->upd_running, 0, __ATOMIC_RELEASE);
  }
  tf_mutex_unlock(&a->ulock);
}
static void resume_thread(void *arg) {
  TfClient *c = (TfClient *)arg;
  Api *a = api(c);
  tf_mutex_lock(&a->dl_lock);
  if (!tf__client_cancel_flag(c)[0] && !a->resume_cancel) tf__store_resume(c, &a->resume_cancel, resume_progress, a);
  tf_mutex_unlock(&a->dl_lock);
}
/* 38.5 item 7: a prefetch joins a resume in flight; while it waits for the downloads' lock it reports the resume's
 * progress from the kept bytes on, then its own */
static void dl_join(Api *a, const TfFetch *f) {
  long long last = -1;
  while (!tf_mutex_trylock(&a->dl_lock)) {
    if (f && f->on_progress) {
      tf_mutex_lock(&a->plock);
      const long long d = a->rp_done, t = a->rp_total;
      tf_mutex_unlock(&a->plock);
      if (t > 0 && d != last) {
        last = d;
        f->on_progress(f->user, d, t);
      }
    }
    tf__sleep_ms(50);
  }
}

/* where the SDK keeps its state when the app names no folder: per user and per app */
static char *default_storage(const char *app_id) {
  char base[1024] = "";
#ifdef _WIN32
  const char *la = getenv("LOCALAPPDATA");
  if (la && *la) snprintf(base, sizeof base, "%s", la);
#else
  const char *xdg = getenv("XDG_DATA_HOME"), *home = getenv("HOME");
  if (xdg && *xdg) snprintf(base, sizeof base, "%s", xdg);
  else if (home && *home) snprintf(base, sizeof base, "%s/.local/share", home);
#endif
  if (!base[0]) return NULL;
  /* the app id as a folder name: anything outside letters, digits, '.', '_' and '-' becomes '_' */
  char safe[200];
  size_t n = 0;
  for (const char *p = app_id; *p && n + 1 < sizeof safe; ++p)
    safe[n++] = (*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') || (*p >= '0' && *p <= '9') || *p == '.' || *p == '_' || *p == '-' ? *p : '_';
  safe[n] = 0;
  char *a = tf_path_join(base, safe), *b = a ? tf_path_join(a, "tajweedformer") : NULL;
  free(a);
  return b;
}

/* NULL in every app: Quran Lab's key. tf__client_create_with_key sets it for one call (tests). */
static _Thread_local const char *t_create_key;

TfClient *tf_client_create(const TfClientOptions *options) { return tf_client_create2(options, NULL); }

/* APP_VERSION_40.md 27.4: a field of ext is read only when it lies wholly within ext->size (an app built against an
 * older header has a smaller struct); a size below 4 is no TfClientOptionsExt */
#define EXT_HAS(ext, field) ((ext) && (size_t)(ext)->size >= offsetof(TfClientOptionsExt, field) + sizeof((ext)->field))
TfClient *tf_client_create2(const TfClientOptions *options, const TfClientOptionsExt *ext) {
  tf__clear_error();
  if (tf__runtime_check()) return NULL;
  if (ext && ext->size < 4) {
    tf__fail(TF_ERR_INVALID_ARGUMENT, "TfClientOptionsExt.size is %u: set it to sizeof(TfClientOptionsExt)", (unsigned)ext->size);
    return NULL;
  }
  if (!options || !options->key || !*options->key) {
    tf__fail(TF_ERR_INVALID_ARGUMENT, "TfClientOptions.key is required (the desktop key from sdk.quranlab.ai)");
    return NULL;
  }
  if (!options->app_id || !*options->app_id) {
    tf__fail(TF_ERR_INVALID_ARGUMENT, "TfClientOptions.app_id is required (the app's id as registered for the key)");
    return NULL;
  }
  /* one Client per process (and so one upload queue on one storage folder) */
  spin_lock();
  if (g_client) {
    spin_unlock();
    tf__fail(TF_ERR_CLIENT_EXISTS, NULL);
    return NULL;
  }
  g_client = (TfClient *)(size_t)1; /* the place is taken while this one is made */
  spin_unlock();
  char *own = options->storage && *options->storage ? NULL : default_storage(options->app_id);
  TfClientConfig cfg = tf__client_default_config();
  cfg.key = options->key;
  cfg.app_id = options->app_id;
  cfg.app_version = options->app_version;
  cfg.app_build = EXT_HAS(ext, app_build) ? ext->app_build : NULL; /* 4.0.1: cleaned and copied by tf__client_open */
  cfg.storage_dir = own ? own : options->storage;
  cfg.language = options->language;
  cfg.on_consent = options->on_consent;
  cfg.user = options->user;
  cfg.debug_build = options->debug;
  cfg.on_log = options->on_log;
  cfg.log_user = options->user;
  cfg.trusted_key_hex = t_create_key;
  TfClient *c = NULL;
  Api *a = (Api *)calloc(1, sizeof *a);
  if (!cfg.storage_dir) tf__fail(TF_ERR_STORAGE_FAILED, "no storage folder was given and this user has no data folder");
  else if (!a) tf__fail(TF_ERR_ENGINE_FAILED, "out of memory");
  else c = tf__client_open(&cfg);
  free(own);
  if (!c) {
    free(a);
    tf__error_as(TF_ERR_STORAGE_FAILED);
    spin_lock();
    g_client = NULL;
    spin_unlock();
    return NULL;
  }
  tf_mutex_init(&a->lock);
  tf_mutex_init(&a->dl_lock);
  tf_mutex_init(&a->plock);
  tf_mutex_init(&a->upd_lock);
  tf_mutex_init(&a->ulock);
  tf_mutex_init(&a->alock);
  *tf__client_api_slot(c) = a;
  spin_lock();
  g_client = c;
  spin_unlock();
  if (!tf__client_no_timer && !tf_thread_start(&a->launch, launch_thread, c)) a->launch_on = 1;
  /* 4.0.5 (38.5 item 1): an owed download resumes now, on a thread of its own beside the launch thread */
  if (tf__client_resume_on && tf__store_owed(c) && !tf_thread_start(&a->resume, resume_thread, c)) a->resume_on = 1;
  tf__clear_error();
  return c;
}

void tf_client_destroy(TfClient *c) {
  if (!c) return;
  /* 4.0.2: a model key request in flight gets up to 3 s to finish, so the lease it brings is kept; then every request in
   * flight is cancelled */
  tf__pm_closing(c, TF_CLOSE_LEASE_S);
  Api *a = api(c);
  if (a) {
    /* the launch thread may be inside a request: it is abandoned, not waited for */
    tf__client_cancel_calls(c, 1);
    tf__http_cancel(&a->resume_cancel);
    tf__http_cancel(&a->upd_cancel); /* the update's download ends too */
    if (a->launch_on) tf_thread_join(a->launch);
    if (a->resume_on) tf_thread_join(a->resume); /* its download ends at the cancel and keeps its bytes (16.3) */
    tf_mutex_lock(&a->ulock);
    a->closing = 1; /* no kick starts a thread from here (the timer is stopped later, in tf__client_close) */
    if (a->upd_on) tf_thread_join(a->upd); /* 4.1.0: the update's work ends at the cancel (its window's put-back included) */
    a->upd_on = 0;
    tf_mutex_unlock(&a->ulock);
    api_lock(a);
    if (a->model) {
      /* a Model that outlives its Client keeps running, alone, with the Client's count of its holders (4.0.2) */
      tf__model_detach(a->model, a->refs);
      a->orphan = 1;
    }
    a->model = NULL;
    api_unlock(a);
  }
  /* 4.0.2: a call of the Model or its Session that still uses the Client ends before the Client goes */
  tf__client_wait_unheld(c);
  tf__client_close(c); /* stops the timer, sends what was counted, frees */
  if (a) {
    free(a->storage_json);
    free(a->diag_json);
    free(a->items_json);
    tf_mutex_destroy(&a->plock);
    tf_mutex_destroy(&a->alock);
    tf_mutex_destroy(&a->ulock);
    tf_mutex_destroy(&a->upd_lock);
    tf_mutex_destroy(&a->dl_lock);
    tf_mutex_destroy(&a->lock);
    free(a);
  }
  spin_lock();
  if (g_client == c) g_client = NULL;
  spin_unlock();
}

/* tests (tf40_tests lifetime): m as the Client's Model, given out `holders` times */
void tf__client_test_model(TfClient *c, TfModel *m, int holders) {
  Api *a = api(c);
  if (!a) return;
  api_lock(a);
  a->model = m;
  a->refs = holders;
  api_unlock(a);
}

/* tf_model_close of a Model the Client gave out: 1 while another holder remains (the Model stays open) */
/* a holder's close of the Model the Client gave out: 1 when other holders keep it, 0 for the last; -1 when it is not (or no
 * longer) the Client's: a destroy on another thread let it go while this close waited, and the Model's own count of its
 * holders, handed over then, decides */
int tf__client_model_release(TfClient *c, TfModel *m) {
  Api *a = api(c);
  if (!a) return -1;
  api_lock(a);
  int keep = -1;
  if (a->model == m) {
    keep = --a->refs > 0;
    if (!keep) a->model = NULL;
  }
  api_unlock(a);
  return keep;
}

/* tests only: the key tf_client_create gives the client for the signed config and the manifest */
TfClient *tf__client_create_with_key(const TfClientOptions *options, const char *trusted_key_hex) {
  return tf__client_create2_with_key(options, NULL, trusted_key_hex);
}
TfClient *tf__client_create2_with_key(const TfClientOptions *options, const TfClientOptionsExt *ext, const char *trusted_key_hex) {
  t_create_key = trusted_key_hex;
  TfClient *c = tf_client_create2(options, ext);
  t_create_key = NULL;
  return c;
}

/* 4.0.5 (API_40.md 37.5): the first ask of this process for a model (tf_client_model, tf_client_prefetch), timed to a model
 * ready to take or to its failure; one count per process, never a later ask */
double (*tf__ready_clock)(void);
static double ready_now(void) { return tf__ready_clock ? tf__ready_clock() : tf__now_s(); }
static volatile long g_ready_asked;
static int ready_first_ask(void) {
#ifdef _WIN32
  return InterlockedCompareExchange(&g_ready_asked, 1, 0) == 0;
#else
  return __sync_bool_compare_and_swap(&g_ready_asked, 0, 1);
#endif
}
void tf__ready_reset(void) { g_ready_asked = 0; } /* tests: as a new process */

TfModel *tf_client_model(TfClient *c, const TfModelOptions *options) {
  const int first_ask = c && ready_first_ask();
  const double t_ask = ready_now();
  Api *a = api(c);
  if (!a) {
    tf__raise(tf__null_handle("client"));
    return NULL;
  }
  tf__clear_error();
  /* 4.0.5: the call holds the Client to its end, so a tf_client_destroy on another thread (which ends the call's download
   * and waits for its locks) frees nothing the call still reads after them: the ready count, the downloads' lock */
  tf__client_hold(c);
  tf_mutex_lock(&a->dl_lock); /* 4.0.5 (38.5 item 7): a resume in flight is joined, never asked for again */
  api_lock(a);
  if (a->model) {
    /* the Model is open already: the same one, held once more */
    a->refs++;
    TfModel *m = a->model;
    api_unlock(a);
    tf_mutex_unlock(&a->dl_lock);
    if (first_ask) tf__client_count_ready(c, 1, ready_now() - t_ask);
    tf__client_unhold(c);
    return m;
  }
  TfFetch f;
  memset(&f, 0, sizeof f);
  f.version = options ? options->version : NULL;
  char dir[1024];
  TfModelOpen open;
  memset(&open, 0, sizeof open);
  TfModel *m = NULL;
  /* 4.1.0 (UPDATE_41.md 44.3): the first step of the app's open, before the build to open is chosen: a passed trial switches
   * (current.json written and confirmed); a trial whose lease is held or kept valid runs (no request); nothing of it is the
   * app's. The open then opens the build the outcome leaves current */
  tf__store_update_open(c, options ? options->threads : 0, options ? options->pin : 0);
  tf__app_call++; /* its failures reach the app and are reported there (24.1) */
  if (tf__store_fetch(c, &f, dir, sizeof dir, &open) == 0) {
    if (options) {
      open.threads = options->threads;
      open.pin = options->pin;
    }
    m = tf__model_open(dir, &open);
  }
  if (m) {
    a->model = m;
    a->refs = 1;
    tf__store_prune(c, tf_model_build(m)); /* builds a switch replaced (44.2 item 3: current.json names the build in use) */
  } else {
    fail(c, -1);
  }
  tf__app_call--;
  api_unlock(a);
  tf_mutex_unlock(&a->dl_lock);
  if (m && !tf__client_no_timer) tf__client_update_kick(c); /* 4.1.0: a new build's download beside it, on its own thread */
  if (first_ask) tf__client_count_ready(c, m != NULL, ready_now() - t_ask); /* 37.5: open, ready to take */
  tf__client_unhold(c);
  return m;
}

int tf_client_prefetch(TfClient *c, const TfPrefetchOptions *options) {
  tf__clear_error();
  Api *a = api(c);
  if (!a) return tf__fail(TF_ERR_INVALID_ARGUMENT, "no client");
  const int first_ask = ready_first_ask();
  const double t_ask = ready_now();
  TfFetch f;
  memset(&f, 0, sizeof f);
  if (options) {
    f.version = options->version;
    f.on_progress = options->on_progress;
    f.user = options->user;
  }
  char dir[1024];
  tf__client_hold(c); /* as tf_client_model's: a destroy on another thread waits for the call's end */
  dl_join(a, &f); /* 4.0.5 (38.5 item 7): a resume in flight is joined (its progress reported), never asked for again */
  api_lock(a);
  /* the failure is recorded on the Client before the lock is let go: a tf_client_destroy on another thread ends
   * a download in flight (3.1.3), waits for this lock and then frees the Client */
  tf__app_call++;
  const int rc = fail(c, tf__store_fetch(c, &f, dir, sizeof dir, NULL));
  tf__app_call--;
  api_unlock(a);
  tf_mutex_unlock(&a->dl_lock);
  /* 4.1.0 (44.2, 44.3): a new build beside the build in use: downloaded now, with no lease, and its trial in a window between
   * takes (the open, warm chunk and close while no model is open; else the next open's). Never the prefetch's error, and
   * never under a lock an app's open takes: an open meanwhile ends the window and waits only for a trial's local open, warm
   * chunk and close. When the update's thread runs, the prefetch does not wait for it: the thread runs once more, with the
   * config the prefetch fetched (its run may have begun with an older one), and the prefetch returns with its own work
   * done. Never once the destroy began (the Client's cancel, its closing) or while the files go (tf_client_remove_models):
   * tf__store_update looks at both stops itself */
  if (rc == 0) {
    if (tf_mutex_trylock(&a->upd_lock)) {
      if (!__atomic_load_n(&a->closing, __ATOMIC_SEQ_CST)) tf__store_update(c, 1);
      tf_mutex_unlock(&a->upd_lock);
    } else {
      tf_mutex_lock(&a->alock);
      __atomic_store_n(&a->upd_again, 1, __ATOMIC_SEQ_CST);
      const int ended = !__atomic_load_n(&a->upd_running, __ATOMIC_ACQUIRE);
      tf_mutex_unlock(&a->alock);
      if (ended) tf__client_update_kick(c); /* the thread had decided to end: another one runs the work */
    }
    tf__clear_error();
  }
  if (first_ask) tf__client_count_ready(c, rc == 0, ready_now() - t_ask); /* 37.5: the files in place */
  tf__client_unhold(c);
  return rc;
}

const char *tf_client_storage_json(TfClient *c) {
  tf__clear_error();
  Api *a = api(c);
  if (!a) {
    tf__fail(TF_ERR_INVALID_ARGUMENT, "no client");
    return NULL;
  }
  api_lock(a);
  free(a->storage_json);
  a->storage_json = tf__store_json(c, NULL, NULL);
  api_unlock(a);
  return a->storage_json;
}

int tf_client_remove_models(TfClient *c) {
  tf__clear_error();
  Api *a = api(c);
  if (!a) return tf__fail(TF_ERR_INVALID_ARGUMENT, "no client");
  /* 4.0.5 (38.3): removing the model files ends an owed download: a resume in flight is cancelled first. 4.1.0: and the
   * update's work (its download and install end at its stop); the files go only after it ended (upd_lock, taken before the
   * downloads' lock and the Api's, as nothing takes them the other way round) */
  tf__http_cancel(&a->resume_cancel);
  tf__http_cancel(&a->upd_cancel);
  tf__client_hold(c);
  /* the update's work ends at its stop (its download and install, its lease requests, the trial's open, the put-back's
   * request and the report are skipped once it is set); a stage already running is waited for at most
   * tf__remove_wait_s, then nothing is removed and the call says so (call again) */
  const double until = tf__now_s() + tf__remove_wait_s;
  int locked = 0;
  while (!(locked = tf_mutex_trylock(&a->upd_lock)) && tf__now_s() < until) tf__sleep_ms(20);
  if (!locked) {
    if (!tf__client_cancel_flag(c)[0]) {
      if (tf__remove_busy_test_hook) tf__remove_busy_test_hook(c);
      __atomic_store_n(&a->upd_cancel, 0, __ATOMIC_SEQ_CST);
      __atomic_store_n(&a->resume_cancel, 0, __ATOMIC_SEQ_CST); /* nothing was removed: an owed download may go on */
      /* a destroy that began meanwhile (it sets the Client's cancel before the others): its stops stand */
      if (tf__client_cancel_flag(c)[0]) {
        tf__http_cancel(&a->upd_cancel);
        tf__http_cancel(&a->resume_cancel);
      }
    }
    const int out = fail(c, tf__fail(TF_ERR_STORAGE_FAILED, "a model update is still ending its current step: call tf_client_remove_models again"));
    tf__client_unhold(c);
    return out;
  }
  tf_mutex_lock(&a->dl_lock);
  api_lock(a);
  const int rc = a->model ? tf__fail(TF_ERR_STORAGE_FAILED, "a Model of these files is open: close it first") : tf__store_remove(c);
  api_unlock(a);
  tf_mutex_unlock(&a->dl_lock);
  if (!tf__client_cancel_flag(c)[0]) __atomic_store_n(&a->upd_cancel, 0, __ATOMIC_SEQ_CST); /* the next update's work runs */
  tf_mutex_unlock(&a->upd_lock);
  const int out = fail(c, rc);
  tf__client_unhold(c);
  return out;
}

int tf_client_report_checks(TfClient *c, const char *rule, int checked, int flagged) {
  tf__clear_error();
  if (!api(c)) return tf__fail(TF_ERR_INVALID_ARGUMENT, "no client");
  /* refused input is a programming error and is never counted (SPEC 6.3) */
  if (!tf__rule_name_ok(rule))
    return fail(c, tf__fail(TF_ERR_INVALID_ARGUMENT, "rule %s is not a lower-case letter followed by at most 23 lower-case letters, digits or underscores",
                            rule ? rule : "(none)"));
  if (flagged < 0 || flagged > checked || checked > 100000)
    return fail(c, tf__fail(TF_ERR_INVALID_ARGUMENT, "checked %d and flagged %d are not 0 <= flagged <= checked <= 100000", checked, flagged));
  tf__client_count_checks(c, rule, checked, flagged); /* a 33rd rule of the day is dropped */
  return 0;
}

int tf_client_background(TfClient *c) {
  tf__clear_error();
  if (!api(c)) return tf__fail(TF_ERR_INVALID_ARGUMENT, "no client");
  tf__client_background(c); /* sends the telemetry counted so far; closes the recording that waits for a take */
  tf__sharing_background(c); /* an ask in hand goes (a card on screen is Not now: SHARE_ASK_40.md 20.6) */
  tf__clear_error();        /* a send that failed stays queued: not the app's error */
  return 0;
}

int tf_client_foreground(TfClient *c) {
  tf__clear_error();
  if (!api(c)) return tf__fail(TF_ERR_INVALID_ARGUMENT, "no client");
  tf__rep_foreground(1);
  /* portal changes apply within a minute of use: the config is asked again (a conditional request) */
  tf__client_refresh_config(c);
  tf__sharing_foreground(c); /* back after 30 minutes or more: a new app session (SHARE_ASK_40.md 20.2) */
  tf__clear_error();
  return 0;
}

/* ------------------------------------------------------------------ diagnose */

int tf__model_verify(TfModel *m, const char *context);
int tf__store_current(TfClient *c, char version[24], char build[41]);
int tf__client_answered(const TfClient *c);

int tf_client_diagnose(TfClient *c, TfDiagnosis *out) {
  tf__clear_error();
  Api *a = api(c);
  if (!a || !out) return tf__fail(TF_ERR_INVALID_ARGUMENT, "no client");
  memset(out, 0, sizeof *out);
  const int last = tf__last_raised(); /* the last error a public call raised in this process */
  /* the key: one request when this client has not heard from the server yet */
  if (strcmp(tf__client_config_state(c), "fresh") && !tf__client_stopped(c)) tf__client_refresh_config(c);
  tf__clear_error();
  api_lock(a);
  out->sdk_version = TF_SDK_VERSION;
  tf__client_check_latest(c);
  if (tf__client_latest(c)) {
    snprintf(a->d_latest, sizeof a->d_latest, "%s", tf__client_latest(c));
    out->sdk_latest = a->d_latest;
  }
  /* the key: refused with the server's reason, accepted once the server answered a request of this client, else
   * not known yet */
  out->key_accepted = -1;
  if (tf__client_stopped(c) && *tf__client_stop_code(c)) {
    const char *code = tf__client_stop_code(c);
    out->key_accepted = 0;
    snprintf(a->d_reason, sizeof a->d_reason, "%s",
             !strcmp(code, "invalid_key") || !strcmp(code, "unauthorized") ? "invalid_key" : !strcmp(code, "sdk_too_old") ? "sdk_too_old" : "server_rejected");
    out->key_reason = a->d_reason;
  } else if (tf__client_answered(c)) {
    out->key_accepted = 1;
  }
  out->config = tf__client_config_state(c);
  /* the model: the open one, else the build on disk, verified now (signature, every file of the context in force) */
  a->d_version[0] = a->d_build[0] = a->d_context[0] = 0;
  if (a->model) {
    snprintf(a->d_version, sizeof a->d_version, "%s", tf_model_version(a->model));
    snprintf(a->d_build, sizeof a->d_build, "%s", tf_model_build(a->model));
    tf__model_context_in_force(a->model, a->d_context, sizeof a->d_context);
    out->model_verified = 1;
  } else if (tf__store_current(c, a->d_version, a->d_build)) {
    char *dir = tf_path_join(tf__client_dir(c), "models"), *bd = dir ? tf_path_join(dir, a->d_build) : NULL;
    TfModelOpen o;
    memset(&o, 0, sizeof o);
    o.no_engine = 1;
    o.client = c; /* for the config's inference.context; nothing is fetched */
    o.trusted_key_hex = tf__client_model_key(c);
    o.want_version = a->d_version;
    o.want_build = a->d_build;
    TfModel *m = bd ? tf__model_open(bd, &o) : NULL;
    if (m) {
      tf__model_context_in_force(m, a->d_context, sizeof a->d_context);
      out->model_verified = tf__model_verify(m, a->d_context) == 0;
      tf_model_close(m);
    }
    tf__clear_error();
    free(bd);
    free(dir);
  }
  out->model_version = a->d_version[0] ? a->d_version : NULL;
  out->model_build = a->d_build[0] ? a->d_build : NULL;
  out->context = a->d_context[0] ? a->d_context : NULL;
  out->backend.kind = "cpu";
  out->backend.name = "cpu";
  out->backend.stage = "cpu";
  out->backend.reason = NULL;
  out->microphone = "none";
  char *storage = tf__store_json(c, &out->storage_models, &out->storage_sharing);
  out->last_error = last ? tf_error_name(last) : NULL;
  TfBuf b;
  tf_buf_init(&b);
  tf_buf_puts(&b, "{\"sdk\":{\"version\":\"" TF_SDK_VERSION "\",\"latest\":");
  if (out->sdk_latest) tf_buf_json_str(&b, out->sdk_latest);
  else tf_buf_puts(&b, "null");
  tf_buf_printf(&b, "},\"key\":{\"accepted\":%s,\"reason\":", out->key_accepted == 1 ? "true" : out->key_accepted == 0 ? "false" : "null");
  if (out->key_reason) tf_buf_json_str(&b, out->key_reason);
  else tf_buf_puts(&b, "null");
  tf_buf_printf(&b, "},\"config\":\"%s\",\"model\":", out->config);
  if (out->model_version) {
    tf_buf_puts(&b, "{\"version\":");
    tf_buf_json_str(&b, out->model_version);
    tf_buf_puts(&b, ",\"build\":");
    tf_buf_json_str(&b, out->model_build);
    tf_buf_printf(&b, ",\"verified\":%s}", out->model_verified ? "true" : "false");
  } else {
    tf_buf_puts(&b, "null");
  }
  tf_buf_puts(&b, ",\"context\":");
  if (out->context) tf_buf_json_str(&b, out->context);
  else tf_buf_puts(&b, "null");
  /* a Backend only with a model on the device */
  tf_buf_puts(&b, out->model_version ? ",\"backend\":{\"kind\":\"cpu\",\"name\":\"cpu\",\"stage\":\"cpu\",\"reason\":null}" : ",\"backend\":null");
  tf_buf_puts(&b, ",\"microphone\":\"none\",\"storage\":");
  tf_buf_puts(&b, storage ? storage : "{\"models\":[],\"sharingQueueBytes\":0}");
  tf_buf_puts(&b, ",\"lastError\":");
  if (out->last_error) tf_buf_json_str(&b, out->last_error);
  else tf_buf_puts(&b, "null");
  /* chunks come by callback here, so none waits and none is dropped; the kind of connection is not known */
  out->dropped_chunks = 0;
  out->connection = tf__connection_name(tf__connection());
  tf_buf_printf(&b, ",\"droppedChunks\":%d,\"connection\":\"%s\"", out->dropped_chunks, out->connection);
  /* 3.1.3: the protocol the last model request ran on. A record of this process, on this device: it is in no
   * telemetry and is not written to disk. In the JSON only: TfDiagnosis does not grow in a patch release (an
   * app built against an earlier 3.1 header hands in a struct of that header's size) */
  tf__client_download_protocol(c, a->d_protocol);
  tf_buf_puts(&b, ",\"downloadProtocol\":");
  if (a->d_protocol[0]) tf_buf_json_str(&b, a->d_protocol);
  else tf_buf_puts(&b, "null");
  /* 4.0: the protected model's state, without a key, a path or an identifier: which key store holds the install's
   * keys, whether the Core holds a valid lease and until when, and the Core's release */
  {
    TfPm *pm = tf__pm(c);
    qlc_lease_status ls;
    tf__pm_status(pm, &ls);
    long long grace_until = 0;
    const int in_grace = pm && !ls.stopped && !ls.valid && tf__pm_grace(pm, &grace_until);
    const char *lease = !pm                         ? "none"
                        : ls.stopped                  ? "stopped"
                        : ls.valid                    ? "valid"
                        : in_grace                    ? "grace" /* 18.4.7.1: expired, opened while Quran Lab cannot be reached */
                        : ls.has_lease                ? "expired"
                                                      : "none";
    tf_buf_printf(&b, ",\"protected\":{\"keyStore\":\"%s\",\"lease\":\"%s\",\"leaseExpires\":", tf__ikey_kind_name(tf__pm_ikey(pm)), lease);
    if (pm && ls.has_lease && ls.exp > 0) tf_buf_printf(&b, "%lld", (long long)ls.exp);
    else tf_buf_puts(&b, "null");
    /* contract sdk_4.0.0 DIAGNOSIS_40 (section 25): the class from the lease's flags bit 3 (18.4.6: accelerator
     * programs, the attested class: "attested", else "standard"), never from exp - iat (18.4.7.2: how long a lease
     * lasts is the server's to set); the refresh time; the grace's end (18.4.7.1) */
    const int held = pm && ls.has_lease && !ls.stopped && strcmp(lease, "none") != 0;
    int accel = -1;
    if (held) {
      tf__pm_lock(pm);
      accel = qlc_accel_allowed(tf__pm_core(pm));
      tf__pm_unlock(pm);
    }
    tf_buf_puts(&b, ",\"leaseClass\":");
    tf_buf_puts(&b, accel == 1 ? "\"attested\"" : accel == 0 ? "\"standard\"" : "null");
    tf_buf_puts(&b, ",\"refreshAfter\":");
    if (held && ls.refresh_after > 0) tf_buf_printf(&b, "%lld", (long long)ls.refresh_after);
    else tf_buf_puts(&b, "null");
    tf_buf_puts(&b, ",\"graceUntil\":");
    if (in_grace && grace_until > 0) tf_buf_printf(&b, "%lld", grace_until);
    else tf_buf_puts(&b, "null");
    tf_buf_puts(&b, ",\"core\":");
    tf_buf_json_str(&b, qlc_version());
    tf_buf_puts(&b, "}");
    tf__clear_error();
  }
  /* 4.0.1 (DIAGNOSIS_40.md 25.3, ENDPOINTS_40.md 28.7): the host each role's next request asks first, and the last
   * request of this process that found its first host unreachable; Quran Lab's hosts only, never a path or a key */
  {
    char *ep = tf__ep_diag_json(tf__client_endpoints(c));
    if (ep) {
      tf_buf_puts(&b, ",\"endpoints\":");
      tf_buf_puts(&b, ep);
    }
    free(ep);
  }
  tf_buf_puts(&b, "}");
  free(storage);
  free(a->diag_json);
  a->diag_json = tf_buf_take(&b);
  out->json = a->diag_json;
  api_unlock(a);
  return 0;
}

const char *tf_client_diagnose_json(TfClient *c) {
  TfDiagnosis d;
  return tf_client_diagnose(c, &d) == 0 ? d.json : NULL;
}

/* ------------------------------------------------------------------ the sharing queue as JSON */

const char *tf_sharing_items_json(TfClient *c) {
  tf__clear_error();
  Api *a = api(c);
  if (!a) {
    tf__fail(TF_ERR_INVALID_ARGUMENT, "no client");
    return NULL;
  }
  char *items = tf__sharing_outbox_json(c);
  api_lock(a);
  free(a->items_json);
  a->items_json = items;
  api_unlock(a);
  if (!items) tf__error_as(TF_ERR_STORAGE_FAILED);
  return items;
}
