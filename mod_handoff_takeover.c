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
 * mod_handoff_takeover.c -- addressed session takeover via sofia recovery (v2)
 *
 * API (spec v2 8):
 *
 *   handoff_takeover takeover <switchs_uuid> [quota]
 *   handoff_takeover <uuid> [profile]        (not implemented in 2.0.0 yet)
 *   handoff_takeover test <variables>...</variables> <profile ...>...</profile>
 *   handoff_takeover status
 *   handoff_takeover version
 *   handoff_takeover help
 *
 * No configuration file: the only external dependency is the global
 * variable $${switchs_uuid} (spec v2 13). Claim columns (recovery.takeover,
 * recovery.switchs_uuid) are added by mod_tarantool <addField> rules.
 */

#include "mod_handoff_takeover.h"
#include "ht_claim.h"
#include "ht_api.h"
#include "ht_config.h"
#include "ht_history.h"
#include "ht_purge.h"

SWITCH_MODULE_LOAD_FUNCTION(mod_handoff_takeover_load);
SWITCH_MODULE_SHUTDOWN_FUNCTION(mod_handoff_takeover_shutdown);

/* SWITCH_MODULE_DEFINITION(name, load, shutdown, runtime) */
SWITCH_MODULE_DEFINITION(mod_handoff_takeover, mod_handoff_takeover_load,
						 mod_handoff_takeover_shutdown, NULL);

ht_globals_t ht_globals;

/* ------------------------------------------------------------------ */
/* Small helpers                                                      */
/* ------------------------------------------------------------------ */

switch_bool_t ht_valid_uuid(const char *s)
{
	int i;

	if (zstr(s) || strlen(s) != 36) {
		return SWITCH_FALSE;
	}

	for (i = 0; i < 36; i++) {
		char c = s[i];

		if (i == 8 || i == 13 || i == 18 || i == 23) {
			if (c != '-') {
				return SWITCH_FALSE;
			}
		} else if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'))) {
			return SWITCH_FALSE;
		}
	}

	return SWITCH_TRUE;
}

switch_bool_t ht_parse_quota(const char *s, uint32_t *out)
{
	unsigned long v;
	char *end = NULL;

	if (zstr(s) || *s < '0' || *s > '9') {
		/* no sign, no spaces: digits only (spec v2 8.1) */
		return SWITCH_FALSE;
	}

	v = strtoul(s, &end, 10);

	if (!end || *end != '\0' || v > 65535) {
		return SWITCH_FALSE;
	}

	*out = (uint32_t) v;

	return SWITCH_TRUE;
}

switch_status_t ht_event_create_v(switch_event_t **event, const char *subclass,
								  const char *schema_version)
{
	switch_status_t status;

	if (!event || zstr(subclass)) {
		return SWITCH_STATUS_FALSE;
	}

	status = switch_event_create_subclass(event, SWITCH_EVENT_CUSTOM, subclass);
	if (status == SWITCH_STATUS_SUCCESS) {
		switch_event_add_header_string(*event, SWITCH_STACK_BOTTOM, "schema-version",
									   zstr(schema_version) ? HT_EVENT_SCHEMA_VERSION
									   : schema_version);
	}

	return status;
}

switch_status_t ht_event_create(switch_event_t **event, const char *subclass)
{
	return ht_event_create_v(event, subclass, HT_EVENT_SCHEMA_VERSION);
}

/*
	* uuid scope of a recovery pass (spec v2 6.2, 8.2). A NULL filter keeps the
	* pre-existing behaviour of a full takeover: every claimed row of the
	* profile is processed, which also retries leftovers of a failed run.
	*/
switch_bool_t ht_uuid_filter_match(const ht_uuid_filter_t *f, const char *uuid)
{
	int i;

	if (!f || !f->uuids) {
		return SWITCH_TRUE;
	}

	if (zstr(uuid)) {
		return SWITCH_FALSE;
	}

	for (i = 0; i < f->n; i++) {
		if (f->uuids[i] && !strcmp(f->uuids[i], uuid)) {
			return SWITCH_TRUE;
		}
	}

	return SWITCH_FALSE;
}

void ht_counters_takeover_started(void)
{
	if (ht_globals.mutex) {
		switch_mutex_lock(ht_globals.mutex);
	}
	ht_globals.takeovers_started++;
	if (ht_globals.mutex) {
		switch_mutex_unlock(ht_globals.mutex);
	}
}

void ht_counters_takeover_finished(switch_bool_t ok, int recovered, const char *profile)
{
	if (ht_globals.mutex) {
		switch_mutex_lock(ht_globals.mutex);
	}

	if (ok) {
		ht_globals.takeovers_ok++;
	} else {
		ht_globals.takeovers_failed++;
	}

	if (recovered > 0) {
		ht_globals.sessions_recovered_total += (uint64_t) recovered;
	}

	if (!zstr(profile)) {
		switch_copy_string(ht_globals.last_profile, profile, sizeof(ht_globals.last_profile));
	}

	if (ht_globals.mutex) {
		switch_mutex_unlock(ht_globals.mutex);
	}
}

