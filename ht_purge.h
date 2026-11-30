/*
 * FreeSWITCH Modular Media Switching Software Library / Soft-Switch Application
 * Copyright (C) 2005-2026, Anthony Minessale II <anthm@freeswitch.org>
 *
 * Version: MPL 2.0
 *
 * Contributor(s):
 * Filippov Anatoliy <error.email@mail.ru>
 *
 * ht_purge.h -- silent local session termination (spec v2 10.2, 12 R8)
 *
 * Kills a local ghost copy of a session that has already been resurrected on
 * another node, WITHOUT signalling the peer:
 *
 *   1. a fresh temporary uuid (36 chars) is generated;
 *   2. "suppress_bye" is set on the channel (mod_sofia turns it into
 *      TFLAG_BYE in sofia_on_hangup, so nua_bye / nua_cancel / nua_respond /
 *      partner kick are all skipped);
 *   2a. the same variable is set on the BRIDGED PARTNER leg (found through
 *      switch_channel_get_partner_uuid_copy). The partner itself is not
 *      killed here, but when the hangup below kicks it (sofia_on_hangup
 *      tech_pvt->kick), it must not send a BYE either. Without this the
 *      partner would terminate the call normally;
 *   3. the local SQL traces of the old uuid are removed (channels, calls,
 *      sip_dialogs) -- strictly scoped by hostname;
 *   4. switch_core_session_set_uuid() renames the session, which frees the
 *      old uuid for the incoming recovery;
 *   5. switch_channel_hangup() terminates it; the wait loop confirms that the
 *      session really left session_table.
 *
 * For ht_uuid_kill_all() the marking is a separate phase: every session of
 * the snapshot is marked before the first kill, otherwise the first kick
 * would terminate a partner that has not been marked yet.
 *
 * Renaming before the hangup is mandatory: the core's force-untrack on
 * hangup issues "delete from recovery where uuid=<session uuid>" for EVERY
 * node, so killing the original uuid would destroy the very recovery row
 * that the takeover is about to resurrect.
 */

#ifndef _HT_PURGE_H_
#define _HT_PURGE_H_

#include "mod_handoff_takeover.h"

/* How long to wait for the renamed session to disappear from session_table. */
#define HT_PURGE_TIMEOUT_MS 5000
#define HT_PURGE_POLL_MS    50

/* Upper bound of a purge list (API csv or a sessions_purge event). */
#define HT_PURGE_MAX_UUIDS  HT_UUID_CSV_MAX_UUIDS

typedef struct ht_purge_report {
	int requested;				/* uuids asked for (1, or snapshot size) */
	int found;					/* uuids that were actually local */
	int renamed;				/* set_uuid succeeded */
	int purged;					/* destroy confirmed */
	int timeouts;				/* destroy not confirmed within the timeout */
	int failed;					/* set_uuid or snapshot failures */
	int sql_cleaned;			/* sessions whose local SQL traces were removed */
	int partners;				/* partner legs marked with suppress_bye */
	int marked;					/* sessions marked in the purge-all phase 1 */
	uint32_t max_wait_ms;		/* longest observed wait */
} ht_purge_report_t;

/*
 * Silent termination.
 *
 *   uuid != NULL -> only this session; a missing session is not an error
 *                   (found stays 0, SWITCH_STATUS_SUCCESS is returned).
 *   uuid == NULL -> every uuid from the current session_table snapshot.
 *                   This is dangerous by nature: it also kills legitimate
 *                   local calls. The API layer must require an explicit
 *                   "purge all" for it.
 *
 * Returns SWITCH_STATUS_SUCCESS when every found session was purged,
 * SWITCH_STATUS_FALSE on any timeout/failure. `rep` is always filled.
 */
switch_status_t ht_uuid_kill(const char *uuid, ht_purge_report_t *rep);

/*
 * Kill an explicit uuid list. Two phases are mandatory: every target (and its
 * bridged partner) is marked suppress_bye/process_cdr=false BEFORE the first
 * hangup, otherwise the first kick would make an unmarked partner send a BYE.
 * Missing/duplicate/invalid uuids are skipped; requested counts the valid
 * unique entries.
 */
switch_status_t ht_uuid_kill_list(const char *const *uuids, int n, ht_purge_report_t *rep);

/* Comma-separated list (API `purge a,b,c` and the uuids event header). */
switch_status_t ht_uuid_kill_csv(const char *csv, ht_purge_report_t *rep);

/* Explicit wrapper for the "all" case: reads better at call sites. */
switch_status_t ht_uuid_kill_all(ht_purge_report_t *rep);

/*
 * Permanent subscription to handoff_takeover::sessions_purge (spec v2 11.2):
 * the source node must be able to receive the request at ANY time, so the
 * binding lives from module load to unload. The callback runs the purge in a
 * detached thread (kill_list may wait up to HT_PURGE_TIMEOUT_MS) and ignores
 * events whose `source` header is not this node.
 */
switch_status_t ht_purge_bind_events(void);
void ht_purge_unbind_events(void);

/* One line for API output: "requested=… purged=… timeouts=… wait=…ms". */
void ht_purge_report_write(switch_stream_handle_t *stream, const ht_purge_report_t *rep);

#endif /* _HT_PURGE_H_ */
