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
 * ht_recovery_recover.c -- addressed recovery pass
 *
 * PORT of the core:
 *   recover_callback()               src/switch_core_sqldb.c:3168-3268
 *   switch_core_recovery_recover()   src/switch_core_sqldb.c:3270-3348
 *
 * recover_callback() is static in the core, hence the copy. Synchronize with
 * the core on every FreeSWITCH upgrade (spec v2 6.1, risk R11).
 *
 * Differences from the core:
 *   - the SELECT is scoped by claim columns (spec v2 6.2);
 *   - DELETE removes only rows that were actually resurrected (spec v2 6.3),
 *     failed rows stay claimed for diagnostics/retry;
 *   - the pass is two-phase: the SQL callback only collects uuid/hostname,
 *     and the resurrection runs after the cursor is closed. This allows the
 *     ghost purge (rename + hangup) to wait for the session to disappear
 *     without holding a database cursor (spec v2 10.2, 12 R8);
 *   - metadata is re-read per row instead of being kept in memory: a full
 *     pass may hold HT_MAX_ROWS rows of up to HT_METADATA_BUFFER_LEN bytes.
 */

#include <stdlib.h>
#include <string.h>

#include "mod_handoff_takeover.h"
#include "ht_purge.h"
#include "ht_recovery_recover.h"

typedef struct ht_recover_pass {
	int recovered;
	int purged;
	int n;
	const ht_uuid_filter_t *filter;	/* optional uuid scope (spec v2 8.2) */
	struct {
		char uuid[HT_UUID_LEN];
		char hostname[HT_HOSTNAME_LEN];
		switch_bool_t restored;	/* row was resurrected, so it may be deleted */
	} rows[HT_MAX_ROWS];
} ht_recover_pass_t;

static void ht_pass_add(ht_recover_pass_t *pass, const char *uuid, const char *hostname)
{
	if (pass->n >= HT_MAX_ROWS || zstr(uuid)) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
						  "handoff_takeover: recovery rows truncated at %d, "
						  "the remainder stays claimed for the next pass\n", HT_MAX_ROWS);
		return;
	}

	switch_copy_string(pass->rows[pass->n].uuid, uuid, HT_UUID_LEN);
	switch_copy_string(pass->rows[pass->n].hostname, switch_str_nil(hostname), HT_HOSTNAME_LEN);
	pass->n++;
}

int ht_recovery_rollback(switch_cache_db_handle_t *db, const char *reason)
{
	switch_event_t *event = NULL;
	char *sql = NULL;
	char *errmsg = NULL;
	int result = 0;

	if (zstr(ht_globals.switchs_uuid)) {
		result = -1;
		goto notify;
	}

	if (!db) {
		result = -1;
		goto notify;
	}

	sql = switch_mprintf("update recovery set takeover=0, switchs_uuid=source_switchs_uuid "
						 "where switchs_uuid='%q' and takeover in (1, 2) "
						 "and runtime_uuid!='%q'",
						 ht_globals.switchs_uuid, switch_core_get_uuid());

	if (!sql) {
		result = -1;
		goto notify;
	}

	if (switch_cache_db_execute_sql(db, sql, &errmsg) != SWITCH_STATUS_SUCCESS) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR,
						  "handoff_takeover: rollback failed: %s\n", switch_str_nil(errmsg));
		switch_safe_free(errmsg);
		result = -1;
	}

	switch_safe_free(sql);

  notify:
	if (switch_event_create_subclass(&event, SWITCH_EVENT_CUSTOM,
									 "handoff_takeover::recovery_aborted") == SWITCH_STATUS_SUCCESS) {
		switch_event_add_header_string(event, SWITCH_STACK_BOTTOM, "result",
									   result < 0 ? "fail" : "ok");
		switch_event_add_header_string(event, SWITCH_STACK_BOTTOM, "reason",
									   zstr(reason) ? "unknown" : reason);
		switch_event_add_header_string(event, SWITCH_STACK_BOTTOM, "switchs-uuid",
									   switch_str_nil(ht_globals.switchs_uuid));
		switch_event_fire(&event);
	}

	return result;
}

/*
 * Phase 1: collect the claimed rows. No XML parsing, no session creation:
 * the SQL cursor must be closed before any long operation (purge wait loop).
 *
 * SELECT column order is mandatory: argv[2] = hostname, argv[3] = uuid.
 */
static int ht_recover_callback(void *pArg, int argc, char **argv, char **columnNames)
{
	ht_recover_pass_t *pass = (ht_recover_pass_t *) pArg;

	if (argc < 5) {
		return 0;
	}

	/*
	 * Keep a scoped command inside its own uuid set: a claimed row left over
	 * by another run must not be resurrected here (spec v2 8.2, 10).
	 */
	if (!ht_uuid_filter_match(pass->filter, argv[3])) {
		return 0;
	}

	ht_pass_add(pass, argv[3], argv[2]);

	return 0;
}

