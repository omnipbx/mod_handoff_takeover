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
 * ht_api.c -- API command bodies: help / status / version (spec v2 8)
 */

#include "mod_handoff_takeover.h"
#include "ht_api.h"
#include "ht_config.h"
#include "ht_history.h"
#include "ht_sessions.h"
#include "ht_recover.h"

static int ht_claim_count(void)
{
	switch_cache_db_handle_t *db = NULL;
	char *sql = NULL;
	char *errmsg = NULL;
	char buf[32] = "-1";
	int n = -1;

	if (zstr(ht_globals.switchs_uuid)) {
		return -1;
	}

	if (switch_core_db_handle(&db) != SWITCH_STATUS_SUCCESS) {
		return -1;
	}

	sql = switch_mprintf("select count(*) from recovery "
						 "where technology='%q' and takeover=1 and switchs_uuid='%q'",
						 HT_TECHNOLOGY, ht_globals.switchs_uuid);

	if (sql) {
		switch_cache_db_execute_sql2str(db, sql, buf, sizeof(buf), &errmsg);

		if (errmsg) {
			switch_safe_free(errmsg);
		} else {
			n = atoi(buf);
		}
		switch_safe_free(sql);
	}

	switch_cache_db_release_db_handle(&db);

	return n;
}

/* deferred rows of this node: takeover=2 (spec v2 7.4.6) */
static int ht_deferred_count(void)
{
	switch_cache_db_handle_t *db = NULL;
	char *sql = NULL;
	char *errmsg = NULL;
	char buf[32] = "-1";
	int n = -1;

	if (zstr(ht_globals.switchs_uuid)) {
		return -1;
	}

	if (switch_core_db_handle(&db) != SWITCH_STATUS_SUCCESS) {
		return -1;
	}

	sql = switch_mprintf("select count(*) from recovery "
						 "where technology='%q' and takeover=2 and switchs_uuid='%q'",
						 HT_TECHNOLOGY, ht_globals.switchs_uuid);

	if (sql) {
		switch_cache_db_execute_sql2str(db, sql, buf, sizeof(buf), &errmsg);

		if (errmsg) {
			switch_safe_free(errmsg);
		} else {
			n = atoi(buf);
		}
		switch_safe_free(sql);
	}

	switch_cache_db_release_db_handle(&db);

	return n;
}

switch_status_t ht_api_takeover_retry(switch_stream_handle_t *stream, const char *uuid)
{
	switch_cache_db_handle_t *db = NULL;
	char *sql = NULL;
	char *errmsg = NULL;
	int left;

	if (!stream) {
		return SWITCH_STATUS_FALSE;
	}

	if (zstr(ht_globals.switchs_uuid)) {
		stream->write_function(stream, "-ERR no switchs_uuid on this node\n");
		return SWITCH_STATUS_FALSE;
	}

	if (switch_core_db_handle(&db) != SWITCH_STATUS_SUCCESS) {
		stream->write_function(stream, "-ERR cannot open core db\n");
		return SWITCH_STATUS_FALSE;
	}

	if (!zstr(uuid)) {
		sql = switch_mprintf("update recovery set takeover=1 "
							 "where uuid='%q' and takeover=2 and switchs_uuid='%q' "
							 "and runtime_uuid!='%q'",
							 uuid, ht_globals.switchs_uuid, switch_core_get_uuid());
	} else {
		sql = switch_mprintf("update recovery set takeover=1 "
							 "where takeover=2 and switchs_uuid='%q' "
							 "and runtime_uuid!='%q'",
							 ht_globals.switchs_uuid, switch_core_get_uuid());
	}

	if (!sql) {
		stream->write_function(stream, "-ERR memory allocation failure\n");
		switch_cache_db_release_db_handle(&db);
		return SWITCH_STATUS_MEMERR;
	}

	if (switch_cache_db_execute_sql(db, sql, &errmsg) != SWITCH_STATUS_SUCCESS) {
		stream->write_function(stream, "-ERR retry failed: %s\n", switch_str_nil(errmsg));
		switch_safe_free(errmsg);
		switch_safe_free(sql);
		switch_cache_db_release_db_handle(&db);
		return SWITCH_STATUS_FALSE;
	}

	switch_safe_free(sql);
	switch_cache_db_release_db_handle(&db);

	left = ht_deferred_count();

	stream->write_function(stream, "+OK deferred rows re-queued (takeover=1); still deferred: %d\n",
						   left < 0 ? 0 : left);

	return SWITCH_STATUS_SUCCESS;
}

