/*
 * FreeSWITCH Modular Media Switching Software Library / Soft-Switch Application
 * Copyright (C) 2005-2026, Anthony Minessale II <anthm@freeswitch.org>
 *
 * Version: MPL 2.0
 *
 * Contributor(s):
 * Filippov Anatoliy <error.email@mail.ru>
 *
 * ht_ports.c -- RTP port policy for the recovery pass (spec v2 7.4)
 *
 * See ht_ports.h for the contract. Two facts drive the implementation:
 *
 *   - switch_core_media_recover_session() takes local_media_port from
 *     metadata literally (switch_core_media.c:14126) and never calls the
 *     allocator, so a colliding port is bound silently (SO_REUSEADDR,
 *     switch_rtp.c:2911);
 *   - switch_rtp_request_port() is public (switch_rtp.h:220) and is the same
 *     call the core uses in choose_port (switch_core_media.c:8190): it
 *     reserves the port in the per-IP allocator and returns its number.
 *
 * The busy hash is a snapshot-based pre-check: it answers "does another live
 * session of this process already hold (ip,port)". It cannot see a port that
 * was reserved but not yet bound, a socket of another process, or a port that
 * was released after the snapshot. Therefore `check` keeps the metadata port
 * only when the hash and the optional bind probe both agree, and the caller
 * must treat a `keep` as "best effort" (risk R14).
 */

#include <stdlib.h>
#include <string.h>

#include "mod_handoff_takeover.h"
#include "ht_ports.h"
#include "ht_sessions.h"

struct ht_ports_reservation {
	char ip[64];
	int port;
};

struct ht_ports {
	switch_hash_t *busy;
	ht_ports_policy_t policy;
	switch_bool_t probe;
	ht_ports_stats_t stats;
	int seeding;
	struct ht_ports_reservation *reserved;
	int n_reserved;
	int cap_reserved;
};

ht_ports_policy_t ht_ports_parse_policy(const char *s)
{
	if (zstr(s) || !strcasecmp(s, "check")) {
		return HT_PORTS_CHECK;
	}

	if (!strcasecmp(s, "remap")) {
		return HT_PORTS_REMAP;
	}

	if (!strcasecmp(s, "skip")) {
		return HT_PORTS_SKIP;
	}

	return HT_PORTS_CHECK;
}

const char *ht_ports_policy_name(ht_ports_policy_t p)
{
	switch (p) {
	case HT_PORTS_REMAP:
		return "remap";
	case HT_PORTS_SKIP:
		return "skip";
	case HT_PORTS_CHECK:
	default:
		return "check";
	}
}

static void ht_port_key(char *buf, switch_size_t len, const char *ip, int port)
{
	if (strchr(ip, ':')) {
		switch_snprintf(buf, len, "[%s]:%d", ip, port);
	} else {
		switch_snprintf(buf, len, "%s:%d", ip, port);
	}
}

static switch_bool_t ht_port_is_busy(ht_ports_t *hp, const char *ip, int port)
{
	char key[160];

	ht_port_key(key, sizeof(key), ip, port);

	return switch_core_hash_find(hp->busy, key) ? SWITCH_TRUE : SWITCH_FALSE;
}

/*
 * Insert one (ip,port) key. A failed insert means the key is already present:
 * either a duplicate inside the snapshot (db_dups) or a collision with an
 * earlier row of this batch (batch_hits). HASHTABLE_DUP_CHECK makes the
 * insert itself the detector (switch_core_hash.c:148).
 */
