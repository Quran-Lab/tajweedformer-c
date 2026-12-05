/* SDK 4.0.5, SPLIT_40.md section 35: two hosts for one model file. The decide of 35.6: a pure function of the events the
 * downloader feeds it (the file's request taken, bytes written, statuses, ends, ticks, the hash), which answers with
 * actions (start a range on a host, cut a request at a byte, resume a remainder, P, counts). No I/O and no clock of its
 * own: every time is the event's. A port, line for line, of the reference tools/split40.py `Split` of the contract (its
 * vectors, vectors/split_40.json, are replayed by tf40_tests split); where SPLIT_40.md's prose and the reference
 * differ, the reference decides. Each comment names the item of 35.5 it implements.
 *
 * The order of things matters where the reference depends on it, and is kept: requests in the order they were made
 * (Python's dict), the tick's stall check by id as text, the hosts of a verify by name, the first of equals in max().
 *
 * Fixed sizes instead of the reference's lists: at most TF_SPLIT_REQS requests (a file has its request, up to five
 * resumes, three host changes, two steals and the ranges a verify asks again), TF_SPLIT_HOSTS hosts, and samples
 * pruned to the window as the reference prunes them. Past a size the decide starts nothing more (the file's own
 * request still finishes it). */
#ifndef _CRT_SECURE_NO_WARNINGS
#define _CRT_SECURE_NO_WARNINGS
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "tf_internal.h"

const TfSplitConst tf__split_c = {500, 2000, 3000, 12000, 4LL << 20, 2000, 64000, 130, 2LL << 20, 4000, 2, 2, 3, 65536, 1800000};
static const int kGainX100[5] = {110, 130, 150, 200, 400};

enum { RQ_RUNNING, RQ_FAILED, RQ_DROPPED, RQ_CANCELLED, RQ_DONE };
enum { K_MAIN, K_RESUME, K_PROBE, K_MOVE, K_STEAL, K_REFETCH };
enum { PH_SINGLE, PH_SPLIT, PH_VERIFY, PH_DONE, PH_OVER };
enum { V_NONE, V_SERVER, V_PHONE };
#define TF_SPLIT_REQS 64
#define TF_SPLIT_HOSTS 16
#define TF_SPLIT_SAMPLES 64
#define TF_SPLIT_PIECES 64

typedef struct {
  long long t, v;
} Sample;
typedef struct {
  char id[TF_SPLIT_ID];
  char host[TF_EP_HOST];
  long long lo, stop, pos, status_t, last_t, end_t; /* status_t and end_t: -1 for none */
  int state, kind;
  Sample s[TF_SPLIT_SAMPLES];
  int ns;
} Req;
typedef struct {
  char host[TF_EP_HOST];
  long long cum;
  Sample s[TF_SPLIT_SAMPLES];
  int ns;
} HostCum;
typedef struct {
  long long lo, end;
  char host[TF_EP_HOST];
} Piece;

struct TfSplit {
  long long S;
  char order[TF_EP_MAX][TF_EP_HOST];
  int n_order;
  char no_helper[TF_EP_MAX][TF_EP_HOST];
  int n_no_helper;
  int on;
  TfSplitMem *mem;
  char conn[16];
  Req r[TF_SPLIT_REQS];
  int nr;
  int main, probe; /* indexes into r, -1 for none */
  int phase;
  HostCum hc[TF_SPLIT_HOSTS];
  int nhc;
  struct {
    char host[TF_EP_HOST];
    const char *why;
  } out[TF_SPLIT_HOSTS];
  int nout;
  int changes, steals, verdict;
  long long a_before;
  int would;
  long long pending[TF_SPLIT_PIECES][2];
  int npending;
  Piece pieces[TF_SPLIT_PIECES];
  int npieces;
  long long verify_q[TF_SPLIT_PIECES][2];
  int nverify;
  char verify_host[TF_EP_HOST];
  char verify_bad[TF_SPLIT_HOSTS][TF_EP_HOST];
  int nverify_bad;
  int waiting; /* index of a finished range whose host waits to steal, -1 for none */
  int n;       /* the decide's own ids s1, s2, ... */
  /* the actions of the event in hand */
  TfSplitAct *acts;
  int nacts, maxacts;
};

