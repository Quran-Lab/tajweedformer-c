/* 4.1.0, UPDATE_41.md 44.4: how a new build's trial ended, and what follows from it. The rule of quranlab-contract's
 * tools/update_outcomes.py, in C, fed from what the trial met (tf_store.c trial_run) and from each case of
 * vectors/update_outcomes_44.json (tf40_tests update_outcomes):
 *
 *   failed    only (a) QLC_E_FILE or QLC_E_MANIFEST at the install, the open or the warm chunk of device forms the trial's
 *             own install made (fresh), or (b) the second process death of the build with the sentinel set (open, warm)
 *   passed    nothing ended it: the lease, the install or the open from the device forms, one warm chunk and the close
 *   not now   everything else
 *
 *   hold      21,600 s after a not-now that came after the new build's lease was accepted in this trial, except a trial
 *             that met a take (44.7: the wait for one, an install the Core refused as busy, a take that started)
 *   report    a failed trial only, as the issue update_failed with trial:<stage>:<code>: <code> a Core status's name without
 *             QLC_E_ in lower case, ':' and its detail when not 0, or the death (crash, oom_kill)
 *   signal    the host or security signal a host's answer on the fetch still sends (SPEC 15.4, 24.9), never an outcome */
#ifndef _CRT_SECURE_NO_WARNINGS
#define _CRT_SECURE_NO_WARNINGS
#endif
#include <stdio.h>
#include <string.h>

#include "tf_internal.h"

static const char *const kStages[] = {"fetch", "wait", "lease", "install", "open", "warm"};

const char *tf__trial_stage_name(int stage) { return stage >= 0 && stage < (int)(sizeof kStages / sizeof kStages[0]) ? kStages[stage] : "lease"; }
int tf__trial_stage_of(const char *name) {
  for (int i = 0; name && i < (int)(sizeof kStages / sizeof kStages[0]); ++i)
    if (!strcmp(name, kStages[i])) return i;
  return -1;
}

/* a Core status's name without QLC_E_, in lower case (qlcore.h's numbers) */
static const char *status_name(int st) {
  switch (st) {
  case QLC_E_ARG: return "arg";
  case QLC_E_NOMEM: return "nomem";
  case QLC_E_STORAGE: return "storage";
  case QLC_E_MANIFEST: return "manifest";
  case QLC_E_NEEDS_CONNECTION: return "needs_connection";
  case QLC_E_LEASE: return "lease";
  case QLC_E_FILE: return "file";
  case QLC_E_ENGINE: return "engine";
  case QLC_E_STOPPED: return "stopped";
  case QLC_E_KEYSTORE: return "keystore";
  case QLC_E_BUSY: return "busy";
  default: return "other";
  }
}

static int is_death(const TfTrialEnd *e) { return e->kind == TF_END_PLATFORM && (!strcmp(e->platform, "crash") || !strcmp(e->platform, "oom_kill")); }
static int sentinel_stage(int stage) { return stage == TF_TRIAL_OPEN || stage == TF_TRIAL_WARM; }
static int file_stage(int stage) { return stage == TF_TRIAL_INSTALL || stage == TF_TRIAL_OPEN || stage == TF_TRIAL_WARM; }

static int outcome_of(const TfTrialEnd *e) {
  if (is_death(e)) return sentinel_stage(e->stage) && e->deaths >= 2 ? TF_TRIAL_FAILED : TF_TRIAL_NOT_NOW;
  if (e->kind == TF_END_CORE && (e->core_status == QLC_E_FILE || e->core_status == QLC_E_MANIFEST) && file_stage(e->stage) && e->fresh)
    return TF_TRIAL_FAILED;
  if (e->kind == TF_END_NONE && !e->code[0]) return TF_TRIAL_PASSED;
  return TF_TRIAL_NOT_NOW;
}

int tf__trial_met_take(const TfTrialEnd *e) {
  if (e->stage == TF_TRIAL_WAIT) return 1;
  if (e->stage != TF_TRIAL_INSTALL) return 0;
  return (e->kind == TF_END_CORE && e->core_status == QLC_E_BUSY) ||
         (e->kind == TF_END_NONE && (!strcmp(e->code, "take_running") || !strcmp(e->code, "take_started")));
}

void tf__trial_classify(const TfTrialEnd *e, TfTrialOutcome *o) {
  memset(o, 0, sizeof *o);
  o->outcome = outcome_of(e);
  o->hold_s = o->outcome == TF_TRIAL_NOT_NOW && e->after_lease && !tf__trial_met_take(e) ? TF_TRIAL_HOLD_S : 0;
  o->report = o->outcome == TF_TRIAL_FAILED;
  if (o->report) {
    if (e->kind == TF_END_PLATFORM) snprintf(o->code, sizeof o->code, "trial:%s:%.24s", tf__trial_stage_name(e->stage), e->platform);
    else if (e->core_detail) snprintf(o->code, sizeof o->code, "trial:%s:%s:%d", tf__trial_stage_name(e->stage), status_name(e->core_status), e->core_detail);
    else snprintf(o->code, sizeof o->code, "trial:%s:%s", tf__trial_stage_name(e->stage), status_name(e->core_status));
  }
  if (e->stage == TF_TRIAL_FETCH && e->kind == TF_END_HTTP) {
    if (!strcmp(e->code, "redirect_followed")) o->signal = "model_redirected";
    else if (!strcmp(e->code, "hash")) o->signal = "checksum_mismatch";
    else if (!strcmp(e->code, "signature")) o->signal = "signature_invalid";
  }
}