static void ht_port_mark(ht_ports_t *hp, const char *ip, int port, const char *uuid, const char *source)
{
	char key[160];
	char *val;

	if (port <= 0) {
		return;
	}

	ht_port_key(key, sizeof(key), ip, port);
	val = switch_mprintf("%s@%s/%s", switch_str_nil(uuid), switch_core_get_hostname(), source);

	if (!val) {
		return;
	}

	if (switch_core_hash_insert_dup_auto_free(hp->busy, key, val) != SWITCH_STATUS_SUCCESS) {
		if (hp->seeding) {
			hp->stats.db_dups++;
			switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
							  "handoff_takeover: duplicate %s in the session snapshot "
							  "(owner %s, new %s)\n", key,
							  switch_str_nil((char *) switch_core_hash_find(hp->busy, key)),
							  switch_str_nil(uuid));
		} else {
			hp->stats.batch_hits++;
		}
	}

	free(val);
}

/* A session holds port and, unless rtcp-mux is negotiated, port + 1. */
static void ht_port_mark_pair(ht_ports_t *hp, const char *ip, int port,
							  switch_bool_t rtcp_mux, const char *uuid, const char *source)
{
	if (port <= 0) {
		return;
	}

	ht_port_mark(hp, ip, port, uuid, source);

	if (!rtcp_mux) {
		ht_port_mark(hp, ip, port + 1, uuid, source);
	}
}

/*
 * Bind probe without SO_REUSEADDR (mirrors test_port() of the allocator,
 * switch_core_port_allocator.c:118). Returns TRUE when the port can be bound
 * right now.
 */
static switch_bool_t ht_port_probe(const char *ip, int port)
{
	switch_memory_pool_t *pool = NULL;
	switch_sockaddr_t *addr = NULL;
	switch_socket_t *sock = NULL;
	switch_bool_t ok = SWITCH_FALSE;

	if (port <= 0) {
		return SWITCH_FALSE;
	}

	if (switch_core_new_memory_pool(&pool) != SWITCH_STATUS_SUCCESS) {
		return SWITCH_FALSE;
	}

	if (switch_sockaddr_new(&addr, ip, (switch_port_t) port, pool) == SWITCH_STATUS_SUCCESS) {
		if (switch_socket_create(&sock, switch_sockaddr_get_family(addr), SOCK_DGRAM, 0, pool) == SWITCH_STATUS_SUCCESS) {
			if (switch_socket_bind(sock, addr) == SWITCH_STATUS_SUCCESS) {
				ok = SWITCH_TRUE;
			}
			switch_socket_close(sock);
		}
	}

	switch_core_destroy_memory_pool(&pool);

	return ok;
}

static switch_status_t ht_ports_seed(ht_ports_t *hp)
{
	ht_sessions_t snap;
	int i;

	if (ht_sessions_snapshot(NULL, 0, &snap) != SWITCH_STATUS_SUCCESS) {
		return SWITCH_STATUS_FALSE;
	}

	hp->seeding = 1;

	for (i = 0; i < snap.n; i++) {
		const ht_session_snap_t *s = &snap.items[i];

		/*
		 * A CF_PROXY_MODE (bypass) session still holds its RTP socket and
		 * port: uuid_media off does not release them. Skipping it here would
		 * make the port look free (ht_sessions.c:152-159).
		 */
		if (zstr(s->local_media_ip)) {
			continue;
		}

		ht_port_mark_pair(hp, s->local_media_ip, s->local_media_port, s->rtcp_mux, s->uuid, "self");

		if (s->local_video_port > 0) {
			ht_port_mark_pair(hp, s->local_media_ip, s->local_video_port, s->rtcp_mux, s->uuid, "self");
		}
	}

	hp->seeding = 0;
	ht_sessions_free(&snap);

	return SWITCH_STATUS_SUCCESS;
}

ht_ports_t *ht_ports_new(ht_ports_policy_t policy, switch_bool_t probe)
{
	ht_ports_t *hp;

	if (!(hp = calloc(1, sizeof(*hp)))) {
		return NULL;
	}

	if (switch_core_hash_init(&hp->busy) != SWITCH_STATUS_SUCCESS) {
		free(hp);
		return NULL;
	}

	hp->policy = policy;
	hp->probe = probe;

	/*
	 * Spec v2 7.4.7: without the snapshot the batch cannot be checked at
	 * all, so fail instead of restoring rows blindly.
	 */
	if (policy != HT_PORTS_SKIP && ht_ports_seed(hp) != SWITCH_STATUS_SUCCESS) {
		ht_ports_destroy(&hp);
		return NULL;
	}

	return hp;
}