/* ------------------------------------------------------------------ helpers */
static long long align_down(const TfSplit *d, long long x) {
  (void)d;
  return x - (x % tf__split_c.align);
}
static long long align_up(const TfSplit *d, long long x) {
  (void)d;
  const long long r = x % tf__split_c.align;
  return r == 0 ? x : x + tf__split_c.align - r;
}
int tf__split_gain_bucket(long long ratio_x100) {
  for (int i = 0; i < 5; ++i)
    if (ratio_x100 < kGainX100[i]) return i;
  return 5;
}
static long long lmax(long long a, long long b) { return a > b ? a : b; }
static Req *req_get(TfSplit *d, const char *id) {
  for (int i = 0; id && i < d->nr; ++i)
    if (!strcmp(d->r[i].id, id)) return &d->r[i];
  return NULL;
}
/* a request made (an existing id is replaced where it stands, as a Python dict keeps its place) */
static int req_put(TfSplit *d, const char *id, const char *host, long long lo, long long stop, int kind, long long t, long long status_t) {
  Req *r = req_get(d, id);
  if (!r) {
    if (d->nr >= TF_SPLIT_REQS) return -1;
    r = &d->r[d->nr++];
  }
  memset(r, 0, sizeof *r);
  snprintf(r->id, sizeof r->id, "%s", id);
  snprintf(r->host, sizeof r->host, "%s", host);
  r->lo = r->pos = lo;
  r->stop = stop;
  r->kind = kind;
  r->status_t = status_t;
  r->last_t = status_t < 0 ? t : status_t;
  r->state = RQ_RUNNING;
  r->end_t = -1;
  return (int)(r - d->r);
}
static int running_n(const TfSplit *d) {
  int n = 0;
  for (int i = 0; i < d->nr; ++i) n += d->r[i].state == RQ_RUNNING;
  return n;
}
static int running_on(const TfSplit *d, const char *host, int except) {
  for (int i = 0; i < d->nr; ++i)
    if (i != except && d->r[i].state == RQ_RUNNING && (!host || !strcmp(d->r[i].host, host))) return 1;
  return 0;
}
static HostCum *hc_get(TfSplit *d, const char *host, int add) {
  for (int i = 0; i < d->nhc; ++i)
    if (!strcmp(d->hc[i].host, host)) return &d->hc[i];
  if (!add || d->nhc >= TF_SPLIT_HOSTS) return NULL;
  HostCum *h = &d->hc[d->nhc++];
  memset(h, 0, sizeof *h);
  snprintf(h->host, sizeof h->host, "%s", host);
  return h;
}
static void hc_add(TfSplit *d, const char *host, long long n) {
  HostCum *h = hc_get(d, host, 1);
  if (h) h->cum += n;
}
static const char *out_get(const TfSplit *d, const char *host) {
  for (int i = 0; i < d->nout; ++i)
    if (!strcmp(d->out[i].host, host)) return d->out[i].why;
  return NULL;
}
static void out_set(TfSplit *d, const char *host, const char *why) { /* setdefault */
  if (out_get(d, host) || d->nout >= TF_SPLIT_HOSTS) return;
  snprintf(d->out[d->nout].host, sizeof d->out[d->nout].host, "%s", host);
  d->out[d->nout++].why = why;
}
static int mem_bad(const TfSplitMem *m, const char *host) {
  for (int i = 0; i < m->n_bad; ++i)
    if (!strcmp(m->bad[i], host)) return 1;
  return 0;
}
static void mem_add_bad(TfSplitMem *m, const char *host) {
  if (mem_bad(m, host) || m->n_bad >= TF_SPLIT_MEM_BAD) return;
  snprintf(m->bad[m->n_bad++], TF_EP_HOST, "%s", host);
}
static const char *mem_winner(const TfSplitMem *m, const char *conn) {
  for (int i = 0; i < m->n_winner; ++i)
    if (!strcmp(m->winner[i].conn, conn)) return m->winner[i].host;
  return NULL;
}
static void mem_set_winner(TfSplitMem *m, const char *conn, const char *host) {
  int i = 0;
  while (i < m->n_winner && strcmp(m->winner[i].conn, conn)) ++i;
  if (i == m->n_winner) {
    if (m->n_winner >= TF_SPLIT_MEM_CONN) return;
    m->n_winner++;
    snprintf(m->winner[i].conn, sizeof m->winner[i].conn, "%s", conn);
  }
  snprintf(m->winner[i].host, sizeof m->winner[i].host, "%s", host);
}
static long long mem_pb(const TfSplitMem *m, const char *conn) {
  for (int i = 0; i < m->n_pb; ++i)
    if (!strcmp(m->pb[i].conn, conn)) return m->pb[i].until;
  return 0;
}
static void mem_set_pb(TfSplitMem *m, const char *conn, long long until) {
  int i = 0;
  while (i < m->n_pb && strcmp(m->pb[i].conn, conn)) ++i;
  if (i == m->n_pb) {
    if (m->n_pb >= TF_SPLIT_MEM_CONN) return;
    m->n_pb++;
    snprintf(m->pb[i].conn, sizeof m->pb[i].conn, "%s", conn);
  }
  m->pb[i].until = until;
}
static int in_list(char (*l)[TF_EP_HOST], int n, const char *h) {
  for (int i = 0; i < n; ++i)
    if (!strcmp(l[i], h)) return 1;
  return 0;
}
static void sample_push(Sample *s, int *ns, long long t, long long v) {
  if (*ns >= TF_SPLIT_SAMPLES) { /* never with ticks at the reference's pace: the oldest goes */
    memmove(s, s + 1, sizeof(Sample) * (TF_SPLIT_SAMPLES - 1));
    (*ns)--;
  }
  s[*ns].t = t;
  s[*ns].v = v;
  (*ns)++;
  /* keep what a window can still need */
  while (*ns > 2 && s[1].t <= t - tf__split_c.window_ms - tf__split_c.tick_ms) {
    memmove(s, s + 1, sizeof(Sample) * (size_t)(*ns - 1));
    (*ns)--;
  }
}

