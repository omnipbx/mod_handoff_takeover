/*
 * FreeSWITCH Modular Media Switching Software Library / Soft-Switch Application
 * Copyright (C) 2005-2026, Anthony Minessale II <anthm@freeswitch.org>
 *
 * Version: MPL 2.0
 *
 * The contents of this file are subject to the Mozilla Public License Version
 * 1.1 (the "License"); you may not use this file except in compliance with
 * the License. You may obtain a copy of the License at
 * http://www.mozilla.org/MPL/
 *
 * Software distributed under the License is distributed on an "AS IS" basis,
 * WITHOUT WARRANTY OF ANY KIND, either express or implied. See the License
 * for the specific language governing rights and limitations under the
 * License.
 *
 * Contributor(s):
 * Filippov Anatoliy <error.email@mail.ru>
 * 
 * mod_handoff_takeover.h -- v2: addressed session takeover via sofia recovery
 *
 * Specification: promts/HANDOFF/mod_handoff_takeover_spec_v2.md
 *
 * v2 replaces the stage A (v1) hold-isolation prototype:
 *   - claims live in the `recovery` table itself (takeover + switchs_uuid,
 *     injected/added by mod_tarantool rules, spec v2 4.1);
 *   - recovery runs through ht_recovery_recover() -- a port of the core
 *     switch_core_recovery_recover() with address filters (spec v2 6);
 *   - media addresses are rewritten in recovery.metadata before recovery
 *     (spec v2 7);
 *   - there is no configuration file and no technology swap.
 */

#ifndef _MOD_HANDOFF_TAKEOVER_H_
#define _MOD_HANDOFF_TAKEOVER_H_

#include <switch.h>
#include <stdint.h>

#define HT_MODNAME   "mod_handoff_takeover"
#define HT_API_NAME  "handoff_takeover"
#define HT_VERSION   "1.1.0"

/*
 * The technology value sofia writes into recovery.technology (spec v2 3).
 * It is used in claim SQL and in the recovery pass filters.
 */
#define HT_TECHNOLOGY "sofia"

/*
 * Restore-point marker (mod_handoff_takeover__restore_point.md). A dialplan
 * sets `set HT-RESTORE-POINT=true`; the restore-point step finds the LAST
 * such <application> ABOVE the last_executed boundary in the first callflow's
 * <extension> and drops everything before it, so recovery resumes at that
 * application. The value MUST be exactly "true" (case-insensitive); it is used
 * only as a detection tag. One marker name for the whole module.
 */
#define HT_META_RESTORE_POINT "HT-RESTORE-POINT"

/*
 * Event contract (spec v2 11.2). Every handoff_takeover::* event carries
 * `schema-version` so a consumer can pin the field set it was written for.
 */
#define HT_EVENT_SCHEMA_VERSION "1"
/* Network events with batch-id/chunk-index/chunk-total and CSV bodies. */
#define HT_EVENT_SCHEMA_VERSION_CHUNKED "2"

/* CUSTOM event subclasses (spec v2 11.2, 11.2.1) */
#define HT_EVENT_TAKEOVER_START   "handoff_takeover::takeover_start"
#define HT_EVENT_TAKEOVER_DONE    "handoff_takeover::takeover_done"
#define HT_EVENT_TAKEOVER_FAILED  "handoff_takeover::takeover_failed"
#define HT_EVENT_RECOVERY_ABORTED "handoff_takeover::recovery_aborted"
#define HT_EVENT_SESSIONS_PURGE      "handoff_takeover::sessions_purge"
#define HT_EVENT_SESSIONS_PURGE_DONE "handoff_takeover::sessions_purge_done"
#define HT_EVENT_SOURCE_UNREACHABLE  "handoff_takeover::source_unreachable"
#define HT_EVENT_CONFIG_RELOAD       "handoff_takeover::config_reload"

/* API syntax (spec v2 8) */
#define HT_TAKEOVER_SYNTAX "<switchs_uuid> [quota] | retry [<uuid>]"
#define HT_ONE_SYNTAX      "<uuid> [profile]"
#define HT_PURGE_SYNTAX    "purge <uuid>|<uuid,uuid,...>|all"
#define HT_LIST_SYNTAX     "list show [json] | list sessions | list reset"
#define HT_TEST_SYNTAX     "test <variables>...</variables> <profile name=\"...\" direction=\"...\">...</profile>"

/* recovery.metadata is CDR-like XML; same cap as the core track() buffer */
#define HT_METADATA_BUFFER_LEN (256 * 1024)

/* Hard caps for a single pass */
#define HT_MAX_ROWS     4096
#define HT_MAX_PROFILES 64
#define HT_UUID_LEN     37
#define HT_HOSTNAME_LEN 64

/*
 * Chunking (spec v2 11.2.1). One sessions_purge / sessions_purge_done event
 * carries at most HT_CHUNK_MAX uuids; the receiver already caps a CSV list at
 * this value (HT_PURGE_MAX_UUIDS). Worst case is HT_CHUNK_MAX * 37 ~= 37 KiB,
 * which fits the 64 KiB libesl packet with room for the headers.
 *
 * HT_MAX_CHUNKS is the upper bound for one batch: a profile pass collects at
 * most HT_MAX_ROWS rows (the local `purge all` snapshot is HT_SESSION_PORTS_MAX,
 * numerically the same today).
 */
