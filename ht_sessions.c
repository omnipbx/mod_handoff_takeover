/*
 * FreeSWITCH Modular Media Switching Software Library / Soft-Switch Application
 * Copyright (C) 2005-2026, Anthony Minessale II <anthm@freeswitch.org>
 *
 * Version: MPL 2.0
 *
 * Contributor(s):
 * Filippov Anatoliy <error.email@mail.ru>
 *
 * ht_sessions.c -- local session snapshot (spec v2 10.2, 12 R8)
 *
 * Built on switch_core_session_findall() (src/switch_core_session.c:417),
 * which walks session_manager.session_table under runtime.session_hash_mutex
 * and returns the uuids as a malloc'ed console match list. The ports are read
 * afterwards through switch_core_session_locate(), so the hash mutex is not
 * held while channels are inspected.
 */

#include <stdlib.h>
#include <string.h>

#include "mod_handoff_takeover.h"
#include "ht_sessions.h"

/*
 * rtcp-mux detection (best effort).
 *
 * The authoritative value is engine->rtcp_mux inside switch_core_media.c,
 * which is not exposed through a public header. The channel variable
 * "rtcp_mux" is set only when rtcp_mux_auto_detect is enabled and the remote
 * SDP carries a=rtcp-mux (switch_core_media.c:13636-13641); otherwise the
 * negotiated state has to be read from the SDP pair.
 */
static switch_bool_t ht_sessions_sdp_has_mux(const char *sdp)
{
	return (sdp && strstr(sdp, "a=rtcp-mux")) ? SWITCH_TRUE : SWITCH_FALSE;
}

static switch_bool_t ht_sessions_rtcp_mux(switch_channel_t *channel)
{
	const char *v;

	if ((v = switch_channel_get_variable(channel, "rtcp_mux")) != NULL && !zstr(v)) {
		return switch_true(v) ? SWITCH_TRUE : SWITCH_FALSE;
	}

	/*
	 * FS writes a=rtcp-mux into its own SDP when the engine negotiated it,
	 * and strips it from the answer when the remote did not offer it.
	 * Requiring it in both SDPs avoids a false "yes" for a one-sided offer.
	 */
	if (ht_sessions_sdp_has_mux(switch_channel_get_variable(channel, "switch_m_sdp")) &&
		ht_sessions_sdp_has_mux(switch_channel_get_variable(channel, "switch_r_sdp"))) {
		return SWITCH_TRUE;
	}

	return SWITCH_FALSE;
}

static switch_bool_t ht_sessions_seen(const ht_sessions_t *out, const char *uuid)
{
	int i;

	if (!out || zstr(uuid)) {
		return SWITCH_FALSE;
	}

	for (i = 0; i < out->n; i++) {
		if (!strcmp(out->items[i].uuid, uuid)) {
			return SWITCH_TRUE;
		}
	}

	return SWITCH_FALSE;
}

static switch_status_t ht_sessions_append(switch_memory_pool_t *pool, int cap,
										  ht_sessions_t *out, const ht_session_snap_t *snap)
{
	if (pool) {
		/* the array is preallocated with exactly cap slots */
		if (out->n >= cap) {
			return SWITCH_STATUS_FALSE;
		}
	} else {
		ht_session_snap_t *tmp = realloc(out->items, sizeof(*out->items) * (size_t) (out->n + 1));

		if (!tmp) {
			return SWITCH_STATUS_MEMERR;
		}

		out->items = tmp;
	}

	out->items[out->n++] = *snap;

	return SWITCH_STATUS_SUCCESS;
}