/* ------------------------------------------------------------------ actions */
static TfSplitAct *act(TfSplit *d, int type) {
  if (d->nacts >= d->maxacts) return NULL;
  TfSplitAct *a = &d->acts[d->nacts++];
  memset(a, 0, sizeof *a);
  a->type = type;
  return a;
}
static int start(TfSplit *d, long long t, const char *host, long long lo, long long end, int kind) {
  char id[TF_SPLIT_ID], h[TF_EP_HOST];
  snprintf(h, sizeof h, "%s", host); /* host may point into a request that req_put rewrites */
  snprintf(id, sizeof id, "s%d", d->n + 1);
  const int at = req_put(d, id, h, lo, end, kind, t, -1);
  if (at < 0) return -1;
  d->n++;
  TfSplitAct *a = act(d, TF_SA_START);
  if (a) {
    snprintf(a->id, sizeof a->id, "%s", id);
    snprintf(a->host, sizeof a->host, "%s", h);
    a->lo = lo;
    a->end = end;
  }
  return at;
}
static void cut(TfSplit *d, Req *r, long long at) {
  r->stop = at;
  TfSplitAct *a = act(d, TF_SA_CUT);
  if (a) {
    snprintf(a->id, sizeof a->id, "%s", r->id);
    a->at = at;
  }
}
static void count(TfSplit *d, const char *field, const char *host, long long n) {
  TfSplitAct *a = act(d, TF_SA_COUNT);
  if (a) {
    a->what = field;
    snprintf(a->host, sizeof a->host, "%s", host);
    a->n = n;
  }
}

/* ------------------------------------------------------------------ rates (35.5 item 1) */
/* bytes a second on `host` over the last window, from the newest sample at or before t - WINDOW not older than `since`;
 * -1 without one */
static long long rate_host(TfSplit *d, const char *host, long long t, long long since) {
  HostCum *h = hc_get(d, host, 0);
  if (!h) return -1;
  const Sample *best = NULL;
  for (int i = 0; i < h->ns; ++i)
    if (since <= h->s[i].t && h->s[i].t <= t - tf__split_c.window_ms) best = &h->s[i];
  if (!best) return -1;
  return (h->cum - best->v) * 1000 / lmax(1, t - best->t);
}
/* the same for one request; without a window yet, its average since its status */
static long long rate_req(const Req *r, long long t) {
  const Sample *best = NULL;
  for (int i = 0; i < r->ns; ++i)
    if (r->status_t + tf__split_c.warmup_ms <= r->s[i].t && r->s[i].t <= t - tf__split_c.window_ms) best = &r->s[i];
  if (best) return (r->pos - best->v) * 1000 / lmax(1, t - best->t);
  return (r->pos - r->lo) * 1000 / lmax(1, t - r->status_t);
}

/* 35.5 item 10: who may be B. The winner remembered for the connection type while it is in the order, then the order */
static const char *pick(TfSplit *d, const char *avoid) {
  const char *cands[TF_EP_MAX + 1];
  int nc = 0;
  const char *w = mem_winner(d->mem, d->conn);
  const int has_w = w && in_list(d->order, d->n_order, w);
  if (has_w) cands[nc++] = w;
  for (int i = 0; i < d->n_order; ++i)
    if (!has_w || strcmp(d->order[i], w)) cands[nc++] = d->order[i];
  for (int i = 0; i < nc; ++i) {
    const char *h = cands[i];
    if ((avoid && !strcmp(h, avoid)) || running_on(d, h, -1) || in_list(d->no_helper, d->n_no_helper, h) || out_get(d, h) || mem_bad(d->mem, h))
      continue;
    return h;
  }
  return NULL;
}

