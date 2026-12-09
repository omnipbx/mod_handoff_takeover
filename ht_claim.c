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
 * ht_claim.c -- claim model and batch takeover (spec v2 5, 8.1, 9)
 *
 * Claim (full takeover, spec v2 5.1):
 *
 *   UPDATE recovery SET switchs_uuid='<this node>', takeover=1
 *    WHERE switchs_uuid='<source>' AND technology='sofia'
 *      AND runtime_uuid != '<this process>';
 *
 * The UPDATE is self-guarding: it rewrites switchs_uuid, so a second
 * executor serialized after the first matches no rows.
 *
 * Then, per profile (GROUP BY profile_name, spec v2 6.5), the executor
 * ht_recover_profile() rewrites metadata and runs the addressed recovery.
 */

#include "mod_handoff_takeover.h"
#include "ht_claim.h"
#include "ht_history.h"
#include "ht_recover.h"
#include "ht_config.h"
#include "ht_sql.h"

/*
 * last_* fields are read by `status` from another thread. Update them under
 * ht_globals.mutex. For uuid: NULL keeps the value, "" clears it.
 */
static void ht_globals_last_source(const char *source, const char *uuid)
{
	if (ht_globals.mutex) {
		switch_mutex_lock(ht_globals.mutex);
	}

	if (source) {
		switch_copy_string(ht_globals.last_source, source, sizeof(ht_globals.last_source));
	}

	if (uuid) {
		switch_copy_string(ht_globals.last_uuid, uuid, sizeof(ht_globals.last_uuid));
	}

	if (ht_globals.mutex) {
		switch_mutex_unlock(ht_globals.mutex);
	}
}

static void ht_globals_last_finished(uint32_t duration_ms)
{
	if (ht_globals.mutex) {
		switch_mutex_lock(ht_globals.mutex);
	}

	ht_globals.last_duration_ms = duration_ms;
	ht_globals.last_ts = switch_micro_time_now();

	if (ht_globals.mutex) {
		switch_mutex_unlock(ht_globals.mutex);
	}
}

struct ht_profile_list {
	int n;
	char names[HT_MAX_PROFILES][64];
};

static int ht_collect_profiles_cb(void *pArg, int argc, char **argv, char **columnNames)
{
	struct ht_profile_list *pl = (struct ht_profile_list *) pArg;

	if (pl->n >= HT_MAX_PROFILES || argc < 1 || zstr(argv[0])) {
		return 0;
	}

	switch_copy_string(pl->names[pl->n], argv[0], sizeof(pl->names[0]));
	pl->n++;

	return 0;
}

/* switch_cache_db_execute_sql2str() takes char *, not const char * */
static int ht_count_sql(switch_cache_db_handle_t *db, char *sql)
{
	char buf[32] = "0";
	char *errmsg = NULL;

	switch_cache_db_execute_sql2str(db, sql, buf, sizeof(buf), &errmsg);

	if (errmsg) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "handoff_takeover: SQL error: %s\n", errmsg);
		switch_safe_free(errmsg);
		return -1;
	}

	return atoi(buf);
}

/*
 * Fires the takeover outcome (spec v2 11.2).
 *
 * takeover_done -- one event per run: who moved the sessions (target), from
 * whom (source), how many were moved, and the comma-separated uuid lists of
 * the verified (`uuids`) and of the rows that did not come back
 * (`failed-uuids`). A separate takeover_failed event is fired when at least
 * one row failed, so a consumer can subscribe to failures alone.
 */