/* ------------------------------------------------------------------ */
/* API dispatcher                                                     */
/* ------------------------------------------------------------------ */

SWITCH_STANDARD_API(ht_api_function)
{
	char *mycmd = NULL;
	char *argv[4] = { 0 };
	int argc = 0;
	uint32_t quota = 0;

	if (zstr(cmd)) {
		ht_api_help(stream);
		return SWITCH_STATUS_SUCCESS;
	}

	if (!(mycmd = strdup(cmd))) {
		stream->write_function(stream, "-ERR memory allocation failure\n");
		return SWITCH_STATUS_SUCCESS;
	}

	/*
	 * `test` must be handled before switch_separate_string(): both payloads
	 * are XML and contain spaces. It is therefore parsed from the raw command
	 * as "<variables>...</variables> <profile ...>...</profile>".
	 */
	{
		char *p = mycmd;

		while (*p == ' ' || *p == '\t') {
			p++;
		}

		if (!strncasecmp(p, "test", 4) && (p[4] == '\0' || p[4] == ' ' || p[4] == '\t')) {
			char *rest = p + 4;

			while (*rest == ' ' || *rest == '\t') {
				rest++;
			}

			ht_api_test(stream, rest);
			goto done;
		}
	}

	argc = switch_separate_string(mycmd, ' ', argv, (sizeof(argv) / sizeof(argv[0])));

	if (argc < 1 || zstr(argv[0])) {
		ht_api_help(stream);
		goto done;
	}

	if (!strcasecmp(argv[0], "help")) {
		ht_api_help(stream);
		goto done;
	}

	if (!strcasecmp(argv[0], "status")) {
		ht_api_status(stream);
		goto done;
	}

	if (!strcasecmp(argv[0], "version")) {
		ht_api_version(stream);
		goto done;
	}

	if (!strcasecmp(argv[0], "debug")) {
		switch_bool_t on;

		if (argc < 2 || zstr(argv[1])) {
			stream->write_function(stream, "+OK debug is %s\n",
								   ht_globals.debug ? "on" : "off");
			goto done;
		}

		if (!strcasecmp(argv[1], "on")) {
			on = SWITCH_TRUE;
		} else if (!strcasecmp(argv[1], "off")) {
			on = SWITCH_FALSE;
		} else {
			stream->write_function(stream, "-USAGE: %s debug on|off\n", HT_API_NAME);
			goto done;
		}

		if (ht_globals.mutex) {
			switch_mutex_lock(ht_globals.mutex);
		}
		ht_globals.debug = on;
		if (ht_globals.mutex) {
			switch_mutex_unlock(ht_globals.mutex);
		}

		stream->write_function(stream, "+OK debug is %s\n", on ? "on" : "off");
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_NOTICE,
						  "handoff_takeover: debug logging is %s\n", on ? "on" : "off");
		goto done;
	}

	if (!strcasecmp(argv[0], "takeover")) {
		/* takeover retry [<uuid>]: re-queue deferred rows (spec v2 7.4.6) */
		if (argc >= 2 && !zstr(argv[1]) && !strcasecmp(argv[1], "retry")) {
			if (argc > 3 || (argc == 3 && !ht_valid_uuid(argv[2]))) {
				stream->write_function(stream, "-USAGE: %s\n", HT_TAKEOVER_SYNTAX);
				goto done;
			}

			ht_api_takeover_retry(stream, (argc == 3) ? argv[2] : NULL);
			goto done;
		}

		if (argc < 2 || zstr(argv[1])) {
			stream->write_function(stream, "-USAGE: %s\n", HT_TAKEOVER_SYNTAX);
			goto done;
		}

		if (argc > 3) {
			stream->write_function(stream, "-USAGE: %s\n", HT_TAKEOVER_SYNTAX);
			goto done;
		}

		if (argc == 3 && !ht_parse_quota(argv[2], &quota)) {
			stream->write_function(stream, "-ERR invalid quota (expected 0..65535)\n");
			goto done;
		}

		if (quota == 0) {
			ht_takeover_all(argv[1], stream);
		} else {
			ht_takeover_quota(argv[1], quota, stream);
		}

		goto done;
	}

	/*
		* Silent termination of local sessions (spec v2 10.2, 12 R8).
		* "purge all" must be spelled out: an empty argument is rejected, because
		* the operation also kills legitimate local calls.
		*/
	if (!strcasecmp(argv[0], "purge")) {
		ht_purge_report_t rep;
		switch_status_t st;

		if (argc < 2 || zstr(argv[1]) || argc > 2) {
			stream->write_function(stream, "-USAGE: %s %s\n", HT_API_NAME, HT_PURGE_SYNTAX);
			goto done;
		}

		if (!strcasecmp(argv[1], "all")) {
			st = ht_uuid_kill_all(&rep);
		} else if (strchr(argv[1], ',')) {
			/* addressed purge of a list: a,b,c (spec v2 8.9) */
			st = ht_uuid_kill_csv(argv[1], &rep);
		} else if (ht_valid_uuid(argv[1])) {
			st = ht_uuid_kill(argv[1], &rep);
		} else {
			stream->write_function(stream, "-ERR invalid uuid or list\n");
			goto done;
		}

		stream->write_function(stream, "%s ",
							   st == SWITCH_STATUS_SUCCESS ? "+OK" : "-ERR");
		ht_purge_report_write(stream, &rep);
		stream->write_function(stream, "\n");

		goto done;
	}

	if (!strcasecmp(argv[0], "list")) {
		if (argc < 2 || zstr(argv[1]) || !strcasecmp(argv[1], "show")) {
			if (argc >= 3 && strcasecmp(argv[2], "json")) {
				stream->write_function(stream, "-USAGE: %s\n", HT_LIST_SYNTAX);
			} else {
				ht_api_list_show(stream, (argc >= 3) ? SWITCH_TRUE : SWITCH_FALSE);
			}
		} else if (!strcasecmp(argv[1], "sessions")) {
			/* live session_table text dump (spec v2 8.10); no [json] form */
			if (argc >= 3) {
				stream->write_function(stream, "-USAGE: %s\n", HT_LIST_SYNTAX);
			} else {
				ht_api_list_sessions(stream);
			}
		} else if (!strcasecmp(argv[1], "reset")) {
			ht_api_list_reset(stream);
		} else {
			stream->write_function(stream, "-USAGE: %s\n", HT_LIST_SYNTAX);
		}

		goto done;
	}

	if (!strcasecmp(argv[0], "reload")) {
		ht_api_reload(stream);
		goto done;
	}

	/*
	 * Addressed takeover of one call (spec v2 8.2): <uuid> [profile].
	 * The profile is the profile of the REQUESTED leg; the peer leg of the
	 * same call is moved together with it.
	 */
	if (ht_valid_uuid(argv[0])) {
		if (argc > 2) {
			stream->write_function(stream, "-USAGE: %s %s\n", HT_API_NAME, HT_ONE_SYNTAX);
			goto done;
		}

		ht_takeover_one(argv[0], (argc == 2 && !zstr(argv[1])) ? argv[1] : NULL, stream);
		goto done;
	}

	stream->write_function(stream, "-ERR unknown command; see: %s help\n", HT_API_NAME);

 done:
	switch_safe_free(mycmd);

	return SWITCH_STATUS_SUCCESS;
}