void ht_ports_destroy(ht_ports_t **hpp)
{
	ht_ports_t *hp;

	if (!hpp || !(hp = *hpp)) {
		return;
	}

	if (hp->busy) {
		switch_core_hash_destroy(&hp->busy);
	}

	free(hp->reserved);
	free(hp);
	*hpp = NULL;
}

static void ht_ports_remember(ht_ports_t *hp, const char *ip, int port)
{
	struct ht_ports_reservation *tmp;

	if (hp->n_reserved >= hp->cap_reserved) {
		int cap = hp->cap_reserved ? hp->cap_reserved * 2 : 64;

		tmp = realloc(hp->reserved, sizeof(*tmp) * (size_t) cap);

		if (!tmp) {
			/* the port stays reserved until the process restarts */
			return;
		}

		hp->reserved = tmp;
		hp->cap_reserved = cap;
	}

	switch_copy_string(hp->reserved[hp->n_reserved].ip, ip, sizeof(hp->reserved[0].ip));
	hp->reserved[hp->n_reserved].port = port;
	hp->n_reserved++;
}

switch_status_t ht_ports_choose(ht_ports_t *hp, const char *ip, int port,
								switch_bool_t rtcp_mux, const char *uuid, int *out_port)
{
	int chosen = 0;

	if (!hp || !out_port || zstr(ip)) {
		return SWITCH_STATUS_FALSE;
	}

	*out_port = 0;
	hp->stats.checked++;

	if (hp->policy == HT_PORTS_SKIP) {
		if (port <= 0) {
			hp->stats.failed++;
			return SWITCH_STATUS_FALSE;
		}

		HT_DEBUG("handoff_takeover: uuid=%s port=%s:%d action=keep policy=skip\n",
				 switch_str_nil(uuid), ip, port);
		*out_port = port;
		return SWITCH_STATUS_SUCCESS;
	}

	if (hp->policy == HT_PORTS_CHECK && port > 0) {
		switch_bool_t busy = SWITCH_FALSE;
		const char *why = NULL;

		/*
		 * Report the exact reason of a conflict: a duplicate ip:port in the
		 * live snapshot/batch (hash), the RTCP companion of a non-muxed leg
		 * (rtcp), or a real bind failure (probe).
		 */
		if (ht_port_is_busy(hp, ip, port)) {
			busy = SWITCH_TRUE;
			why = "hash";
		}

		if (!busy && !rtcp_mux && ht_port_is_busy(hp, ip, port + 1)) {
			busy = SWITCH_TRUE;
			why = "rtcp";
		}

		if (!busy && hp->probe) {
			if (!ht_port_probe(ip, port)) {
				busy = SWITCH_TRUE;
				why = "probe";
			} else if (!rtcp_mux && !ht_port_probe(ip, port + 1)) {
				busy = SWITCH_TRUE;
				why = "probe(rtcp)";
			}
		}

		if (!busy) {
			hp->stats.kept++;
			HT_DEBUG("handoff_takeover: uuid=%s port=%s:%d action=keep\n", uuid, ip, port);
			ht_port_mark_pair(hp, ip, port, rtcp_mux, uuid, "batch");
			*out_port = port;
			return SWITCH_STATUS_SUCCESS;
		}

		hp->stats.conflicts++;
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_NOTICE,
						  "handoff_takeover: uuid=%s port=%s:%d busy (%s), remapping\n",
						  switch_str_nil(uuid), ip, port, why);
	}

	/* remap: the allocator is the only authority */
	chosen = (int) switch_rtp_request_port(ip);

	if (chosen <= 0) {
		hp->stats.failed++;
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR,
						  "handoff_takeover: uuid=%s: no RTP ports available on %s\n",
						  switch_str_nil(uuid), ip);
		return SWITCH_STATUS_FALSE;
	}

	hp->stats.remapped++;
	ht_ports_remember(hp, ip, chosen);
	ht_port_mark_pair(hp, ip, chosen, rtcp_mux, uuid, "batch");

	if (port > 0) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_NOTICE,
						  "handoff_takeover: uuid=%s port=%s:%d -> %s:%d remapped\n",
						  switch_str_nil(uuid), ip, port, ip, chosen);
	} else {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_NOTICE,
						  "handoff_takeover: uuid=%s port=%s:0 (no port in metadata) -> %s:%d assigned\n",
						  switch_str_nil(uuid), ip, ip, chosen);
	}

	*out_port = chosen;

	return SWITCH_STATUS_SUCCESS;
}

