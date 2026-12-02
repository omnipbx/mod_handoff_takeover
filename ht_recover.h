/*
 * FreeSWITCH Modular Media Switching Software Library / Soft-Switch Application
 * Copyright (C) 2005-2026, Anthony Minessale II <anthm@freeswitch.org>
 *
 * Version: MPL 2.0
 *
  * Contributor(s):
 * Filippov Anatoliy <error.email@mail.ru>
 * 
 * ht_recover.h -- per-profile takeover executor
 *
 * Spec v2 7, 8.1: for one profile
 *   1. read the claimed rows (takeover=1, switchs_uuid=this node);
 *   2. rewrite media addresses in recovery.metadata (mode A:
 *      local_media_ip := RTP-IP, advertised_media_ip := Ext-RTP-IP | RTP-IP);
 *   3. run ht_recovery_recover(profile);
 *   4. verify the sessions exist;
 *   5. clean the source node rows in channels/calls (spec v2 10).
 */

#ifndef _HT_RECOVER_H_
#define _HT_RECOVER_H_

#include "mod_handoff_takeover.h"
#include "ht_config.h"
#include "ht_template.h"

/*
 * Comma-separated uuid list for events/logs (spec v2 11.2). The buffer grows
 * on demand; the caller owns it and releases it with ht_uuid_csv_free().
 */
typedef struct ht_uuid_csv {
	char *buf;
	size_t len;
	size_t cap;
	int n;
} ht_uuid_csv_t;

void ht_uuid_csv_add(ht_uuid_csv_t *csv, const char *uuid);
void ht_uuid_csv_free(ht_uuid_csv_t *csv);

/*
 * stream may be NULL (cluster call path).
 * *recovered -- sessions resurrected by the recovery pass;
 * *verified  -- sessions found alive on this node after the pass;
 * *cleaned   -- channels/calls rows of the source node removed for them
 *               (may be NULL).
 * ok / fail  -- optional uuid lists for events: verified sessions and rows
 *               that were not resurrected (deferred, skipped, failed).
 *
 * `filter` is the optional uuid scope of the command (spec v2 8.2, 10):
 * NULL means "every claimed row of the profile" (full takeover, which also
 * retries leftovers of a failed run).
 */
switch_status_t ht_recover_profile(const char *profile_name, const ht_uuid_filter_t *filter,
								   int *recovered, int *verified, int *cleaned,
								   ht_uuid_csv_t *ok, ht_uuid_csv_t *fail,
								   switch_stream_handle_t *stream);

/*
 * Apply one parsed rule block to a <variables> element in document order
 * (spec v2 7.8.9): <renames> -> <variables> -> <removes> -> <adds>.
 *
 * Shared by the live recovery pass (ht_rewrite_metadata) and the
 * `handoff_takeover test` API command, so the test exercises exactly the
 * same code path as a real takeover. `rctx` must be non-NULL; `profile` and
 * `direction` are used for logs only.
 */
void ht_recover_apply_rules(switch_xml_t variables, const ht_profile_rules_t *rules,
							const ht_recovery_ctx_t *rctx,
							const char *profile, const char *direction);

#endif /* _HT_RECOVER_H_ */