/* ------------------------------------------------------------------ */
/* Module lifecycle                                                   */
/* ------------------------------------------------------------------ */

SWITCH_MODULE_LOAD_FUNCTION(mod_handoff_takeover_load)
{
	switch_api_interface_t *api_interface;
	const char *su;

	*module_interface = switch_loadable_module_create_module_interface(pool, modname);

	memset(&ht_globals, 0, sizeof(ht_globals));
	ht_globals.pool = pool;
	switch_mutex_init(&ht_globals.mutex, SWITCH_MUTEX_NESTED, pool);

	/*
	 * Spec v2 13 / R10: the stable node identity is $${switchs_uuid}
	 * (vars.xml, must not change across restarts and must match the
	 * identity used by mod_handoff_cluster).
	 */
	su = switch_core_get_variable("switchs_uuid");

	if (zstr(su)) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_CRIT,
						  "handoff_takeover: global variable $${switchs_uuid} is not defined; "
						  "takeover commands will fail\n");
	} else {
		switch_copy_string(ht_globals.switchs_uuid, su, sizeof(ht_globals.switchs_uuid));
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_NOTICE,
						  "handoff_takeover: loaded, switchs_uuid=%s\n", ht_globals.switchs_uuid);
	}

	ht_history_init(pool);
	ht_config_init(pool);

	/*
	 * Permanent subscription (spec v2 11.2): this node cannot know when the
	 * target moves sessions, so it must listen from load to unload.
	 */
	ht_purge_bind_events();

	SWITCH_ADD_API(api_interface, HT_API_NAME,
				   "Take over recovery sessions of a cluster node via sofia recovery (v2)",
				   ht_api_function, HT_TAKEOVER_SYNTAX " | " HT_ONE_SYNTAX " | " HT_PURGE_SYNTAX
				   " | " HT_TEST_SYNTAX);

	return SWITCH_STATUS_SUCCESS;
}

SWITCH_MODULE_SHUTDOWN_FUNCTION(mod_handoff_takeover_shutdown)
{
	ht_purge_unbind_events();
	ht_config_destroy();
	ht_history_destroy();

	if (ht_globals.mutex) {
		switch_mutex_destroy(ht_globals.mutex);
		ht_globals.mutex = NULL;
	}

	return SWITCH_STATUS_SUCCESS;
}

/* For Emacs:
 * Local Variables:
 * mode:c
 * indent-tabs-mode:t
 * tab-width:4
 * c-basic-offset:4
 * End:
 * For VIM:
 * vim:set softtabstop=4 shiftwidth=4 tabstop=4 noet:
 */