switch_status_t ht_api_help(switch_stream_handle_t *stream)
{
	stream->write_function(stream, "Usage:\n");
	stream->write_function(stream,
						   "  takeover <switchs_uuid> [quota]   claim sessions of node <switchs_uuid>\n"
						   "                                    and execute them here; quota: 0..65535\n"
						   "  takeover retry [<uuid>]           put deferred rows (takeover=2) of this\n"
						   "                                    node back into the claim queue\n"
						   "  <uuid> [profile]                  take over one call (claim a-leg + peer)\n"
						   "  purge <uuid>|all                  kill local session(s) WITHOUT signalling\n"
						   "                                    the peer (ghost cleanup after handoff)\n"
						   "  status                            runtime info + counters\n"
						   "  list show [json]                  takeover history of this node\n"
						   "  list sessions                     live session_table dump: uuid, local\n"
						   "                                    RTP ports, rtcp-mux and the bridged peer\n"
						   "  list reset                        clear the history\n"
						   "  reload                            re-read handoff_takeover.conf.xml\n"
						   "  debug on|off                      enable/disable DEBUG logging (default off)\n"
						   "  test <variables>...</variables> <profile ...>...</profile>\n"
						   "                                    apply a profile rule block to a metadata\n"
						   "                                    fragment and print the result (dry run)\n"
						   "  version                           show version\n"
						   "  help                              this list\n");
	stream->write_function(stream, "Notes:\n");
	stream->write_function(stream,
						   "  quota 0 or omitted = full takeover of the source node;\n");
	stream->write_function(stream,
						   "  quota counts sessions (a bridged pair = 2) and is selected by\n"
						   "  pairs_limit from <queries> in handoff_takeover.conf.xml;\n");
	stream->write_function(stream,
						   "  <uuid> moves the requested leg together with its peer; the optional\n"
						   "  profile is the profile of the REQUESTED leg, not of the call;\n");
	stream->write_function(stream,
						   "  claims live in the `recovery` table: takeover=1, switchs_uuid=<this node>;\n");
	stream->write_function(stream,
						   "  media addresses are rewritten in recovery.metadata before recovery\n"
						   "  (local_media_ip := RTP-IP, advertised_media_ip := Ext-RTP-IP);\n");
	stream->write_function(stream,
						   "  recovery.metadata is the CDR payload: <adds> carries CDR fields\n"
						   "  that are not in metadata, <removes> can destroy CDR fields;\n");
	stream->write_function(stream,
						   "  purge sets suppress_bye on the session AND on its bridged partner, then\n"
						   "  renames the session, removes the local channels/calls/sip_dialogs rows of\n"
						   "  the old uuid and only then hangs up, so the recovery row survives and no\n"
						   "  BYE is sent for either leg; 'purge all' marks every local session first\n"
						   "  and also kills legitimate calls;\n");

	return SWITCH_STATUS_SUCCESS;
}

switch_status_t ht_api_status(switch_stream_handle_t *stream)
{
	const ht_config_t *cfg;
	int claims = ht_claim_count();

	stream->write_function(stream, "+OK %s %s\n", HT_MODNAME, HT_VERSION);
	stream->write_function(stream, "  switchs_uuid:       %s\n",
						   zstr(ht_globals.switchs_uuid) ? "(not set)" : ht_globals.switchs_uuid);
	stream->write_function(stream, "  technology:         %s\n", HT_TECHNOLOGY);
	stream->write_function(stream, "  debug:              %s\n", ht_globals.debug ? "on" : "off");

	if (claims < 0) {
		stream->write_function(stream, "  claims:             n/a\n");
	} else {
		stream->write_function(stream, "  claims:             %d\n", claims);
	}

	{
		int deferred = ht_deferred_count();

		if (deferred < 0) {
			stream->write_function(stream, "  deferred:           n/a\n");
		} else {
			stream->write_function(stream, "  deferred:           %d (takeover=2)\n", deferred);
		}
	}

	stream->write_function(stream, "  takeovers:          started=%llu ok=%llu failed=%llu\n",
						   (unsigned long long) ht_globals.takeovers_started,
						   (unsigned long long) ht_globals.takeovers_ok,
						   (unsigned long long) ht_globals.takeovers_failed);
	stream->write_function(stream, "  sessions recovered: total=%llu\n",
						   (unsigned long long) ht_globals.sessions_recovered_total);

	if (!zstr(ht_globals.last_source)) {
		stream->write_function(stream, "  last:               source=%s profile=%s uuid=%s duration=%ums\n",
							   ht_globals.last_source,
							   zstr(ht_globals.last_profile) ? "-" : ht_globals.last_profile,
							   zstr(ht_globals.last_uuid) ? "-" : ht_globals.last_uuid,
							   ht_globals.last_duration_ms);
	}

	cfg = ht_config_acquire();

	if (cfg) {
		stream->write_function(stream,
							   "  rules:              profiles=%d vars=%d adds=%d removes=%d skipped=%d\n",
							   cfg->n_profiles, cfg->n_vars, cfg->n_adds, cfg->n_removes, cfg->n_skipped);
		stream->write_function(stream,
							   "  queries:            %d (%s)%s\n",
							   cfg->n_queries,
							   zstr(cfg->sql_mode) ? "select-then-update" : cfg->sql_mode,
							   cfg->n_queries ? "" : " -- <uuid> and quota are unavailable");
		stream->write_function(stream, "  config:             %s%s\n",
							   cfg->loaded ? "" : "(not loaded) ", cfg->path);
		stream->write_function(stream, "  config-generation:  %u\n", cfg->generation);
		ht_config_release(cfg);
	} else {
		stream->write_function(stream, "  rules:              n/a\n");
	}

	stream->write_function(stream, "  history:            %d entries\n", ht_history_count());

	return SWITCH_STATUS_SUCCESS;
}

