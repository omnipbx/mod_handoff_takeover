/*
 * FreeSWITCH Modular Media Switching Software Library / Soft-Switch Application
 * Copyright (C) 2005-2026, Anthony Minessale II <anthm@freeswitch.org>
 *
 * Version: MPL 2.0
 *
 * Contributor(s):
 * Filippov Anatoliy <error.email@mail.ru>
 *
 * ht_sessions.h -- local session snapshot (session_manager.session_table)
 *
 * A snapshot of the sessions that live in THIS process, with the local RTP
 * endpoints attached. It answers three questions:
 *   - which uuids does this node hold right now (split-brain detector);
 *   - which (ip, port) pairs are already reserved (port collision policy);
 *   - which of them are bridged to which partner (see `list sessions`).
 *
 * Ports are read ALWAYS, including CF_PROXY_MODE (bypass) sessions: a bypass
 * call keeps its RTP socket and port reserved even though media does not pass
 * through this node (uuid_media off only sets CF_PROXY_MODE and regenerates
 * the SDP; the socket is released only by choose_port() or switch_rtp_destroy).
 * `bypass` records CF_PROXY_MODE so the caller can print the port in brackets.
 * CF_PROXY_MEDIA (relay) is NOT bypass: media does pass through the node.
 *
 * RTCP is not stored: it is media_port + 1, or media_port itself when
 * rtcp-mux is in use; `rtcp_mux` records the negotiated state (best effort).
 * `new_uuid` is not stored either: it is generated inside ht_uuid_kill().
 *
 * The snapshot is a point-in-time copy and may go stale: a session can
 * disappear between switch_core_session_findall() and locate(). Callers must
 * treat a missing session as "already gone", not as an error.
 */

#ifndef _HT_SESSIONS_H_
#define _HT_SESSIONS_H_

#include "mod_handoff_takeover.h"

#define HT_SESSION_PORTS_MAX 4096

typedef struct ht_session_snap {
	char uuid[HT_UUID_LEN];		/* old_uuid from session_table */
	char local_media_ip[64];	/* bind address (local_media_ip) */
	char advertised_media_ip[64];	/* SDP address (advertised_media_ip) */
	int local_media_port;		/* 0 = no port reserved */
	int local_video_port;		/* 0 = no video port */
	switch_bool_t rtcp_mux;		/* a=rtcp-mux negotiated (best effort) */
	switch_bool_t bypass;		/* CF_PROXY_MODE: media does not pass here */
	char partner_uuid[HT_UUID_LEN];	/* bridged partner, "" = none / not bridged */
} ht_session_snap_t;

typedef struct ht_sessions {
	ht_session_snap_t *items;
	int n;
	int truncated;				/* how many uuids did not fit into cap (0 = all) */
	switch_bool_t from_pool;	/* items came from switch_core_alloc(pool, ...) */
} ht_sessions_t;

/*
 * Collect the snapshot.
 *
 *   pool != NULL  -> memory is allocated in the pool; cap MUST be > 0
 *                    (the array is allocated once, size cap).
 *   pool == NULL  -> malloc/realloc; release with ht_sessions_free().
 *
 * `cap` limits the number of entries; extra uuids are counted in
 * `truncated` instead of being dropped silently. cap <= 0 means "no limit"
 * for the malloc form only.
 *
 * Duplicates are removed: session_table keeps a second key for a session
 * with external_id, so switch_core_session_findall() can return the same
 * uuid twice.
 */
switch_status_t ht_sessions_snapshot(switch_memory_pool_t *pool, int cap, ht_sessions_t *out);

/* Frees items only for the malloc form (pool == NULL). */
void ht_sessions_free(ht_sessions_t *s);

/* NULL when the uuid is not in the snapshot. */
const ht_session_snap_t *ht_sessions_find(const ht_sessions_t *s, const char *uuid);

static inline int ht_session_rtcp_port(const ht_session_snap_t *s, switch_bool_t rtcp_mux)
{
	/* bypass: RTCP does not pass through this node, nothing to reserve */
	if (!s || s->bypass || s->local_media_port <= 0) {
		return 0;
	}

	return rtcp_mux ? s->local_media_port : s->local_media_port + 1;
}

#endif /* _HT_SESSIONS_H_ */