static int ht_metadata_cb(void *pArg, int argc, char **argv, char **columnNames)
{
	char **out = (char **) pArg;

	if (argc >= 1 && !zstr(argv[0])) {
		*out = strdup(argv[0]);
	}

	return 0;
}

/*
 * Re-read the metadata of one row. Kept out of the collector to bound memory:
 * a row may carry up to HT_METADATA_BUFFER_LEN bytes of CDR XML.
 */
static char *ht_recover_metadata(switch_cache_db_handle_t *db, const char *profile_name,
								 const char *uuid, const char *hostname)
{
	char *metadata = NULL;
	char *sql;
	char *errmsg = NULL;

	sql = switch_mprintf("select metadata from recovery "
						 "where uuid='%q' and hostname='%q' and technology='%q' "
						 "and profile_name='%q' and takeover=1 and switchs_uuid='%q'",
						 uuid, switch_str_nil(hostname), HT_TECHNOLOGY,
						 profile_name, ht_globals.switchs_uuid);

	if (!sql) {
		return NULL;
	}

	switch_cache_db_execute_sql_callback(db, sql, ht_metadata_cb, &metadata, &errmsg);

	if (errmsg) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR,
						  "handoff_takeover: metadata SQL error: %s\n", errmsg);
		switch_safe_free(errmsg);
	}

	switch_safe_free(sql);

	return metadata;
}

/*
 * Phase 2: resurrect one row. Mirrors recover_callback() of the core, with
 * the endpoint lookup moved out of the SQL callback.
 *
 * Returns 1 when the session was resurrected, 0 otherwise.
 */
static int ht_recover_restore(switch_cache_db_handle_t *db, const char *profile_name,
							  const char *uuid, const char *hostname)
{
	switch_xml_t xml;
	switch_endpoint_interface_t *ep;
	switch_core_session_t *session;
	char *metadata;
	int r = 0;

	if (!(metadata = ht_recover_metadata(db, profile_name, uuid, hostname))) {
		return 0;
	}

	if (!(xml = switch_xml_parse_str_dynamic(metadata, SWITCH_TRUE))) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
						  "handoff_takeover: recovery XML ERROR for %s\n", uuid);
		switch_safe_free(metadata);
		return 0;
	}

	/* metadata was copied by the parser */
	switch_safe_free(metadata);

	if (!(ep = switch_loadable_module_get_endpoint_interface(HT_TECHNOLOGY))) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
						  "handoff_takeover: recovery EP ERROR\n");
		switch_xml_free(xml);
		return 0;
	}

	if (!(session = switch_core_session_request_xml(ep, NULL, xml))) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
						  "handoff_takeover: invalid cdr data, call %s not recovered\n", uuid);
		goto end;
	}

	if (ep->recover_callback) {
		switch_caller_extension_t *extension = NULL;
		switch_channel_t *channel = switch_core_session_get_channel(session);

		if ((r = ep->recover_callback(session)) > 0) {
			const char *cbname;

			/* switch_core_session_t is opaque outside the core: use the
			 * accessor, not session->channel (unlike switch_core_sqldb.c) */
			switch_channel_set_flag(channel, CF_RECOVERING);

			if (switch_channel_get_partner_uuid(channel)) {
				switch_channel_set_flag(channel, CF_RECOVERING_BRIDGE);
			}

			switch_core_media_recover_session(session);

			if ((cbname = switch_channel_get_variable(channel, "secondary_recovery_module"))) {
				switch_core_recover_callback_t recover_callback;

				if ((recover_callback = switch_core_get_secondary_recover_callback(cbname))) {
					r = recover_callback(session);
				}
			}
		}

		if (r > 0) {
			if (!switch_channel_test_flag(channel, CF_RECOVERING_BRIDGE)) {
				switch_xml_t callflow, param, x_extension;

				if ((extension = switch_caller_extension_new(session, "recovery", "recovery")) == 0) {
					abort();
				}

				if ((callflow = switch_xml_child(xml, "callflow")) &&
					(x_extension = switch_xml_child(callflow, "extension"))) {
					int skip_announcement = switch_channel_var_true(channel, "recovery_skip_announcement_type_applications");

					for (param = switch_xml_child(x_extension, "application"); param; param = param->next) {
						const char *var = switch_xml_attr_soft(param, "app_name");
						const char *val = switch_xml_attr_soft(param, "app_data");

						if (!skip_announcement ||
							(strcasecmp(var, "speak") && strcasecmp(var, "playback") &&
							 strcasecmp(var, "gentones") && strcasecmp(var, "say"))) {
							switch_caller_extension_add_application(session, extension, var, val);
						}
					}
				}

				switch_channel_set_caller_extension(channel, extension);
			}

			switch_channel_set_state(channel, CS_INIT);
			switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_NOTICE,
							  "handoff_takeover: resurrecting fallen channel %s\n",
							  switch_channel_get_name(channel));
			switch_core_session_thread_launch(session);

			r = 1;
		} else {
			r = 0;
		}
	} else {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
						  "handoff_takeover: endpoint %s has no recovery function\n", HT_TECHNOLOGY);
		r = 0;
	}

  end:
	UNPROTECT_INTERFACE(ep);
	switch_xml_free(xml);

	return r;
}