static void ht_fire_event(const char *source, const char *target,
						  int claimed, int recovered, int verified,
						  uint32_t duration_ms, switch_bool_t ok,
						  const ht_uuid_csv_t *ok_csv, const ht_uuid_csv_t *fail_csv)
{
	switch_event_t *event = NULL;
	int failed = fail_csv ? fail_csv->n : 0;

	if (ht_event_create(&event, HT_EVENT_TAKEOVER_DONE) == SWITCH_STATUS_SUCCESS) {
		switch_event_add_header_string(event, SWITCH_STACK_BOTTOM, "result", ok ? "ok" : "fail");
		switch_event_add_header_string(event, SWITCH_STACK_BOTTOM, "target", switch_str_nil(target));
		switch_event_add_header_string(event, SWITCH_STACK_BOTTOM, "source", switch_str_nil(source));
		/* kept for configurations written before target/source were added */
		switch_event_add_header_string(event, SWITCH_STACK_BOTTOM, "source-switchs-uuid", switch_str_nil(source));
		switch_event_add_header(event, SWITCH_STACK_BOTTOM, "claimed", "%d", claimed);
		switch_event_add_header(event, SWITCH_STACK_BOTTOM, "recovered", "%d", recovered);
		switch_event_add_header(event, SWITCH_STACK_BOTTOM, "verified", "%d", verified);
		switch_event_add_header(event, SWITCH_STACK_BOTTOM, "failed", "%d", failed);
		switch_event_add_header_string(event, SWITCH_STACK_BOTTOM, "uuids",
									   (ok_csv && ok_csv->buf) ? ok_csv->buf : "");
		switch_event_add_header_string(event, SWITCH_STACK_BOTTOM, "failed-uuids",
									   (fail_csv && fail_csv->buf) ? fail_csv->buf : "");
		switch_event_add_header(event, SWITCH_STACK_BOTTOM, "duration-ms", "%u", duration_ms);
		switch_event_fire(&event);
	}

	if (failed > 0 &&
		ht_event_create(&event, HT_EVENT_TAKEOVER_FAILED) == SWITCH_STATUS_SUCCESS) {
		switch_event_add_header_string(event, SWITCH_STACK_BOTTOM, "target", switch_str_nil(target));
		switch_event_add_header_string(event, SWITCH_STACK_BOTTOM, "source", switch_str_nil(source));
		switch_event_add_header(event, SWITCH_STACK_BOTTOM, "failed", "%d", failed);
		switch_event_add_header(event, SWITCH_STACK_BOTTOM, "verified", "%d", verified);
		switch_event_add_header_string(event, SWITCH_STACK_BOTTOM, "failed-uuids",
									   (fail_csv && fail_csv->buf) ? fail_csv->buf : "");
		switch_event_add_header_string(event, SWITCH_STACK_BOTTOM, "uuids",
									   (ok_csv && ok_csv->buf) ? ok_csv->buf : "");
		switch_event_fire(&event);
	}
}

/*
	* handoff_takeover::takeover_start (spec v2 11.2): fired at the very start of a
	* takeover run so a subscriber (e.g. mod_handoff_cluster) knows the recovery
	* process has begun. `kind` is "all" (`takeover <src>`) or "quota"
	* (`<src> <quota>`); source-switchs-uuid duplicates source for compatibility.
	*/
static void ht_fire_takeover_start(const char *source, const char *target, const char *kind)
{
	switch_event_t *event = NULL;

	if (ht_event_create(&event, HT_EVENT_TAKEOVER_START) == SWITCH_STATUS_SUCCESS) {
		switch_event_add_header_string(event, SWITCH_STACK_BOTTOM, "result", switch_str_nil(kind));
		switch_event_add_header_string(event, SWITCH_STACK_BOTTOM, "target", switch_str_nil(target));
		switch_event_add_header_string(event, SWITCH_STACK_BOTTOM, "source", switch_str_nil(source));
		switch_event_add_header_string(event, SWITCH_STACK_BOTTOM, "source-switchs-uuid",
									   switch_str_nil(source));
		switch_event_fire(&event);
	}
}