void ht_ports_release(ht_ports_t *hp, const char *ip, int port)
{
	char key[160];
	int i;

	if (!hp || zstr(ip) || port <= 0) {
		return;
	}

	switch_rtp_release_port(ip, (switch_port_t) port);

	ht_port_key(key, sizeof(key), ip, port);
	switch_core_hash_delete(hp->busy, key);
	ht_port_key(key, sizeof(key), ip, port + 1);
	switch_core_hash_delete(hp->busy, key);

	for (i = 0; i < hp->n_reserved; i++) {
		if (hp->reserved[i].port == port && !strcmp(hp->reserved[i].ip, ip)) {
			hp->reserved[i] = hp->reserved[hp->n_reserved - 1];
			hp->n_reserved--;
			break;
		}
	}

	hp->stats.released++;
}

void ht_ports_release_all(ht_ports_t *hp)
{
	if (!hp) {
		return;
	}

	while (hp->n_reserved > 0) {
		ht_ports_release(hp, hp->reserved[hp->n_reserved - 1].ip,
						 hp->reserved[hp->n_reserved - 1].port);
	}
}

void ht_ports_release_unused(ht_ports_t *hp)
{
	ht_sessions_t snap;
	switch_hash_t *live = NULL;
	int i;

	if (!hp || hp->n_reserved == 0) {
		return;
	}

	if (ht_sessions_snapshot(NULL, 0, &snap) != SWITCH_STATUS_SUCCESS) {
		/* cannot verify: keep them, they expire with the process */
		return;
	}

	if (switch_core_hash_init(&live) != SWITCH_STATUS_SUCCESS) {
		ht_sessions_free(&snap);
		return;
	}

	for (i = 0; i < snap.n; i++) {
		char key[160];
		const ht_session_snap_t *s = &snap.items[i];

		/* bypass sessions hold their ports too; see ht_ports_seed() */
		if (zstr(s->local_media_ip)) {
			continue;
		}

		if (s->local_media_port > 0) {
			ht_port_key(key, sizeof(key), s->local_media_ip, s->local_media_port);
			switch_core_hash_insert_dup_auto_free(live, key, "1");
		}

		if (s->local_video_port > 0) {
			ht_port_key(key, sizeof(key), s->local_media_ip, s->local_video_port);
			switch_core_hash_insert_dup_auto_free(live, key, "1");
		}
	}

	ht_sessions_free(&snap);

	for (i = hp->n_reserved - 1; i >= 0; i--) {
		char key[160];

		ht_port_key(key, sizeof(key), hp->reserved[i].ip, hp->reserved[i].port);

		if (!switch_core_hash_find(live, key)) {
			ht_ports_release(hp, hp->reserved[i].ip, hp->reserved[i].port);
		}
	}

	switch_core_hash_destroy(&live);
}

void ht_ports_get_stats(const ht_ports_t *hp, ht_ports_stats_t *out)
{
	if (!out) {
		return;
	}

	if (!hp) {
		memset(out, 0, sizeof(*out));
		return;
	}

	*out = hp->stats;
}