/* ------------------------------------------------------------------ what goes back (35.5 items 7 to 9) */
static void steal(TfSplit *d, long long t, int fin);
static void reassign(TfSplit *d, long long t) {
  if (!d->npending) return;
  Req *w = d->waiting >= 0 ? &d->r[d->waiting] : NULL;
  if (w && !running_on(d, w->host, -1)) {
    /* a host that finished its range and waits to steal takes what went back */
    d->waiting = -1;
    const long long lo = d->pending[0][0], end = d->pending[0][1];
    memmove(d->pending, d->pending + 1, sizeof d->pending[0] * (size_t)--d->npending);
    start(d, t, w->host, lo, end, K_MOVE);
    return;
  }
  if (running_n(d)) return; /* the host that finishes next takes it */
  const long long lo = d->pending[0][0], end = d->pending[0][1];
  memmove(d->pending, d->pending + 1, sizeof d->pending[0] * (size_t)--d->npending);
  TfSplitAct *a = act(d, TF_SA_RESUME);
  if (a) {
    a->lo = lo;
    a->end = end;
  }
}
static void add_piece(TfSplit *d, const Req *r) {
  if (r->pos <= r->lo || d->npieces >= TF_SPLIT_PIECES) return;
  d->pieces[d->npieces].lo = r->lo;
  d->pieces[d->npieces].end = r->pos;
  size_t hn = strlen(r->host);
  if (hn >= TF_EP_HOST) hn = TF_EP_HOST - 1;
  memcpy(d->pieces[d->npieces].host, r->host, hn);
  d->pieces[d->npieces].host[hn] = 0;
  d->npieces++;
}
/* a range of ours ended before its stop: what is left, from `frm` to `end` (its stop when end < 0), goes back */
static void lost(TfSplit *d, long long t, int ri, long long frm, long long end) {
  Req *r = &d->r[ri];
  add_piece(d, r);
  const long long lo = lmax(frm, r->pos);
  if (end < 0) end = r->stop;
  if (lo >= end) return;
  if (d->phase == PH_SPLIT && ri == d->probe) {
    Req *m = d->main >= 0 ? &d->r[d->main] : NULL;
    if (m && m->state == RQ_RUNNING && lo == m->stop) {
      /* 35.5 item 8: nothing of the tail was written by the second host: the first goes on to its end */
      cut(d, m, end);
      d->phase = PH_SINGLE;
      d->probe = -1;
      d->verdict = V_NONE;
      return;
    }
    if (m && m->state == RQ_RUNNING && d->changes < tf__split_c.max_host_changes) {
      char avoid[TF_EP_HOST];
      snprintf(avoid, sizeof avoid, "%s", r->host);
      const char *h = pick(d, avoid);
      if (h) {
        char hh[TF_EP_HOST];
        snprintf(hh, sizeof hh, "%s", h);
        d->changes++;
        d->probe = start(d, t, hh, lo, end, K_PROBE);
        count(d, "probes", hh, 1);
        return;
      }
    }
  }
  if (d->npending < TF_SPLIT_PIECES) {
    d->pending[d->npending][0] = lo;
    d->pending[d->npending][1] = end;
    d->npending++;
  }
  reassign(d, t);
}
/* 35.5 item 7: a range cut at its byte for slowness (a stall, or under the floor); what is left goes back */
static void drop(TfSplit *d, long long t, int ri) {
  Req *r = &d->r[ri];
  out_set(d, r->host, "slow");
  count(d, "slow_switches", r->host, 1);
  r->state = RQ_DROPPED;
  const long long end = r->stop;
  cut(d, r, r->pos);
  lost(d, t, ri, r->pos, end);
}

/* ------------------------------------------------------------------ the verdict (35.5 item 5) */
static void verdict(TfSplit *d, long long t, int end_of_probe) {
  Req *p = &d->r[d->probe], *a = &d->r[d->main];
  long long ra, rb;
  if (end_of_probe) {
    rb = (p->pos - p->lo) * 1000 / lmax(1, t - p->status_t);
    ra = rate_host(d, a->host, t, a->status_t + tf__split_c.warmup_ms);
    if (ra < 0) ra = (a->pos - a->lo) * 1000 / lmax(1, t - a->status_t);
  } else {
    const long long since = p->status_t + tf__split_c.warmup_ms;
    ra = rate_host(d, a->host, t, since);
    rb = rate_host(d, p->host, t, since);
    if (ra < 0) ra = 0;
    if (rb < 0) rb = 0;
  }
  long long ratio = (ra + rb) * 100 / lmax(1, d->a_before);
  if (ratio > 9999) ratio = 9999;
  count(d, "gain", a->host, tf__split_gain_bucket(ratio));
  if (ratio >= tf__split_c.gain_min_x100) {
    d->verdict = V_SERVER;
    const char *faster = rb > ra ? p->host : a->host;
    mem_set_winner(d->mem, d->conn, faster);
    TfSplitAct *x = act(d, TF_SA_VERDICT);
    if (x) {
      x->what = "server_bound";
      x->n = ratio;
    }
    x = act(d, TF_SA_P);
    if (x) snprintf(x->host, sizeof x->host, "%s", faster);
  } else {
    d->verdict = V_PHONE;
    mem_set_pb(d->mem, d->conn, t + tf__split_c.phone_bound_ms);
    TfSplitAct *x = act(d, TF_SA_VERDICT);
    if (x) {
      x->what = "phone_bound";
      x->n = ratio;
    }
  }
}