static switch_status_t ht_takeover_run(const char *source_switchs_uuid, uint32_t quota,
									   ht_hist_type_t hist_type, switch_stream_handle_t *stream)
{
	switch_cache_db_handle_t *db = NULL;
	struct ht_profile_list *pl = NULL;
	char *sql = NULL;
	char *errmsg = NULL;
	const char *my = ht_globals.switchs_uuid;
	switch_time_t started = switch_micro_time_now();
	uint32_t duration_ms;
	int claimed = 0, recovered = 0, verified = 0, cleaned = 0, i;
	switch_bool_t ok = SWITCH_FALSE;
	switch_status_t status = SWITCH_STATUS_SUCCESS;
	ht_uuid_csv_t ok_csv = { 0 }, fail_csv = { 0 };

	if (zstr(my)) {
		HT_WRITE(stream, "-ERR no switchs_uuid on this node\n");
		return SWITCH_STATUS_FALSE;
	}

	if (!ht_valid_uuid(source_switchs_uuid)) {
		HT_WRITE(stream, "-ERR invalid switchs_uuid\n");
		return SWITCH_STATUS_FALSE;
	}

	if (!strcasecmp(source_switchs_uuid, my)) {
		HT_WRITE(stream, "-ERR cannot take over from self\n");
		return SWITCH_STATUS_FALSE;
	}

	ht_counters_takeover_started();
	ht_globals_last_source(source_switchs_uuid, "");

	/* the recovery process starts now (spec v2 11.2) */
	ht_fire_takeover_start(source_switchs_uuid, my, "all");

	if (switch_core_db_handle(&db) != SWITCH_STATUS_SUCCESS) {
		HT_WRITE(stream, "-ERR cannot open core db\n");
		ht_counters_takeover_finished(SWITCH_FALSE, 0, NULL);
		return SWITCH_STATUS_FALSE;
	}

	/*
	 * 1. claim (spec v2 5.1, 4.2). source_switchs_uuid keeps the previous
	 * owner: it is the target of the rollback (spec v2 7.4.7). takeover=0
	 * keeps deferred rows (takeover=2) out of a new claim.
	 */
	sql = switch_mprintf("update recovery set source_switchs_uuid=switchs_uuid, "
						 "switchs_uuid='%q', takeover=1 "
						 "where switchs_uuid='%q' and technology='%q' "
						 "and takeover=0 and runtime_uuid!='%q'",
						 my, source_switchs_uuid, HT_TECHNOLOGY,
						 switch_core_get_uuid());

	if (!sql) {
		HT_WRITE(stream, "-ERR memory allocation failure\n");
		status = SWITCH_STATUS_MEMERR;
		goto done;
	}

	if (switch_cache_db_execute_sql(db, sql, &errmsg) != SWITCH_STATUS_SUCCESS) {
		HT_WRITE(stream, "-ERR claim failed: %s\n", switch_str_nil(errmsg));
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR,
						  "handoff_takeover: claim failed: %s\n", switch_str_nil(errmsg));
		switch_safe_free(errmsg);
		status = SWITCH_STATUS_FALSE;
		goto done;
	}
	switch_safe_free(sql);

	/* 2. how many rows are claimed now */
	sql = switch_mprintf("select count(*) from recovery "
						 "where technology='%q' and takeover=1 and switchs_uuid='%q'",
						 HT_TECHNOLOGY, my);

	claimed = sql ? ht_count_sql(db, sql) : -1;
	switch_safe_free(sql);

	if (claimed <= 0) {
		HT_WRITE(stream, "+OK nothing to claim from %s (no sofia recovery rows)\n", source_switchs_uuid);
		ok = SWITCH_TRUE;
		goto done;
	}

	HT_WRITE(stream, "+OK claimed %d recovery row(s) from %s\n", claimed, source_switchs_uuid);

	/* 3. profiles of the claims (spec v2 6.5) */
	pl = calloc(1, sizeof(*pl));

	if (!pl) {
		HT_WRITE(stream, "-ERR memory allocation failure\n");
		status = SWITCH_STATUS_MEMERR;
		goto done;
	}

	sql = switch_mprintf("select profile_name from recovery "
						 "where technology='%q' and takeover=1 and switchs_uuid='%q' "
						 "group by profile_name order by profile_name",
						 HT_TECHNOLOGY, my);

	if (sql) {
		switch_cache_db_execute_sql_callback(db, sql, ht_collect_profiles_cb, pl, &errmsg);

		if (errmsg) {
			switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR,
							  "handoff_takeover: profile list SQL error: %s\n", errmsg);
			switch_safe_free(errmsg);
		}
		switch_safe_free(sql);
	}

	/*
	 * 4. execute per profile. The full takeover uses a NULL filter: every
	 * claimed row of the profile is processed, which also retries leftovers
	 * of a failed run (spec v2 8.2).
	 */
	for (i = 0; i < pl->n; i++) {
		int profile_recovered = 0, profile_verified = 0, profile_cleaned = 0;

		if (ht_recover_profile(pl->names[i], NULL, &profile_recovered,
							   &profile_verified, &profile_cleaned,
							   &ok_csv, &fail_csv,
							   stream) != SWITCH_STATUS_SUCCESS) {
			HT_WRITE(stream, "-ERR profile %s: recovery failed\n", pl->names[i]);
			status = SWITCH_STATUS_FALSE;
			continue;
		}

		recovered += profile_recovered;
		verified += profile_verified;
		cleaned += profile_cleaned;
	}

	ok = (verified > 0) ? SWITCH_TRUE : SWITCH_FALSE;

 done:
 duration_ms = (uint32_t) ((switch_micro_time_now() - started) / 1000);

 ht_counters_takeover_finished(ok, recovered, (pl && pl->n > 0) ? pl->names[pl->n - 1] : NULL);

 /*
  * History is keyed by (requested type, source) and counts verified
  * sessions (spec v2 8.5). A no-op run (nothing claimed) is not recorded.
  */
 if (claimed > 0) {
 	ht_history_record(hist_type, source_switchs_uuid, quota, verified);
 }

	ht_globals_last_finished(duration_ms);

	ht_fire_event(source_switchs_uuid, my, (claimed > 0) ? claimed : 0,
				  recovered, verified, duration_ms, ok, &ok_csv, &fail_csv);

	HT_WRITE(stream, "+OK takeover from %s: claimed=%d recovered=%d verified=%d "
			 "cleaned=%d failed=%d profiles=%d duration=%ums\n",
			 source_switchs_uuid, (claimed > 0) ? claimed : 0, recovered, verified,
			 cleaned, fail_csv.n, pl ? pl->n : 0, duration_ms);

	if (fail_csv.n > 0) {
		HT_WRITE(stream, "  failed uuids: %s\n", switch_str_nil(fail_csv.buf));
	}

	if (pl) {
		free(pl);
	}
	ht_uuid_csv_free(&ok_csv);
	ht_uuid_csv_free(&fail_csv);
	switch_cache_db_release_db_handle(&db);

	return status;
}

