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
 *   timeout  -> 3000 ms by default, used for connect AND for the reply wait.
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
	int timeout_ms;
} ht_esl_cfg_t;

typedef struct ht_esl_result {
	switch_bool_t connected;	/* TCP/ESL session established */
	switch_bool_t replied;		/* command/reply or api reply received */
	char reply[1024];			/* last reply text (empty on failure) */
	char error[256];			/* failure reason */
} ht_esl_result_t;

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
 * Send handoff_takeover::sessions_purge with target/source/uuids headers.
 * Returns SWITCH_STATUS_SUCCESS when the event was accepted by the source ESL.
 */
switch_status_t ht_esl_sessions_purge(const char *host, const ht_esl_cfg_t *cfg,
									  const char *source, const char *target,
									  const char *uuids, ht_esl_result_t *res);

#endif /* _HT_ESL_H_ */