/* ------------------------------------------------------------------ the end game (35.5 item 6) */
static void steal(TfSplit *d, long long t, int fin) {
  d->waiting = -1;
  Req *f = &d->r[fin];
  int oi = -1;
  for (int i = 0; i < d->nr && oi < 0; ++i)
    if (d->r[i].state == RQ_RUNNING && strcmp(d->r[i].host, f->host)) oi = i;
  if (oi < 0 || d->verdict == V_PHONE || d->steals >= tf__split_c.max_steals) return;
  Req *o = &d->r[oi];
  const long long left = o->stop - o->pos;
  if (left < tf__split_c.steal_min) return;
  if (o->status_t < 0 || t < o->status_t + tf__split_c.warmup_ms) {
    /* a range without its status, or still in its warm-up, has no rate that says anything: the finished host waits,
     * and the steal is decided at the first tick after the warm-up */
    d->waiting = fin;
    return;
  }
  const long long rs = rate_req(o, t);
  if (rs > 0 && left * 1000 < tf__split_c.steal_eta_min_ms * rs) return;
  const long long rf = rate_req(f, f->end_t >= 0 ? f->end_t : t);
  long long y;
  if (rs < tf__split_c.floor_bps) {
    y = o->pos;
  } else {
    const long long x = left * rf / (rf + rs);
    y = align_up(d, o->stop - x);
    if (y <= o->pos) y = o->pos;
    if (o->stop - y < tf__split_c.align) return;
  }
  const long long end = o->stop;
  cut(d, o, y);
  if (y == o->pos) count(d, "slow_switches", o->host, 1);
  d->steals++;
  char h[TF_EP_HOST];
  snprintf(h, sizeof h, "%s", f->host);
  start(d, t, h, y, end, K_STEAL);
}

/* ------------------------------------------------------------------ slow, and the cut (35.5 items 2 to 4) */
static void trigger(TfSplit *d, long long t) {
  if (d->main < 0) return;
  Req *m = &d->r[d->main];
  if (m->state != RQ_RUNNING || m->status_t < 0) return;
  const long long left = d->S - m->pos;
  if (left < tf__split_c.left_min || t < m->status_t + tf__split_c.warmup_ms) return;
  enum { W_NONE, W_STALL, W_FLOOR, W_ETA } why = W_NONE;
  long long r = -1;
  if (t - m->last_t >= tf__split_c.stall_ms) {
    why = W_STALL;
  } else if (t >= m->status_t + tf__split_c.warmup_ms + tf__split_c.window_ms) {
    r = rate_host(d, m->host, t, m->status_t + tf__split_c.warmup_ms);
    if (r < 0) return;
    if (r < tf__split_c.floor_bps) why = W_FLOOR;
    else if (left * 1000 >= tf__split_c.eta_min_ms * r) why = W_ETA;
  }
  if (why == W_NONE) return;
  if (!d->would) {
    d->would = 1;
    count(d, "would_probe", m->host, 1);
  }
  if (!d->on) return;
  if (mem_pb(d->mem, d->conn) > t) return;
  if (d->changes >= tf__split_c.max_host_changes) return;
  const char *b0 = pick(d, m->host);
  if (!b0) return;
  char b[TF_EP_HOST];
  snprintf(b, sizeof b, "%s", b0);
  d->changes++;
  if (why == W_ETA) {
    const long long mid = align_down(d, m->pos + left / 2);
    d->a_before = r;
    cut(d, m, mid);
    d->probe = start(d, t, b, mid, d->S, K_PROBE);
    count(d, "probes", b, 1);
    d->phase = PH_SPLIT;
  } else {
    /* 34.5's cut: this host is left for slowness, the file goes on from its byte on the next */
    out_set(d, m->host, "slow");
    count(d, "slow_switches", m->host, 1);
    const long long at = m->pos;
    cut(d, m, at);
    const int mi = start(d, t, b, at, d->S, K_MOVE);
    if (mi >= 0) d->main = mi;
  }
}