/* ------------------------------------------------------------------ */
/* Selected-set takeover: quota and single call (spec v2 5.2, 8.2)     */
/* ------------------------------------------------------------------ */

/*
 * Result of a pairs_* query: column 1 is the uuid (mandatory), column 2 is
 * profile_name (used to group the recovery pass, spec v2 13.5).
 */
struct ht_uuid_list {
	int n;
	char uuids[HT_MAX_ROWS][HT_UUID_LEN];
	char profiles[HT_MAX_ROWS][HT_PROFILE_LEN];
};

static int ht_collect_uuids_cb(void *pArg, int argc, char **argv, char **columnNames)
{
	struct ht_uuid_list *ul = (struct ht_uuid_list *) pArg;

	if (ul->n >= HT_MAX_ROWS || argc < 1 || zstr(argv[0])) {
		return 0;
	}

	switch_copy_string(ul->uuids[ul->n], argv[0], HT_UUID_LEN);
	switch_copy_string(ul->profiles[ul->n], (argc >= 2) ? switch_str_nil(argv[1]) : "",
					   HT_PROFILE_LEN);
	ul->n++;

	return 0;
}

/*
 * Bootstrap result of source_by_uuid: DISTINCT switchs_uuid, profile_name
 * for the requested uuid. All outcomes are decided here, not in SQL, so the
 * error text can tell "not found" from "already ours" and "wrong profile".
 */
struct ht_boot {
	const char *profile;		/* requested profile (may be NULL) */
	int n;
	int owners;					/* distinct switchs_uuid values */
	char owner[64];
	switch_bool_t profile_match;
};

static int ht_bootstrap_cb(void *pArg, int argc, char **argv, char **columnNames)
{
	struct ht_boot *b = (struct ht_boot *) pArg;

	if (argc < 2 || zstr(argv[0])) {
		return 0;
	}

	if (b->n == 0) {
		switch_copy_string(b->owner, argv[0], sizeof(b->owner));
		b->owners = 1;
	} else if (strcmp(b->owner, argv[0])) {
		b->owners++;
	}

	b->n++;

	if (b->profile && !zstr(argv[1]) && !strcmp(argv[1], b->profile)) {
		b->profile_match = SWITCH_TRUE;
	}

	return 0;
}

static void ht_sql_params_system(ht_sql_params_t *params,
								 char *tech, switch_size_t techlen,
								 char *rt, switch_size_t rtlen,
								 char *tgt, switch_size_t tgtlen)
{
	memset(params, 0, sizeof(*params));
	ht_sql_quote_into(tech, techlen, HT_TECHNOLOGY);
	ht_sql_quote_into(rt, rtlen, switch_core_get_uuid());
	ht_sql_quote_into(tgt, tgtlen, ht_globals.switchs_uuid);

	params->technology = tech;
	params->runtime_uuid = rt;
	params->target = tgt;
}

