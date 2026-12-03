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
 *   - ht_esl_sessions_purge_batch() -- the chunked
 *     handoff_takeover::sessions_purge event over one connection.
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
 * One chunk of a sessions_purge batch (spec v2 11.2.1). `result` is
 * "ok" for a real ack, or "no response" / "fail connect" for a synthetic
 * completion of a chunk that was never acked. `batch_id` is the shared
 * id of the whole batch (the same value as the outgoing chunk-uuid), so
 * the caller can publish a matching sessions_purge_done per chunk.
 */
typedef struct ht_esl_chunk_result {
	const char *batch_id;		/* shared batch id (never NULL once sent) */
	int chunk_index;
	int chunk_total;
	int requested;				/* uuids in this chunk (0 for an empty batch) */
	int cleaned;
	int failed;
	const char *uuids_cleaned;	/* CSV or NULL (ack-lists=false / synthetic) */
	const char *uuids_failed;	/* CSV or NULL */
	const char *result;			/* "ok" / "no response" / "fail connect" */
} ht_esl_chunk_result_t;

typedef void (*ht_esl_chunk_cb_t)(void *ctx, const ht_esl_chunk_result_t *chunk);

/*
 * Send handoff_takeover::sessions_purge in chunks over ONE connection:
 *   - one batch-id shared by all chunks;
 *   - at most HT_CHUNK_MAX uuids per event, CSV in the event body;
 *   - schema-version="2", headers batch-id/chunk-index/chunk-total;
 *   - wait for sessions_purge_done matching (batch-id, chunk-index);
 *   - on an ack timeout at chunk i, chunks i..N-1 are completed with
 *     result="no response" and the connection is closed; a connect failure
 *     completes every chunk with "fail connect".
 *
 * `cb` is invoked once per chunk, in order, including synthetic completions.
 * `n == 0` still produces one empty chunk (1/1) so the operation is visible.
 * Returns SWITCH_STATUS_SUCCESS only when every chunk got a real "ok" ack.
 */
switch_status_t ht_esl_sessions_purge_batch(const char *host, const ht_esl_cfg_t *cfg,
											const char *source, const char *target,
											const char *const *uuids, int n,
											ht_esl_chunk_cb_t cb, void *cb_ctx,
											int *out_cleaned, int *out_failed,
											int *out_chunks);

#endif /* _HT_ESL_H_ */