switch_status_t ht_api_list_show(switch_stream_handle_t *stream, switch_bool_t json)
{
	if (json) {
		ht_history_show_json(stream);
	} else {
		int deferred = ht_deferred_count();

		ht_history_show_text(stream);

		/*
		 * Spec v2 8.5: deferred rows are not part of the history, but the
		 * operator must see them -- they stay in the DB until `takeover retry`.
		 */
		stream->write_function(stream, "deferred (takeover=2): %d\n",
							   deferred < 0 ? 0 : deferred);
	}

	return SWITCH_STATUS_SUCCESS;
}

/* ------------------------------------------------------------------ */
/* list sessions (spec v2 8.10)                                       */
/* ------------------------------------------------------------------ */

static int ht_api_sessions_cmp_uuid(const void *a, const void *b)
{
	const ht_session_snap_t *sa = (const ht_session_snap_t *) a;
	const ht_session_snap_t *sb = (const ht_session_snap_t *) b;

	return strcmp(sa->uuid, sb->uuid);
}

/*
 * One media endpoint column:
 *
 *   10.0.0.5:16400              bind address, advertised == local
 *   10.0.0.5:16400->203.0.113.7 bind address + advertised_media_ip (NAT/Ext-RTP-IP)
 *   (10.0.0.5:16400)            CF_PROXY_MODE: port reserved, media goes direct
 *   -                           no port reserved
 *
 * CF_PROXY_MEDIA is a relay through this node, so it prints as a plain
 * ip:port, not in brackets.
 */
static void ht_api_sessions_media_str(const ht_session_snap_t *s, int port,
									  char *buf, switch_size_t len)
{
	char addr[80];

	if (port <= 0) {
		switch_copy_string(buf, "-", len);
		return;
	}

	if (zstr(s->local_media_ip)) {
		switch_snprintf(addr, sizeof(addr), "?:%d", port);
	} else {
		switch_snprintf(addr, sizeof(addr), "%s:%d", s->local_media_ip, port);
	}

	if (s->bypass) {
		switch_snprintf(buf, len, "(%s)", addr);
	} else if (!zstr(s->advertised_media_ip) && strcmp(s->advertised_media_ip, s->local_media_ip)) {
		switch_snprintf(buf, len, "%s->%s", addr, s->advertised_media_ip);
	} else {
		switch_copy_string(buf, addr, len);
	}
}

static const char *ht_api_sessions_mux_str(switch_bool_t mux)
{
	return mux ? "yes" : "no";
}

/*
 * Plain text only: the dump is capped at HT_SESSION_PORTS_MAX (4096) rows and
 * a silently truncated JSON array would be worse than a truncated table, so
 * there is deliberately no [json] form. Consumers parse the columns.
 */