/*
 * Claims and recovers an explicit uuid set (quota or single call).
 * The UPDATE is self-guarding (switchs_uuid = source) and the recovery pass
 * is scoped by the same set, so a concurrent run or a leftover claimed row
 * cannot be swept in (spec v2 8.2, 10).
 */
static switch_status_t ht_takeover_selected(const char *source, struct ht_uuid_list *ul,
											ht_hist_type_t hist_type, uint32_t quota,
											switch_stream_handle_t *stream)
{
	switch_cache_db_handle_t *db = NULL;
	const ht_config_t *cfg = NULL;
	const char **ids = NULL;
	char *list = NULL, *sql = NULL, *errmsg = NULL;
	char tech[16], rt[40], tgt[80], src[80];
	char names[HT_MAX_PROFILES][HT_PROFILE_LEN];
	int n_names = 0, i, j;
	int recovered = 0, verified = 0, cleaned = 0;
	switch_time_t started = switch_micro_time_now();
	uint32_t duration_ms;
	switch_bool_t ok = SWITCH_FALSE;
	switch_bool_t claimed_ok = SWITCH_FALSE;
	switch_status_t status = SWITCH_STATUS_SUCCESS;
	ht_sql_status_t st = HT_SQL_OK;
	ht_sql_params_t params;
	ht_uuid_csv_t ok_csv = { 0 }, fail_csv = { 0 };

	if (!ul || ul->n <= 0) {
		HT_WRITE(stream, "+OK nothing to move from %s\n", source);
		return SWITCH_STATUS_SUCCESS;
	}

	cfg = ht_config_acquire();

	if (!cfg) {
		HT_WRITE(stream, "-ERR configuration is not loaded\n");
		return SWITCH_STATUS_FALSE;
	}

	if (!(ids = calloc((size_t) ul->n, sizeof(*ids)))) {
		HT_WRITE(stream, "-ERR memory allocation failure\n");
		ht_config_release(cfg);
		return SWITCH_STATUS_MEMERR;
	}

	for (i = 0; i < ul->n; i++) {
		ids[i] = ul->uuids[i];
	}

	if (switch_core_db_handle(&db) != SWITCH_STATUS_SUCCESS) {
		HT_WRITE(stream, "-ERR cannot open core db\n");
		switch_safe_free(list);
		free(ids);
		ht_config_release(cfg);
		return SWITCH_STATUS_FALSE;
	}

	ht_counters_takeover_started();
	ht_globals_last_source(source, "");

	/* the recovery process starts now (spec v2 11.2) */
	ht_fire_takeover_start(source, ht_globals.switchs_uuid, "quota");

	ht_sql_params_system(&params, tech, sizeof(tech), rt, sizeof(rt), tgt, sizeof(tgt));
	ht_sql_quote_into(src, sizeof(src), source);
	params.source = src;

	/*
	 * A quota/single batch can exceed one IN (...) list (HT_SQL_MAX_IN_UUIDS
	 * == HT_CHUNK_MAX): claim it in chunks. The UPDATE is self-guarding, so
	 * every chunk claims only rows still owned by `source`.
	 */
	{
		int offset;

		for (offset = 0; offset < ul->n; offset += HT_SQL_MAX_IN_UUIDS) {
			int chunk_n = ul->n - offset;

			if (chunk_n > HT_SQL_MAX_IN_UUIDS) {
				chunk_n = HT_SQL_MAX_IN_UUIDS;
			}

			if (!(list = ht_sql_in_list((const char *const *) (ids + offset), chunk_n, &st))) {
				HT_WRITE(stream, "-ERR uuid list: %s\n", ht_sql_status_name(st));
				status = SWITCH_STATUS_FALSE;
				goto done;
			}

			params.list = list;
			sql = ht_sql_update(cfg, &params, &st);

			if (!sql) {
				HT_WRITE(stream, "-ERR update: %s\n", ht_sql_status_name(st));
				status = SWITCH_STATUS_FALSE;
				goto done;
			}

			if (switch_cache_db_execute_sql(db, sql, &errmsg) != SWITCH_STATUS_SUCCESS) {
				HT_WRITE(stream, "-ERR claim failed: %s\n", switch_str_nil(errmsg));
				switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR,
								  "handoff_takeover: claim failed: %s\n", switch_str_nil(errmsg));
				switch_safe_free(errmsg);
				status = SWITCH_STATUS_FALSE;
				goto done;
			}

			switch_safe_free(sql);
			switch_safe_free(list);
		}
	}

	claimed_ok = SWITCH_TRUE;

	HT_WRITE(stream, "+OK claimed %d recovery row(s) from %s\n", ul->n, source);

	/* profiles of the selected rows, first-seen order (spec v2 6.5) */
	for (i = 0; i < ul->n; i++) {
		if (zstr(ul->profiles[i])) {
			continue;
		}

		for (j = 0; j < n_names; j++) {
			if (!strcmp(names[j], ul->profiles[i])) {
				break;
			}
		}

		if (j == n_names && n_names < HT_MAX_PROFILES) {
			switch_copy_string(names[n_names++], ul->profiles[i], HT_PROFILE_LEN);
		}
	}

	{
		ht_uuid_filter_t filter;

		filter.uuids = (const char *const *) ids;
		filter.n = ul->n;

		for (i = 0; i < n_names; i++) {
			int profile_recovered = 0, profile_verified = 0, profile_cleaned = 0;

			if (ht_recover_profile(names[i], &filter, &profile_recovered,
								   &profile_verified, &profile_cleaned,
								   &ok_csv, &fail_csv,
								   stream) != SWITCH_STATUS_SUCCESS) {
				HT_WRITE(stream, "-ERR profile %s: recovery failed\n", names[i]);
				status = SWITCH_STATUS_FALSE;
				continue;
			}

			recovered += profile_recovered;
			verified += profile_verified;
			cleaned += profile_cleaned;
		}
	}

	ok = (verified > 0) ? SWITCH_TRUE : SWITCH_FALSE;

 done:
	duration_ms = (uint32_t) ((switch_micro_time_now() - started) / 1000);

	ht_counters_takeover_finished(ok, recovered, (n_names > 0) ? names[n_names - 1] : NULL);

	/*
	 * History counts VERIFIED sessions (spec v2 8.5) and is recorded only
	 * for a run that actually claimed rows: a failed UPDATE or an empty set
	 * is not a takeover.
	 */
	if (claimed_ok) {
		ht_history_record(hist_type, source, quota, verified);
	}

	ht_globals_last_finished(duration_ms);

	ht_fire_event(source, ht_globals.switchs_uuid, ul->n, recovered, verified,
				  duration_ms, ok, &ok_csv, &fail_csv);

	HT_WRITE(stream, "+OK takeover from %s: claimed=%d recovered=%d verified=%d "
			 "cleaned=%d failed=%d profiles=%d duration=%ums\n",
			 source, ul->n, recovered, verified, cleaned, fail_csv.n, n_names, duration_ms);

	if (fail_csv.n > 0) {
		HT_WRITE(stream, "  failed uuids: %s\n", switch_str_nil(fail_csv.buf));
	}

	switch_cache_db_release_db_handle(&db);
	switch_safe_free(sql);
	switch_safe_free(list);
	free(ids);
	ht_uuid_csv_free(&ok_csv);
	ht_uuid_csv_free(&fail_csv);
	ht_config_release(cfg);

	return status;
}

