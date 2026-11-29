/*
 * FreeSWITCH Modular Media Switching Software Library / Soft-Switch Application
 * Copyright (C) 2005-2026, Anthony Minessale II <anthm@freeswitch.org>
 *
 * Version: MPL 2.0
 *
 * Contributor(s):
 * Filippov Anatoliy <error.email@mail.ru>
 * 
 * ht_claim.h -- claim model and batch takeover entry points
 *
 * Spec v2 5, 8.1, 9.1:
 *   ht_takeover_all()   -- claim every sofia recovery row of a source node
 *                          and execute the takeover here;
 *   ht_takeover_quota() -- the same by quota (temporarily equivalent to the
 *                          full takeover, spec v2 5.2).
 *
 * Both are exported for mod_handoff_cluster (spec v2 9).
 */

#ifndef _HT_CLAIM_H_
#define _HT_CLAIM_H_

#include "mod_handoff_takeover.h"

SWITCH_DECLARE(switch_status_t) ht_takeover_all(const char *source_switchs_uuid,
												switch_stream_handle_t *stream);

SWITCH_DECLARE(switch_status_t) ht_takeover_quota(const char *source_switchs_uuid, uint32_t quota,
												  switch_stream_handle_t *stream);

/*
 * Addressed takeover of one call (spec v2 8.2): resolves the owner of
 * `uuid` from recovery, selects the requested leg and its peer, claims and
 * recovers exactly that set. `profile` (may be NULL) must be the profile of
 * the REQUESTED leg, not of the call.
 *
 * Outcomes: not found / ambiguous / already owned by this node /
 * wrong profile / nothing to move / ok.
 */
SWITCH_DECLARE(switch_status_t) ht_takeover_one(const char *uuid, const char *profile,
												switch_stream_handle_t *stream);

#endif /* _HT_CLAIM_H_ */