switch_status_t ht_api_list_sessions(switch_stream_handle_t *stream)
{
	ht_sessions_t snap;
	int i;

	if (!stream) {
		return SWITCH_STATUS_FALSE;
	}

	if (ht_sessions_snapshot(NULL, HT_SESSION_PORTS_MAX, &snap) != SWITCH_STATUS_SUCCESS) {
		stream->write_function(stream, "-ERR unable to snapshot session_table\n");
		return SWITCH_STATUS_FALSE;
	}

	if (snap.n > 1) {
		qsort(snap.items, (size_t) snap.n, sizeof(snap.items[0]), ht_api_sessions_cmp_uuid);
	}

	stream->write_function(stream, "+OK %d local session(s) in session_table (this process only)%s\n",
						   snap.n, snap.truncated ? " -- TRUNCATED" : "");
	stream->write_function(stream,
						   "%-36s  %-40s  %-40s  %-8s  %-36s\n",
						   "uuid", "local_media_ip:port", "local_video_ip:port", "rtcp-mux",
						   "uuid (partner)");

	for (i = 0; i < snap.n; i++) {
		const ht_session_snap_t *s = &snap.items[i];
		char media[96], video[96];
		const char *partner = "-";

		ht_api_sessions_media_str(s, s->local_media_port, media, sizeof(media));
		ht_api_sessions_media_str(s, s->local_video_port, video, sizeof(video));

		if (!zstr(s->partner_uuid)) {
			partner = s->partner_uuid;
		}

		stream->write_function(stream, "%-36s  %-40s  %-40s  %-8s  %-36s\n",
							   s->uuid, media, video,
							   s->bypass ? "-" : ht_api_sessions_mux_str(s->rtcp_mux),
							   partner);
	}

	ht_sessions_free(&snap);

	return SWITCH_STATUS_SUCCESS;
}

switch_status_t ht_api_list_reset(switch_stream_handle_t *stream)
{
	int n = ht_history_reset();

	stream->write_function(stream, "+OK history cleared (%d entries)\n", n);

	return SWITCH_STATUS_SUCCESS;
}

/*
 * Observability (spec v2 8.7): fire handoff_takeover::config_reload after every
 * reload attempt. Headers: result=ok|failed, generation, profiles, changed.
 * schema-version comes from ht_event_create().
 */
static void ht_api_fire_config_reload(switch_bool_t ok, uint32_t generation,
									  int profiles, switch_bool_t changed)
{
	switch_event_t *event = NULL;

	if (ht_event_create(&event, HT_EVENT_CONFIG_RELOAD) == SWITCH_STATUS_SUCCESS) {
		switch_event_add_header_string(event, SWITCH_STACK_BOTTOM, "result", ok ? "ok" : "failed");
		switch_event_add_header(event, SWITCH_STACK_BOTTOM, "generation", "%u", generation);
		switch_event_add_header(event, SWITCH_STACK_BOTTOM, "profiles", "%d", profiles);
		switch_event_add_header_string(event, SWITCH_STACK_BOTTOM, "changed",
									   changed ? "true" : "false");
		switch_event_fire(&event);
	}
}

switch_status_t ht_api_reload(switch_stream_handle_t *stream)
{
	char err[256] = "";
	switch_bool_t changed = SWITCH_FALSE;
	const ht_config_t *cfg;
	const char *xml_err = NULL;
	uint32_t generation = 0;
	int profiles = 0;

	if (ht_config_reload(err, sizeof(err), &changed) != SWITCH_STATUS_SUCCESS) {
		stream->write_function(stream,
							   "-ERR configuration reload failed: %s (previous configuration kept)\n",
							   err);
		ht_api_fire_config_reload(SWITCH_FALSE, 0, 0, changed);
		return SWITCH_STATUS_FALSE;
	}

	cfg = ht_config_acquire();

	if (cfg) {
		const ht_profile_rules_t *pr;

		generation = cfg->generation;
		profiles = cfg->n_profiles;

		stream->write_function(stream,
							   "+OK configuration reloaded (generation=%u, profiles=%d, vars=%d, "
							   "adds=%d, removes=%d, skipped=%d)\n",
							   cfg->generation, cfg->n_profiles, cfg->n_vars, cfg->n_adds,
							   cfg->n_removes, cfg->n_skipped);

		/* effective per-profile policy, so the applied state is visible */
		for (pr = cfg->profiles; pr; pr = pr->next) {
			char rp[32];

			stream->write_function(stream,
								   "   profile %s/%s restore-point=%s allow-record-route=%s\n",
								   pr->name, pr->direction,
								   ht_config_restore_point_str(pr, rp, sizeof(rp)),
								   pr->allow_record_route ? "true" : "false");
		}

		ht_config_release(cfg);
	} else {
		stream->write_function(stream, "+OK configuration reloaded\n");
	}

	/*
	 * Always rebuild the core configuration tree (freeswitch.xml + its
	 * includes) so the whole hierarchy stays consistent after the module's own
	 * file was re-read (spec v2 8.7). Previously this ran only when the module
	 * file changed, which left the core cache stale on unrelated edits.
	 */
	if (switch_xml_reload(&xml_err) == SWITCH_STATUS_SUCCESS) {
		stream->write_function(stream, "   xml_reload: ok\n");
	} else {
		stream->write_function(stream, "   xml_reload: warning: %s\n", switch_str_nil(xml_err));
	}

	ht_api_fire_config_reload(SWITCH_TRUE, generation, profiles, changed);

	return SWITCH_STATUS_SUCCESS;
}