switch_status_t ht_takeover_all(const char *source_switchs_uuid, switch_stream_handle_t *stream)
{
	return ht_takeover_run(source_switchs_uuid, 0, HT_HIST_FULL, stream);
}

switch_status_t ht_takeover_quota(const char *source_switchs_uuid, uint32_t quota,
								  switch_stream_handle_t *stream)
{
	switch_cache_db_handle_t *db = NULL;
	const ht_config_t *cfg = NULL;
	struct ht_uuid_list *ul = NULL;
	char *sql = NULL, *errmsg = NULL;
	char tech[16], rt[40], src[80], quota_s[16];
	ht_sql_status_t st = HT_SQL_OK;
	ht_sql_params_t params;
	switch_status_t status;

	if (zstr(ht_globals.switchs_uuid)) {
		HT_WRITE(stream, "-ERR no switchs_uuid on this node\n");
		return SWITCH_STATUS_FALSE;
	}

	if (!ht_valid_uuid(source_switchs_uuid)) {
		HT_WRITE(stream, "-ERR invalid switchs_uuid\n");
		return SWITCH_STATUS_FALSE;
	}

	if (!strcasecmp(source_switchs_uuid, ht_globals.switchs_uuid)) {
		HT_WRITE(stream, "-ERR cannot take over from self\n");
		return SWITCH_STATUS_FALSE;
	}

	if (quota == 0) {
		return ht_takeover_all(source_switchs_uuid, stream);
	}

	cfg = ht_config_acquire();

	if (!cfg || !ht_config_query(cfg, "pairs_limit")) {
		HT_WRITE(stream, "-ERR quota takeover needs <queries> in the configuration\n");
		ht_config_release(cfg);
		return SWITCH_STATUS_FALSE;
	}

	if (!(ul = calloc(1, sizeof(*ul)))) {
		HT_WRITE(stream, "-ERR memory allocation failure\n");
		ht_config_release(cfg);
		return SWITCH_STATUS_MEMERR;
	}

	ht_sql_params_system(&params, tech, sizeof(tech), rt, sizeof(rt), NULL, 0);
	ht_sql_quote_into(src, sizeof(src), source_switchs_uuid);
	switch_snprintf(quota_s, sizeof(quota_s), "%u", quota);
	params.source = src;
	params.quota = quota_s;

	sql = ht_sql_render(cfg, "pairs_limit", &params, &st);

	if (!sql) {
		HT_WRITE(stream, "-ERR pairs_limit: %s\n", ht_sql_status_name(st));
		free(ul);
		ht_config_release(cfg);
		return SWITCH_STATUS_FALSE;
	}

	if (switch_core_db_handle(&db) != SWITCH_STATUS_SUCCESS) {
		HT_WRITE(stream, "-ERR cannot open core db\n");
		switch_safe_free(sql);
		free(ul);
		ht_config_release(cfg);
		return SWITCH_STATUS_FALSE;
	}

	switch_cache_db_execute_sql_callback(db, sql, ht_collect_uuids_cb, ul, &errmsg);

	if (errmsg) {
		HT_WRITE(stream, "-ERR pairs_limit: %s\n", errmsg);
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR,
						  "handoff_takeover: pairs_limit SQL error: %s\n", errmsg);
		switch_safe_free(errmsg);
		switch_safe_free(sql);
		switch_cache_db_release_db_handle(&db);
		ht_config_release(cfg);
		free(ul);
		return SWITCH_STATUS_FALSE;
	}

	switch_safe_free(sql);
	switch_cache_db_release_db_handle(&db);
	ht_config_release(cfg);

	status = ht_takeover_selected(source_switchs_uuid, ul, HT_HIST_QUOTA, quota, stream);
	free(ul);

	return status;
}

