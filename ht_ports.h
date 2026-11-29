/*
 * FreeSWITCH Modular Media Switching Software Library / Soft-Switch Application
 * Copyright (C) 2005-2026, Anthony Minessale II <anthm@freeswitch.org>
 *
 * Version: MPL 2.0
 *
 * Contributor(s):
 * Filippov Anatoliy <error.email@mail.ru>
 *
 * ht_ports.h -- RTP port policy for the recovery pass (spec v2 7.4)
 *
 * The core applies local_media_port from recovery.metadata literally
 * (switch_core_media.c:14126) and does not ask the port allocator, while
 * the RTP bind uses SO_REUSEADDR (switch_rtp.c:2911) and therefore never
 * reports a collision. This module corrects the port before the row is
 * restored, using the only authoritative source -- the core allocator:
 *
 *   switch_rtp_request_port(ip)  -- reserve a free port and learn its number
 *   switch_rtp_release_port(ip)  -- give it back
 *
 * The busy hash is built from the in-memory session snapshot
 * (ht_sessions_snapshot(), session_manager.session_table) and is used as a
 * cheap pre-check only: it cannot see ports reserved but not yet bound, or
 * sockets held by other processes. `probe` adds a real bind without
 * SO_REUSEADDR on top of the hash check.
 *
 * Ownership: after the recovered session is launched, the core releases the
 * port (switch_rtp_destroy or switch_core_media_deactivate_rtp). The module
 * must release only reservations that were never handed to a session
 * (ht_ports_release_all on an aborted batch).
 */

#ifndef _HT_PORTS_H_
#define _HT_PORTS_H_

#include "mod_handoff_takeover.h"

typedef enum {
	HT_PORTS_CHECK = 0,			/* default: keep a free port, remap on conflict */
	HT_PORTS_REMAP,				/* always take a fresh port from the allocator */
	HT_PORTS_SKIP				/* never touch the port (debug / bypass) */
} ht_ports_policy_t;

typedef struct ht_ports_stats {
	int checked;				/* rows passed through ht_ports_choose() */
	int kept;					/* metadata port kept as is */
	int remapped;				/* fresh port taken from the allocator */
	int conflicts;				/* busy per session snapshot */
	int batch_hits;				/* busy per earlier row of this batch */
	int failed;					/* allocator returned 0 */
	int released;				/* reservations given back on abort */
	int db_dups;				/* duplicate (ip,port) inside the snapshot */
} ht_ports_stats_t;

typedef struct ht_ports ht_ports_t;

/* "check" (default) | "remap" | "skip" (spec v2 13.2). */
ht_ports_policy_t ht_ports_parse_policy(const char *s);
const char *ht_ports_policy_name(ht_ports_policy_t p);

/*
 * Build the busy hash from the in-memory session snapshot.
 * Returns NULL when the snapshot cannot be taken: the caller must abort the
 * batch (spec v2 7.4.7) instead of restoring rows blindly.
 */
ht_ports_t *ht_ports_new(ht_ports_policy_t policy, switch_bool_t probe);
void ht_ports_destroy(ht_ports_t **hpp);

/*
 * Decide the local port for one row (spec v2 7.4.3).
 * `port` is the value from metadata (0 = none); `rtcp_mux` is the negotiated
 * state of THIS leg (the partner is not consulted). On success *out_port is
 * the port to write back and the (ip, port[, port+1]) pair is marked busy for
 * the rest of the batch. SWITCH_STATUS_FALSE means "no port available": the
 * row must be deferred (takeover = 2).
 */
switch_status_t ht_ports_choose(ht_ports_t *hp, const char *ip, int port,
								switch_bool_t rtcp_mux, const char *uuid, int *out_port);

/* Release one reservation taken by ht_ports_choose() (never a kept port). */
void ht_ports_release(ht_ports_t *hp, const char *ip, int port);

/* Release every reservation of this batch that was not handed to a session. */
void ht_ports_release_all(ht_ports_t *hp);

/*
 * Release only the reservations that are not held by a live session of this
 * process (fresh session snapshot is taken). Used at the end of a batch:
 * a reservation whose session never appeared is a leak.
 */
void ht_ports_release_unused(ht_ports_t *hp);

void ht_ports_get_stats(const ht_ports_t *hp, ht_ports_stats_t *out);

#endif /* _HT_PORTS_H_ */