switch_status_t ht_sessions_snapshot(switch_memory_pool_t *pool, int cap, ht_sessions_t *out)
{
	switch_console_callback_match_t *matches;
	switch_console_callback_match_node_t *np;
	switch_status_t status = SWITCH_STATUS_SUCCESS;

	if (!out) {
		return SWITCH_STATUS_FALSE;
	}

	memset(out, 0, sizeof(*out));

	if (pool && cap <= 0) {
		return SWITCH_STATUS_FALSE;
	}

	if (pool) {
		out->items = switch_core_alloc(pool, sizeof(*out->items) * (size_t) cap);

		if (!out->items) {
			return SWITCH_STATUS_MEMERR;
		}

		out->from_pool = SWITCH_TRUE;
	}

	if (!(matches = switch_core_session_findall())) {
		return SWITCH_STATUS_SUCCESS;
	}

	for (np = matches->head; np; np = np->next) {
		switch_core_session_t *session;
		switch_channel_t *channel;
		const char *val;
		ht_session_snap_t snap;

		if (zstr(np->val) || ht_sessions_seen(out, np->val)) {
			continue;
		}

		if (cap > 0 && out->n >= cap) {
			out->truncated++;
			continue;
		}

		if (!(session = switch_core_session_locate(np->val))) {
			continue;			/* gone between findall() and locate() */
		}

		channel = switch_core_session_get_channel(session);

		memset(&snap, 0, sizeof(snap));
		switch_copy_string(snap.uuid, np->val, sizeof(snap.uuid));

		/*
		 * Read the ports unconditionally: a CF_PROXY_MODE (bypass) session
		 * still holds its RTP socket and port (uuid_media off does not release
		 * them), so hiding them here would make the port look free. Only
		 * CF_PROXY_MODE is "bypass"; CF_PROXY_MEDIA is a relay through this
		 * node and keeps normal media semantics.
		 */
		snap.bypass = switch_channel_test_flag(channel, CF_PROXY_MODE) ? SWITCH_TRUE : SWITCH_FALSE;

		if ((val = switch_channel_get_variable(channel, SWITCH_LOCAL_MEDIA_IP_VARIABLE))) {
			switch_copy_string(snap.local_media_ip, val, sizeof(snap.local_media_ip));
		}

		if ((val = switch_channel_get_variable(channel, SWITCH_ADVERTISED_MEDIA_IP_VARIABLE))) {
			switch_copy_string(snap.advertised_media_ip, val, sizeof(snap.advertised_media_ip));
		}

		if ((val = switch_channel_get_variable(channel, SWITCH_LOCAL_MEDIA_PORT_VARIABLE))) {
			snap.local_media_port = atoi(val);
		}

		if ((val = switch_channel_get_variable(channel, SWITCH_LOCAL_VIDEO_PORT_VARIABLE))) {
			snap.local_video_port = atoi(val);
		}

		snap.rtcp_mux = ht_sessions_rtcp_mux(channel);

		/*
		 * Partner is the bridged peer of this channel. It may live in another
		 * process or on another node, so it is only a uuid here; the caller
		 * resolves its ports through ht_sessions_find().
		 */
		switch_channel_get_partner_uuid_copy(channel, snap.partner_uuid,
											 sizeof(snap.partner_uuid));

		switch_core_session_rwunlock(session);

		status = ht_sessions_append(pool, cap, out, &snap);

		if (status != SWITCH_STATUS_SUCCESS) {
			break;
		}
	}

	switch_console_free_matches(&matches);

	if (status == SWITCH_STATUS_MEMERR) {
		if (!pool) {
			free(out->items);
			out->items = NULL;
			out->n = 0;
		}
		return status;
	}

	return SWITCH_STATUS_SUCCESS;
}

void ht_sessions_free(ht_sessions_t *s)
{
	if (!s) {
		return;
	}

	/* pool memory is owned by the pool; only the malloc form may be freed */
	if (!s->from_pool) {
		free(s->items);
	}

	s->items = NULL;
	s->n = 0;
	s->truncated = 0;
	s->from_pool = SWITCH_FALSE;
}

const ht_session_snap_t *ht_sessions_find(const ht_sessions_t *s, const char *uuid)
{
	int i;

	if (!s || zstr(uuid)) {
		return NULL;
	}

	for (i = 0; i < s->n; i++) {
		if (!strcmp(s->items[i].uuid, uuid)) {
			return &s->items[i];
		}
	}

	return NULL;
}