switch_status_t ht_takeover_one(const char *uuid, const char *profile,
								switch_stream_handle_t *stream)
{
	switch_cache_db_handle_t *db = NULL;
	const ht_config_t *cfg = NULL;
	struct ht_boot boot;
	struct ht_uuid_list *ul = NULL;
	char *sql = NULL, *errmsg = NULL;
	char tech[16], rt[40], uuidq[48], profq[HT_PROFILE_LEN + 4], src[80];
	ht_sql_status_t st = HT_SQL_OK;
	ht_sql_params_t params;
	switch_status_t status = SWITCH_STATUS_SUCCESS;
	const char *my = ht_globals.switchs_uuid;

	if (zstr(my)) {
		HT_WRITE(stream, "-ERR no switchs_uuid on this node\n");
		return SWITCH_STATUS_FALSE;
	}

	if (!ht_valid_uuid(uuid)) {
		HT_WRITE(stream, "-ERR invalid uuid\n");
		return SWITCH_STATUS_FALSE;
	}

	if (profile && strlen(profile) >= HT_PROFILE_LEN) {
		HT_WRITE(stream, "-ERR profile name is too long\n");
		return SWITCH_STATUS_FALSE;
	}

	cfg = ht_config_acquire();

	if (!cfg || !ht_config_query(cfg, "source_by_uuid")) {
		HT_WRITE(stream, "-ERR single-call takeover needs <queries> in the configuration\n");
		ht_config_release(cfg);
		return SWITCH_STATUS_FALSE;
	}

	if (switch_core_db_handle(&db) != SWITCH_STATUS_SUCCESS) {
		HT_WRITE(stream, "-ERR cannot open core db\n");
		ht_config_release(cfg);
		return SWITCH_STATUS_FALSE;
	}

	memset(&boot, 0, sizeof(boot));
	boot.profile = profile;

	ht_sql_params_system(&params, tech, sizeof(tech), rt, sizeof(rt), NULL, 0);
	ht_sql_quote_into(uuidq, sizeof(uuidq), uuid);
	params.uuid = uuidq;

	if (profile) {
		ht_sql_quote_into(profq, sizeof(profq), profile);
		params.profile = profq;
	}

	/* 1. bootstrap: who owns the requested uuid (all outcomes in C) */
	sql = ht_sql_render(cfg, "source_by_uuid", &params, &st);

	if (!sql) {
		HT_WRITE(stream, "-ERR source_by_uuid: %s\n", ht_sql_status_name(st));
		status = SWITCH_STATUS_FALSE;
		goto done;
	}

	switch_cache_db_execute_sql_callback(db, sql, ht_bootstrap_cb, &boot, &errmsg);

	if (errmsg) {
		HT_WRITE(stream, "-ERR SQL error: %s\n", errmsg);
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR,
						  "handoff_takeover: source_by_uuid SQL error: %s\n", errmsg);
		switch_safe_free(errmsg);
		status = SWITCH_STATUS_FALSE;
		goto done;
	}

	switch_safe_free(sql);

	if (boot.n == 0) {
		HT_WRITE(stream, "-ERR uuid %s not found in recovery (technology=%s)\n",
				 uuid, HT_TECHNOLOGY);
		status = SWITCH_STATUS_FALSE;
		goto done;
	}

	if (boot.owners > 1) {
		HT_WRITE(stream, "-ERR uuid %s is ambiguous: %d owners in recovery\n",
				 uuid, boot.owners);
		status = SWITCH_STATUS_FALSE;
		goto done;
	}

	if (!strcmp(boot.owner, my)) {
		HT_WRITE(stream, "-ERR uuid %s is already owned by this node\n", uuid);
		status = SWITCH_STATUS_FALSE;
		goto done;
	}

	if (profile && !boot.profile_match) {
		HT_WRITE(stream, "-ERR uuid %s does not belong to profile %s\n", uuid, profile);
		status = SWITCH_STATUS_FALSE;
		goto done;
	}

	HT_WRITE(stream, "+OK uuid %s: owner %s\n", uuid, boot.owner);

	if (!(ul = calloc(1, sizeof(*ul)))) {
		HT_WRITE(stream, "-ERR memory allocation failure\n");
		status = SWITCH_STATUS_MEMERR;
		goto done;
	}

	/* 2. the uuid set of the call: the requested leg and its peer */
	ht_sql_quote_into(src, sizeof(src), boot.owner);
	params.source = src;

	sql = ht_sql_render(cfg, profile ? "pairs_uuid_profile" : "pairs_uuid",
						&params, &st);

	if (!sql) {
		HT_WRITE(stream, "-ERR pairs: %s\n", ht_sql_status_name(st));
		status = SWITCH_STATUS_FALSE;
		goto done;
	}

	switch_cache_db_execute_sql_callback(db, sql, ht_collect_uuids_cb, ul, &errmsg);

	if (errmsg) {
		HT_WRITE(stream, "-ERR pairs SQL error: %s\n", errmsg);
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR,
						  "handoff_takeover: pairs SQL error: %s\n", errmsg);
		switch_safe_free(errmsg);
		status = SWITCH_STATUS_FALSE;
		goto done;
	}

	switch_safe_free(sql);

	if (ul->n == 0) {
		HT_WRITE(stream, "+OK nothing to move for uuid %s\n", uuid);
		goto done;
	}

	/* 3. claim and recover exactly this set */
	status = ht_takeover_selected(boot.owner, ul, HT_HIST_MANUAL, 0, stream);
	ht_globals_last_source(NULL, uuid);

	done:
	switch_safe_free(sql);

	if (ul) {
		free(ul);
	}

	switch_cache_db_release_db_handle(&db);
	ht_config_release(cfg);

	return status;
}