/* ------------------------------------------------------------------ the events */
static void verify_next(TfSplit *d, long long t) {
  if (!d->nverify) return;
  const long long lo = d->verify_q[0][0], end = d->verify_q[0][1];
  memmove(d->verify_q, d->verify_q + 1, sizeof d->verify_q[0] * (size_t)--d->nverify);
  start(d, t, d->verify_host, lo, end, K_REFETCH);
}
static int cmp_id(const void *a, const void *b) { return strcmp(((const Req *const *)a)[0]->id, ((const Req *const *)b)[0]->id); }
static int cmp_range(const void *a, const void *b) {
  const long long *x = (const long long *)a, *y = (const long long *)b;
  return x[0] != y[0] ? (x[0] < y[0] ? -1 : 1) : x[1] != y[1] ? (x[1] < y[1] ? -1 : 1) : 0;
}
static int cmp_host(const void *a, const void *b) { return strcmp((const char *)a, (const char *)b); }

static void ev_tick(TfSplit *d, long long t) {
  for (int i = 0; i < d->nhc; ++i) sample_push(d->hc[i].s, &d->hc[i].ns, t, d->hc[i].cum);
  for (int i = 0; i < d->nr; ++i)
    if (d->r[i].state == RQ_RUNNING && d->r[i].status_t >= 0) sample_push(d->r[i].s, &d->r[i].ns, t, d->r[i].pos);
  if (d->phase == PH_SINGLE) {
    trigger(d, t);
  } else if (d->phase == PH_SPLIT) {
    Req *run[TF_SPLIT_REQS];
    int nrun = 0;
    for (int i = 0; i < d->nr; ++i)
      if (d->r[i].state == RQ_RUNNING) run[nrun++] = &d->r[i];
    qsort(run, (size_t)nrun, sizeof run[0], cmp_id);
    for (int k = 0; k < nrun; ++k) {
      Req *r = run[k];
      const int ri = (int)(r - d->r);
      if (r->status_t >= 0 && t >= r->status_t + tf__split_c.warmup_ms && t - r->last_t >= tf__split_c.stall_ms && r->pos < r->stop &&
          running_on(d, NULL, ri))
        drop(d, t, ri);
    }
    Req *p = d->probe >= 0 ? &d->r[d->probe] : NULL;
    if (d->phase == PH_SPLIT && p && p->state == RQ_RUNNING && p->status_t >= 0 && d->verdict == V_NONE &&
        t >= p->status_t + tf__split_c.warmup_ms + tf__split_c.window_ms)
      verdict(d, t, 0);
    reassign(d, t);
    if (d->phase == PH_SPLIT && d->waiting >= 0 && !running_on(d, d->r[d->waiting].host, -1)) steal(d, t, d->waiting);
  }
}
static void ev_end(TfSplit *d, long long t, const char *id, const char *how) {
  Req *r = req_get(d, id);
  if (!r || r->state != RQ_RUNNING) return;
  const int ri = (int)(r - d->r);
  if (!strcmp(how, "cancelled")) {
    r->state = RQ_CANCELLED;
    d->phase = PH_OVER;
    return;
  }
  if (!strcmp(how, "broken") || (r->pos < r->stop && d->phase != PH_VERIFY)) {
    /* broken, or ended short of its cut without saying so: it is broken */
    r->state = RQ_FAILED;
    out_set(d, r->host, "unreachable");
    lost(d, t, ri, r->pos, -1);
    return;
  }
  r->state = RQ_DONE;
  r->end_t = t;
  add_piece(d, r);
  if (d->phase == PH_VERIFY) {
    verify_next(d, t);
    return;
  }
  if (d->phase == PH_SPLIT && ri == d->probe && d->verdict == V_NONE) verdict(d, t, 1);
  if (r->kind == K_MOVE && !running_n(d) && !d->npending) {
    TfSplitAct *a = act(d, TF_SA_P);
    if (a) snprintf(a->host, sizeof a->host, "%s", r->host);
  }
  if (d->npending) {
    const long long lo = d->pending[0][0], end = d->pending[0][1];
    memmove(d->pending, d->pending + 1, sizeof d->pending[0] * (size_t)--d->npending);
    start(d, t, r->host, lo, end, K_MOVE);
    return;
  }
  steal(d, t, ri);
}
static void ev_hash(TfSplit *d, long long t, int ok) {
  if (ok) {
    if (d->phase == PH_VERIFY) {
      qsort(d->verify_bad, (size_t)d->nverify_bad, TF_EP_HOST, cmp_host);
      for (int i = 0; i < d->nverify_bad; ++i) {
        count(d, "bad_body", d->verify_bad[i], 1);
        mem_add_bad(d->mem, d->verify_bad[i]);
      }
    }
    d->phase = PH_DONE;
    return;
  }
  /* the bytes each host brought, the hosts in the order of their first piece */
  char hosts[TF_SPLIT_HOSTS][TF_EP_HOST];
  long long bytes[TF_SPLIT_HOSTS];
  int nh = 0;
  for (int i = 0; i < d->npieces; ++i) {
    int k = 0;
    while (k < nh && strcmp(hosts[k], d->pieces[i].host)) ++k;
    if (k == nh) {
      if (nh >= TF_SPLIT_HOSTS) continue;
      snprintf(hosts[nh], TF_EP_HOST, "%s", d->pieces[i].host);
      bytes[nh++] = 0;
    }
    bytes[k] += d->pieces[i].end - d->pieces[i].lo;
  }
  if (d->phase == PH_VERIFY || nh < 2) {
    const char *bad = d->phase == PH_VERIFY ? d->verify_host : nh ? hosts[0] : NULL;
    if (bad && *bad) {
      count(d, "bad_body", bad, 1);
      mem_add_bad(d->mem, bad);
    }
    act(d, TF_SA_RESTART);
    d->phase = PH_OVER;
    return;
  }
  /* 35.7 item 3: the host that brought the most bytes is asked for the others' ranges (the first piece's host wins a tie) */
  const char *first = d->pieces[0].host;
  int maj = 0;
  for (int k = 1; k < nh; ++k) {
    const int kf = !strcmp(hosts[k], first), mf = !strcmp(hosts[maj], first);
    if (bytes[k] > bytes[maj] || (bytes[k] == bytes[maj] && kf > mf)) maj = k;
  }
  snprintf(d->verify_host, sizeof d->verify_host, "%s", hosts[maj]);
  d->nverify_bad = 0;
  for (int k = 0; k < nh; ++k)
    if (k != maj) {
      const size_t hn = strlen(hosts[k]) < TF_EP_HOST ? strlen(hosts[k]) : TF_EP_HOST - 1;
      memcpy(d->verify_bad[d->nverify_bad], hosts[k], hn);
      d->verify_bad[d->nverify_bad++][hn] = 0;
    }
  d->nverify = 0;
  for (int i = 0; i < d->npieces; ++i)
    if (strcmp(d->pieces[i].host, d->verify_host) && d->nverify < TF_SPLIT_PIECES) {
      d->verify_q[d->nverify][0] = d->pieces[i].lo;
      d->verify_q[d->nverify][1] = d->pieces[i].end;
      d->nverify++;
    }
  qsort(d->verify_q, (size_t)d->nverify, sizeof d->verify_q[0], cmp_range);
  d->phase = PH_VERIFY;
  verify_next(d, t);
}

