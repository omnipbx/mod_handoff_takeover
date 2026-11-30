/*
 * FreeSWITCH Modular Media Switching Software Library / Soft-Switch Application
 * Copyright (C) 2005-2026, Anthony Minessale II <anthm@freeswitch.org>
 *
 * Version: MPL 2.0
 *
 * Contributor(s):
 * Filippov Anatoliy <error.email@mail.ru>
 *
 * ht_esl.h -- minimal ESL transport for cross-node session purge
 *
 * The takeover executor on the target node tells the source node to drop its
 * live copies of the moved sessions (otherwise the source keeps relaying RTP
 * and its hangup deletes the recovery row for every node). The only way to
 * touch another process is its ESL: an inbound event socket on the source.
 *
 * This layer is deliberately tiny and knows nothing about takeover/purge:
 *   - ht_esl_api()   -- run an API command synchronously ("api <cmd>");
 *   - ht_esl_event() -- fire a CUSTOM event in the remote process;
 *   - ht_esl_sessions_purge() -- the handoff_takeover::sessions_purge event.
 *
 * Connection policy (agreed):
 *   user=""  -> NULL (stock mod_event_socket authenticates by password only);
 *   password -> "ClueCon" by default;
 *   port     -> 8021 by default (host comes from recovery.source_local_ip);
 *   timeout_ms      -> 3000 ms by default, CONNECT only;
 *   retry / retry_interval_ms -> connect retries and the pause between them;
 *   ack_timeout_ms  -> 1000 ms by default, a DEADLINE for the ack per attempt
 *                      (the wait ends as soon as the ack arrives);
 *   ack_lists       -> TRUE by default: sessions_purge_done carries the
 *                      uuids_cleaned/uuids_failed lists. FALSE drops the
 *                      lists (event size) and keeps only the numeric
 *                      cleaned=<n>/failed=<n> counters.
 *
 * esl.h is included only in ht_esl.c, so the rest of the module stays free of
 * the ESL ABI.
 */

#ifndef _HT_ESL_H_
#define _HT_ESL_H_

#include "mod_handoff_takeover.h"

typedef struct ht_esl_cfg {
	char user[64];				/* "" -> NULL */
	char password[64];
	switch_port_t port;
	int timeout_ms;				/* connect only, default 3000 */
	int retry;					/* connect retries, 0..HT_ESL_RETRY_MAX, default 0 */
	int retry_interval_ms;		/* pause between connect retries, default 1000 */
	int ack_timeout_ms;			/* ack deadline per attempt, default 1000 */
	switch_bool_t ack_lists;	/* include uuids_cleaned/uuids_failed in the ack, default TRUE */
} ht_esl_cfg_t;

typedef struct ht_esl_result {
	switch_bool_t connected;	/* TCP/ESL session established */
	switch_bool_t replied;		/* command/reply, api reply or ack received */
	char reply[1024];			/* last reply text (empty on failure) */
	char error[256];			/* failure reason */
	/*
	 * handoff_takeover::sessions_purge_done payload (spec v2 11.2.1).
	 * Heap strings owned by the result: up to HT_UUID_CSV_MAX_UUIDS uuid
	 * (~37 KiB), so a full 1024-uuid ack fits. Release with
	 * ht_esl_result_free(); NULL means "no ack list".
	 *
	 * Ownership contract: the caller passes a ZERO-INITIALIZED result. The
	 * public entry points call ht_esl_result_free() before resetting it, so
	 * reusing a result that already holds lists is safe; passing an
	 * uninitialized (garbage) struct is not.
	 */
	int purged;					/* uuids_cleaned count */
	int failed;					/* uuids_failed count */
	char *uuids_cleaned;
	char *uuids_failed;
} ht_esl_result_t;

/* Free the ack lists (if any) and reset the result. Safe on a zeroed struct. */
void ht_esl_result_free(ht_esl_result_t *res);

/*
 * Run "api <cmd>" on host:port and wait for the reply.
 * Returns SWITCH_STATUS_SUCCESS only when the reply was received.
 */
switch_status_t ht_esl_api(const char *host, const ht_esl_cfg_t *cfg,
						   const char *cmd, ht_esl_result_t *res);

/*
 * Fire a CUSTOM event with the given subclass in the remote process.
 * headers is a flat array of name/value pairs (headers[0]=name,
 * headers[1]=value, ...), n_headers is the number of PAIRS. body may be NULL.
 */
switch_status_t ht_esl_event(const char *host, const ht_esl_cfg_t *cfg,
							 const char *subclass,
							 const char *const *headers, int n_headers,
							 const char *body, ht_esl_result_t *res);

/*
 * Send handoff_takeover::sessions_purge with target/source/uuids headers and
 * wait for handoff_takeover::sessions_purge_done on the SAME connection.
 *
 * The ack carries target/source (echoed by the source) plus uuids_cleaned and
 * uuids_failed; the counters purged/failed and both lists are copied into
 * `res`. The request is repeated `cfg->retry` times on a delivery/ack failure
 * with `cfg->retry_interval_ms` between attempts.
 *
 * Returns SWITCH_STATUS_SUCCESS only when the matching ack was received.
 */
switch_status_t ht_esl_sessions_purge(const char *host, const ht_esl_cfg_t *cfg,
									  const char *source, const char *target,
									  const char *uuids, ht_esl_result_t *res);

#endif /* _HT_ESL_H_ */