int ht_recovery_recover(const char *profile_name, const ht_uuid_filter_t *filter)
{
	switch_cache_db_handle_t *db = NULL;
	ht_recover_pass_t *pass = NULL;
	char *sql = NULL;
	char *errmsg = NULL;
	int i;
	int result;

	if (zstr(profile_name) || zstr(ht_globals.switchs_uuid)) {
		return -1;
	}

	if (switch_core_db_handle(&db) != SWITCH_STATUS_SUCCESS) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR,
						  "handoff_takeover: cannot open core db for recovery pass\n");
		return -1;
	}

	if (!(pass = calloc(1, sizeof(*pass)))) {
		switch_cache_db_release_db_handle(&db);
		return -1;
	}

	pass->filter = filter;

	sql = switch_mprintf("select technology, profile_name, hostname, uuid, metadata from recovery "
						 "where technology='%q' and profile_name='%q' and takeover=1 "
						 "and switchs_uuid='%q' and runtime_uuid!='%q'",
						 HT_TECHNOLOGY, profile_name, ht_globals.switchs_uuid, switch_core_get_uuid());

	if (!sql) {
		free(pass);
		switch_cache_db_release_db_handle(&db);
		return -1;
	}

	/* Phase 1: the cursor is closed when this returns. */
	switch_cache_db_execute_sql_callback(db, sql, ht_recover_callback, pass, &errmsg);

	if (errmsg) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR,
						  "handoff_takeover: recovery SQL error: %s\n", errmsg);
		switch_safe_free(errmsg);
		switch_safe_free(sql);
		free(pass);
		/* spec v2 7.4.7: no session snapshot, no blind restore */
		ht_recovery_rollback(db, "session_table_unavailable");
		switch_cache_db_release_db_handle(&db);

		return -1;
	}
	switch_safe_free(sql);

	/* Phase 2: purge ghosts, then resurrect row by row. */
	for (i = 0; i < pass->n; i++) {
		ht_purge_report_t purge;
		int r;

		/*
		 * A local session with the same uuid means the call has already been
		 * resurrected elsewhere and this process still holds the old copy.
		 * Kill it silently before request_xml(), otherwise the core aborts
		 * with "Duplicate UUID!" (switch_core_session.c:2414).
		 */
		if (ht_uuid_kill(pass->rows[i].uuid, &purge) != SWITCH_STATUS_SUCCESS) {
			switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR,
							  "handoff_takeover: cannot purge local ghost %s "
							  "(timeouts=%d failed=%d); row stays claimed\n",
							  pass->rows[i].uuid, purge.timeouts, purge.failed);
			continue;
		}

		if (purge.found > 0) {
			pass->purged++;
			HT_DEBUG("handoff_takeover: ghost %s purged before recover\n", pass->rows[i].uuid);
		}

		if ((r = ht_recover_restore(db, profile_name, pass->rows[i].uuid,
									pass->rows[i].hostname)) > 0) {
			pass->recovered++;
			pass->rows[i].restored = SWITCH_TRUE;
		} else {
			/*
			 * Failed rows stay claimed for diagnostics/retry, hence they are
			 * not added to the DELETE list below.
			 */
			switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
							  "handoff_takeover: row %s was not resurrected\n", pass->rows[i].uuid);
		}
	}

	/*
	 * Delete only the rows that were actually resurrected (spec v2 6.3).
	 * The DELETE is scoped by the composite PK (uuid, hostname) plus the
	 * claim columns, so it cannot touch another node's rows.
	 */
	for (i = 0; i < pass->n; i++) {
		if (!pass->rows[i].restored) {
			continue;
		}

		sql = switch_mprintf("delete from recovery where uuid='%q' and hostname='%q' "
							 "and profile_name='%q' and takeover=1 and switchs_uuid='%q'",
							 pass->rows[i].uuid, pass->rows[i].hostname,
							 profile_name, ht_globals.switchs_uuid);
		if (sql) {
			switch_cache_db_execute_sql(db, sql, NULL);
			switch_safe_free(sql);
		}
	}

	result = pass->recovered;
	free(pass);
	switch_cache_db_release_db_handle(&db);

	return result;
}