int tf__split_event(TfSplit *d, const TfSplitEv *ev, TfSplitAct *acts, int max) {
  if (!d || !ev) return 0;
  d->acts = acts;
  d->nacts = 0;
  d->maxacts = acts ? max : 0;
  const long long t = ev->t;
  if ((d->phase == PH_DONE || d->phase == PH_OVER) && ev->kind != TF_SE_HASH) return 0;
  switch (ev->kind) {
  case TF_SE_MAIN: {
    /* the file's own request (no Range, or 16.2's bytes=lo-) was taken on `host` */
    const int at = req_put(d, ev->id, ev->host, ev->lo, d->S, K_MAIN, t, t);
    if (at >= 0) d->main = at;
    d->phase = PH_SINGLE;
    break;
  }
  case TF_SE_REQ: {
    /* a range the SDK sent for a resume action (16.2's pause and host) was taken */
    const int at = req_put(d, ev->id, ev->host, ev->lo, ev->end, K_RESUME, t, t);
    if (at >= 0 && !running_on(d, NULL, at)) {
      d->main = at;
      d->phase = PH_SINGLE;
    }
    break;
  }
  case TF_SE_HOST_OUT:
    out_set(d, ev->host, !strcmp(ev->why ? ev->why : "", "held") ? "held" : "unreachable");
    break;
  case TF_SE_LANE:
    hc_add(d, ev->host, ev->n);
    break;
  case TF_SE_BYTES: {
    Req *r = req_get(d, ev->id);
    if (!r) break;
    r->pos += ev->n;
    r->last_t = t;
    hc_add(d, r->host, ev->n);
    break;
  }
  case TF_SE_STATUS: {
    Req *r = req_get(d, ev->id);
    if (!r) break;
    const char *k = ev->why ? ev->why : "";
    if (!strcmp(k, "taken")) {
      r->status_t = t;
      r->last_t = t;
      break;
    }
    r->state = RQ_FAILED;
    if (!strcmp(k, "refusal")) {
      act(d, TF_SA_REFUSED);
      d->phase = PH_OVER;
      break;
    }
    out_set(d, r->host, !strcmp(k, "ignored") ? "ignored" : !strcmp(k, "slow_down") ? "held" : "unreachable");
    lost(d, t, (int)(r - d->r), r->lo, -1);
    break;
  }
  case TF_SE_END:
    ev_end(d, t, ev->id, ev->why ? ev->why : "done");
    break;
  case TF_SE_TICK:
    ev_tick(d, t);
    break;
  case TF_SE_HASH:
    ev_hash(d, t, ev->ok);
    break;
  }
  return d->nacts;
}