#define HT_CHUNK_MAX          1024
#define HT_UUID_CSV_MAX_UUIDS HT_CHUNK_MAX
#define HT_UUID_CSV_MAX_LEN   (HT_UUID_CSV_MAX_UUIDS * HT_UUID_LEN)
#define HT_MAX_CHUNKS         ((HT_MAX_ROWS + HT_CHUNK_MAX - 1) / HT_CHUNK_MAX)

/* Configuration and template limits (spec v2 7.8.10, 13) */
#define HT_TPL_MAX_LEN      4096	/* one template (attribute value) */
#define HT_TPL_MAX_PARTS    64		/* literal/placeholder parts per template */
#define HT_VALUE_MAX_LEN    4096	/* expanded value written to metadata */
#define HT_MAX_RULES        64		/* rules per <profile> */
#define HT_PROFILE_LEN      64
#define HT_DIRECTION_LEN    16

/* In-memory takeover history (spec v2 8.5) */
#define HT_HISTORY_MAX      64

/*
 * External SQL limits (spec v2 13.5). Sized by #define so an operator-side
 * adjustment does not require touching the rendering logic.
 */
#define HT_SQL_MAX_FILE       (1024 * 1024)	/* configuration file size */
#define HT_SQL_MAX_FRAGMENT   (16 * 1024)	/* one <fragment> */
#define HT_SQL_MAX_LEN        (64 * 1024)	/* one rendered statement */
#define HT_SQL_MAX_FRAGMENTS  8
#define HT_SQL_MAX_QUERIES    16
#define HT_SQL_MAX_PARAMS     8
#define HT_SQL_MAX_IN_UUIDS   HT_CHUNK_MAX	/* uuid values in one IN (...) */
#define HT_SQL_ID_LEN         32
#define HT_SQL_MODE_LEN       24

typedef struct ht_globals {
	char switchs_uuid[64];      /* $${switchs_uuid} of this node (spec v2 13) */
	switch_mutex_t *mutex;
	switch_memory_pool_t *pool;	/* module pool (detached purge threads) */

	/* `debug on|off` (spec v2 8.8); OFF by default, no config parameter */
	switch_bool_t debug;

	uint64_t takeovers_started;
	uint64_t takeovers_ok;
	uint64_t takeovers_failed;
	uint64_t sessions_recovered_total;

	char last_source[64];
	char last_profile[64];
	char last_uuid[HT_UUID_LEN];
	uint32_t last_duration_ms;
	switch_time_t last_ts;
} ht_globals_t;

extern ht_globals_t ht_globals;

/*
 * DEBUG output is disabled by default and controlled only by the
 * `handoff_takeover debug on|off` API command (spec v2 8.8). There is no
 * configuration parameter: the flag lives in ht_globals and resets to OFF
 * on unload. Every module DEBUG log must go through this macro.
 */
#define HT_DEBUG(...) do {											\
		if (ht_globals.debug) {										\
			switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_DEBUG, __VA_ARGS__); \
		}															\
	} while (0)

/*
 * Metadata variables used to locate the peer leg of a bridged call,
 * in priority order (spec v2 6.6). Used by the single-call path and by
 * the quota selection; the media rewrite does not need it.
 */
extern const char *const ht_peer_var_names[];

/*
 * Optional uuid scope for a recovery pass (spec v2 6.2, 8.2).
 * uuids == NULL means "every claimed row of the profile" (full takeover);
 * otherwise only the listed uuids are collected, so the metadata rewrite,
 * the recovery pass, the recovery-row DELETE and the channels/calls cleanup
 * all stay inside the set of the command that requested them.
 */
typedef struct ht_uuid_filter {
	const char *const *uuids;
	int n;
} ht_uuid_filter_t;

switch_bool_t ht_uuid_filter_match(const ht_uuid_filter_t *f, const char *uuid);

/* Small shared helpers (implemented in mod_handoff_takeover.c) */
switch_bool_t ht_valid_uuid(const char *s);
switch_bool_t ht_parse_quota(const char *s, uint32_t *out);

/*
 * Create a CUSTOM event with `subclass` and the mandatory schema-version
 * header (spec v2 11.2). Every module event MUST be created through this
 * helper so a consumer always sees the version, even for a new event.
 */
switch_status_t ht_event_create(switch_event_t **event, const char *subclass);
/* Same, but with an explicit schema-version (chunked network events use "2"). */
switch_status_t ht_event_create_v(switch_event_t **event, const char *subclass,
								  const char *schema_version);
void ht_counters_takeover_started(void);
void ht_counters_takeover_finished(switch_bool_t ok, int recovered, const char *profile);

/* stream may be NULL (cluster call path) */
#define HT_WRITE(stream, ...) do { if (stream) (stream)->write_function((stream), __VA_ARGS__); } while (0)

#endif /* _MOD_HANDOFF_TAKEOVER_H_ */