static int ht_api_rule_count(const ht_rule_t *r)
{
	int n = 0;

	for (; r; r = r->next) {
		n++;
	}

	return n;
}

/*
 * Spec v2 8.12: `test <variables>...</variables> <profile ...>...</profile>`.
 * The profile block is parsed by the real config parser (ht_config_parse_profile)
 * and its rules are applied by the same pass as a live takeover
 * (ht_recover_apply_rules), so the result matches production behaviour.
 * Builtin media rewrite and the sip_invite_record_route gate are not applied:
 * this command tests the configured rules only.
 */
switch_status_t ht_api_test(switch_stream_handle_t *stream, const char *args)
{
	char *wrapped = NULL;
	switch_xml_t root = NULL, variables = NULL, prof = NULL;
	ht_profile_rules_t *rules = NULL;
	ht_recovery_ctx_t rctx;
	char err[256] = "";
	char *out = NULL;

	if (zstr(args)) {
		stream->write_function(stream, "-USAGE: %s\n", HT_TEST_SYNTAX);
		return SWITCH_STATUS_FALSE;
	}

	/*
	 * Wrap both fragments in a synthetic root: let the XML parser (not a
	 * substring search) find the block boundary. A CDATA value may legally
	 * contain the literal text "</variables>", which strstr() would mistake
	 * for the end of the block.
	 */
	if (!(wrapped = switch_mprintf("<root>%s</root>", args))) {
		stream->write_function(stream, "-ERR memory allocation failure\n");
		return SWITCH_STATUS_MEMERR;
	}

	if (!(root = switch_xml_parse_str_dup(wrapped))) {
		stream->write_function(stream, "-ERR <variables>/<profile> are not well-formed XML\n");
		goto fail;
	}

	if (!(variables = switch_xml_child(root, "variables"))) {
		stream->write_function(stream, "-ERR no <variables> element found\n");
		goto fail;
	}

	if (!(prof = switch_xml_child(root, "profile"))) {
		stream->write_function(stream, "-ERR no <profile> element found\n");
		goto fail;
	}

	if (ht_config_parse_profile(prof, &rules, err, sizeof(err)) != SWITCH_STATUS_SUCCESS) {
		/* err is a char[]: switch_str_nil(err) would trip -Werror=address */
		stream->write_function(stream, "-ERR profile: %s\n",
							   err[0] ? err : "invalid <profile>");
		goto fail;
	}

	memset(&rctx, 0, sizeof(rctx));
	rctx.uuid = "test";
	rctx.hostname = "test";
	rctx.profile_name = rules->name;
	rctx.runtime_uuid = "test";
	rctx.technology = HT_TECHNOLOGY;
	rctx.takeover = "1";
	rctx.switchs_uuid = zstr(ht_globals.switchs_uuid) ? "test" : ht_globals.switchs_uuid;
	rctx.source_switchs_uuid = "test";
	rctx.source_local_ip = "127.0.0.1";

	ht_recover_apply_rules(variables, rules, &rctx, rules->name, rules->direction);

	if (!(out = switch_xml_toxml_nolock(variables, SWITCH_FALSE))) {
		stream->write_function(stream, "-ERR cannot serialize the result\n");
		goto fail;
	}

	stream->write_function(stream,
						   "+OK profile=%s direction=%s allow-record-route=%s "
						   "rules={renames:%d variables:%d removes:%d adds:%d}\n",
						   rules->name, rules->direction,
						   rules->allow_record_route ? "true" : "false",
						   ht_api_rule_count(rules->renames),
						   ht_api_rule_count(rules->vars),
						   ht_api_rule_count(rules->removes),
						   ht_api_rule_count(rules->adds));
	stream->write_function(stream, "%s\n", out);

	ht_profile_rules_free(rules);
	switch_xml_free(root);
	switch_safe_free(out);
	free(wrapped);

	return SWITCH_STATUS_SUCCESS;

	 fail:
	ht_profile_rules_free(rules);
	switch_xml_free(root);
	switch_safe_free(out);
	free(wrapped);

	return SWITCH_STATUS_FALSE;
}

switch_status_t ht_api_version(switch_stream_handle_t *stream)
{
	stream->write_function(stream, "+OK %s %s\n", HT_MODNAME, HT_VERSION);

	return SWITCH_STATUS_SUCCESS;
}