TfSplit *tf__split_new(long long size, char (*order)[TF_EP_HOST], int n_order, char (*no_helper)[TF_EP_HOST], int n_no_helper, int share_on,
                       TfSplitMem *mem, const char *conn) {
  TfSplit *d = (TfSplit *)calloc(1, sizeof *d);
  if (!d || !mem) {
    free(d);
    return NULL;
  }
  d->S = size;
  for (int i = 0; i < n_order && i < TF_EP_MAX; ++i) snprintf(d->order[d->n_order++], TF_EP_HOST, "%s", order[i]);
  for (int i = 0; i < n_no_helper && i < TF_EP_MAX; ++i) snprintf(d->no_helper[d->n_no_helper++], TF_EP_HOST, "%s", no_helper[i]);
  d->on = share_on != 0;
  d->mem = mem;
  snprintf(d->conn, sizeof d->conn, "%s", conn ? conn : "other");
  d->main = d->probe = d->waiting = -1;
  d->phase = PH_SINGLE;
  return d;
}
void tf__split_free(TfSplit *d) { free(d); }

/* ------------------------------------------------------------------ 34.4 the second request: whose status decides */
void tf__hedge_init(TfHedgeState *h) {
  h->decided = -1;
  h->outcome = TF_HEDGE_UNREACHABLE;
  h->over[0] = h->over[1] = 0;
}
int tf__hedge_status(TfHedgeState *h, int side, int cls) {
  if (h->decided >= 0 || side < 0 || side > 1) return 0;
  if (cls == TF_HEDGE_UNREACHABLE) {
    h->over[side] = 1; /* that request is over; the other goes on and decides in turn */
    return 0;
  }
  h->decided = side;
  h->outcome = cls;
  return 1;
}

/* ------------------------------------------------------------------ 35.2 the switch */
void tf__split_switch_parse(const TfJson *f, TfSplitSwitch *out) {
  memset(out, 0, sizeof *out);
  if (!f || f->type != TJ_OBJ) return; /* absent or malformed: share 0, no host named */
  const TfJson *s = tf_json_get(f, "share");
  if (tf_json_is_int(s) && s->num >= 0 && s->num <= 100) out->share = (int)s->num;
  const TfJson *nh = tf_json_get(f, "no_helper");
  for (int i = 0; nh && nh->type == TJ_ARR && i < nh->n && out->n_no_helper < TF_EP_MAX; ++i) {
    const char *h = tf_json_str(&nh->kids[i]);
    if (!h || !tf__ep_host_allowed(h, strlen(h))) continue; /* an entry off the allow-list (28.1) is dropped */
    char l[TF_EP_HOST];
    size_t k = 0;
    for (; h[k] && k + 1 < sizeof l; ++k) l[k] = (char)(h[k] >= 'A' && h[k] <= 'Z' ? h[k] + 32 : h[k]);
    l[k] = 0;
    int dup = 0;
    for (int j = 0; j < out->n_no_helper && !dup; ++j) dup = !strcmp(out->no_helper[j], l);
    if (!dup) snprintf(out->no_helper[out->n_no_helper++], TF_EP_HOST, "%s", l);
  }
}
/* whether a download on `day` (UTC, YYYY-MM-DD) is in the share: the first byte of SHA-256 of the install's random value
 * (16 bytes, kept on the device, never sent) and the day, under share * 256 / 100 */
int tf__split_in_share(int share, const uint8_t seed[16], const char *day) {
  if (share <= 0 || !seed || !day) return 0;
  uint8_t in[16 + 16], h[32];
  const size_t dn = strlen(day) < 16 ? strlen(day) : 16;
  memcpy(in, seed, 16);
  memcpy(in + 16, day, dn);
  tf_sha256(in, 16 + dn, h);
  return h[0] < share * 256 / 100;
}
int tf__split_phase_done(const TfSplit *d) { return d && (d->phase == PH_DONE || d->phase == PH_OVER); }
