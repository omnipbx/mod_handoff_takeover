/*
 * FreeSWITCH Modular Media Switching Software Library / Soft-Switch Application
 * Copyright (C) 2005-2026, Anthony Minessale II <anthm@freeswitch.org>
 *
 * Version: MPL 2.0
 *
 * Contributor(s):
 * Filippov Anatoliy <error.email@mail.ru>
 *
 * ht_purge.c -- silent local session termination (spec v2 10.2, 12 R8)
 *
 * See ht_purge.h for the sequence and for why the rename must happen before
 * the hangup.
 */

#include <stdlib.h>
#include <string.h>

#include "mod_handoff_takeover.h"
#include "ht_sessions.h"
#include "ht_purge.h"
#include "ht_recover.h"
#include "ht_config.h"

/*
 * The list form (API `purge all`, a local snapshot) is not bound by the 64 KiB
 * ESL packet: it may carry up to HT_SESSION_PORTS_MAX entries. The CSV/event
 * form stays at HT_PURGE_MAX_UUIDS (== HT_CHUNK_MAX), because one event must
 * fit the ESL packet.
 */
#define HT_PURGE_MAX_LIST_UUIDS HT_SESSION_PORTS_MAX

/*
 * Pick a temporary uuid that is guaranteed to be absent from session_table.
 * The value must be exactly SWITCH_UUID_FORMATTED_LENGTH chars: the endpoint
 * keeps its own copy in sofia_private.uuid_str[SWITCH_UUID_FORMATTED_LENGTH+1].
 */
static void ht_purge_tmp_uuid(char *buf, switch_size_t len)
{
	for (;;) {
		switch_core_session_t *session;

		switch_uuid_str(buf, len);

		if (!(session = switch_core_session_locate(buf))) {
			return;
		}

		switch_core_session_rwunlock(session);
	}
}

static void ht_purge_local_sql(switch_cache_db_handle_t *db, const char *uuid,
							   const char *hostname, ht_purge_report_t *rep)
{
	char *sql;

	if (!db) {
		return;
	}

	sql = switch_mprintf("delete from channels where uuid='%q' and hostname='%q'",
						 uuid, hostname);
	if (sql) {
		switch_cache_db_execute_sql(db, sql, NULL);
		switch_safe_free(sql);
	}

	sql = switch_mprintf("delete from calls where (caller_uuid='%q' or callee_uuid='%q') and hostname='%q'",
						 uuid, uuid, hostname);
	if (sql) {
		switch_cache_db_execute_sql(db, sql, NULL);
		switch_safe_free(sql);
	}

	/*
	 * sip_dialogs exists only when a sofia profile has presence enabled.
	 * A missing table must not fail the purge, hence the ignored error.
	 */
	sql = switch_mprintf("delete from sip_dialogs where uuid='%q' and hostname='%q'",
						 uuid, hostname);
	if (sql) {
		switch_cache_db_execute_sql(db, sql, NULL);
		switch_safe_free(sql);
	}

	rep->sql_cleaned++;
}

/*
 * Mark one session as silent: no BYE and no CDR.
 *
 *   suppress_bye  -> mod_sofia patch skips nua_bye/nua_cancel/nua_respond
 *   process_cdr   -> switch_core_session_reporting_state() sees a false
 *                    SWITCH_PROCESS_CDR_VARIABLE and sets do_extra_handlers=0
 *                    (switch_core_state_machine.c:876-908), so no CDR module
 *                    is invoked for this leg. The CHANNEL_HANGUP_COMPLETE
 *                    event is still fired; it carries variable_process_cdr
 *                    for platform-side filtering.
 *
 * The caller owns the read lock.
 */
static void ht_purge_mark(switch_core_session_t *session)
{
	if (!session) {
		return;
	}

	switch_channel_set_variable(switch_core_session_get_channel(session),
								"suppress_bye", "true");
	switch_channel_set_variable(switch_core_session_get_channel(session),
								"process_cdr", "false");
}

/*
 * Mark the bridged partner of `channel`: no BYE and no CDR.
 *
 * The partner is NOT killed here: sofia_on_hangup() kicks it through
 * tech_pvt->kick when our session goes down. That kick calls
 * switch_channel_hangup() on the partner, whose own sofia_on_hangup() would
 * send a BYE unless "suppress_bye" is already set on it. Marking the partner
 * before our hangup is therefore what makes the whole call go silent and
 * keeps the partner leg out of the CDR stream.
 */
static void ht_purge_suppress_partner(switch_channel_t *channel, const char *self_uuid,
									  ht_purge_report_t *rep)
{
	char partner[SWITCH_UUID_FORMATTED_LENGTH + 1];
	const char *puuid;
	switch_core_session_t *psession;

	if (!(puuid = switch_channel_get_partner_uuid_copy(channel, partner, sizeof(partner)))) {
		return;
	}

	if (zstr(puuid) || !strcmp(puuid, self_uuid)) {
		return;
	}

	if (!(psession = switch_core_session_locate(puuid))) {
		return;
	}

	ht_purge_mark(psession);
	rep->partners++;

	HT_DEBUG("handoff_takeover: partner %s marked suppress_bye (for %s)\n", puuid, self_uuid);

	switch_core_session_rwunlock(psession);
}

static switch_status_t ht_purge_one(switch_cache_db_handle_t *db, const char *uuid,
									int timeout_ms, ht_purge_report_t *rep)
{
	switch_core_session_t *session;
	switch_channel_t *channel;
	const char *hostname = switch_core_get_switchname();
	char tmp[SWITCH_UUID_FORMATTED_LENGTH + 1];
	uint32_t waited = 0;
	switch_bool_t gone = SWITCH_FALSE;

	if (zstr(uuid)) {
		return SWITCH_STATUS_FALSE;
	}

	if (!(session = switch_core_session_locate(uuid))) {
		return SWITCH_STATUS_SUCCESS;	/* already gone: idempotent */
	}

	rep->found++;

	ht_purge_tmp_uuid(tmp, sizeof(tmp));

	channel = switch_core_session_get_channel(session);

	/* 1. suppress signalling and CDR before the hangup */
	ht_purge_mark(session);

	/*
	 * 1a. mark the bridged partner as well: our hangup kicks it, and without
	 * the flag its own sofia_on_hangup() would send a BYE.
	 */
	ht_purge_suppress_partner(channel, uuid, rep);

	/* 2. remove the local SQL traces of the old uuid (this node only) */
	ht_purge_local_sql(db, uuid, hostname, rep);

	/* 3. free the old uuid */
	if (switch_core_session_set_uuid(session, tmp) != SWITCH_STATUS_SUCCESS) {
		switch_core_session_rwunlock(session);
		rep->failed++;
		return SWITCH_STATUS_FALSE;
	}

	rep->renamed++;

	/* 4. terminate without BYE */
	switch_channel_hangup(channel, SWITCH_CAUSE_NORMAL_CLEARING);
	switch_core_session_rwunlock(session);

	/* 5. wait until the session really leaves session_table */
	if (timeout_ms < HT_PURGE_POLL_MS) {
		timeout_ms = HT_PURGE_POLL_MS;
	}

	while (waited < (uint32_t) timeout_ms) {
		switch_core_session_t *probe;

		if (!(probe = switch_core_session_locate(tmp))) {
			gone = SWITCH_TRUE;
			break;
		}

		switch_core_session_rwunlock(probe);
		switch_sleep(HT_PURGE_POLL_MS * 1000);
		waited += HT_PURGE_POLL_MS;
	}

	if (!gone) {
		switch_core_session_t *probe;

		if (!(probe = switch_core_session_locate(tmp))) {
			gone = SWITCH_TRUE;
		} else {
			switch_core_session_rwunlock(probe);
		}
	}

	if (waited > rep->max_wait_ms) {
		rep->max_wait_ms = waited;
	}

	if (!gone) {
		rep->timeouts++;
		HT_DEBUG("handoff_takeover: purge timeout for %s (tmp %s, %ums)\n",
				 uuid, tmp, waited);
		return SWITCH_STATUS_FALSE;
	}

	rep->purged++;
	HT_DEBUG("handoff_takeover: purged %s (tmp %s, %ums)\n", uuid, tmp, waited);

	return SWITCH_STATUS_SUCCESS;
}

/* Valid unique uuids of a raw list, in first-seen order. */
static int ht_purge_collect(const char *const *uuids, int n,
							char (*out)[HT_UUID_LEN], int max)
{
	int i, j, m = 0;

	for (i = 0; i < n && m < max; i++) {
		const char *u = uuids[i];
		switch_bool_t dup = SWITCH_FALSE;

		if (zstr(u) || !ht_valid_uuid(u)) {
			continue;
		}

		for (j = 0; j < m; j++) {
			if (!strcasecmp(out[j], u)) {
				dup = SWITCH_TRUE;
				break;
			}
		}

		if (dup) {
			continue;
		}

		switch_copy_string(out[m], u, HT_UUID_LEN);
		m++;
	}

	return m;
}

/*
 * Core of the purge: kills the list and, when the lists are non-NULL, records
 * each uuid as cleaned (found and extinguished) or failed (absent, rename
 * error or timeout) for the sessions_purge_done ack. The lists grow on demand
 * (ht_uuid_csv_t), so a full 1024-uuid batch is reported without truncation.
 */
static switch_status_t ht_purge_kill_list_ex(const char *const *uuids, int n,
											 ht_purge_report_t *rep,
											 ht_uuid_csv_t *cleaned,
											 ht_uuid_csv_t *failed)
{
	ht_purge_report_t local;
	switch_cache_db_handle_t *db = NULL;
	switch_status_t status = SWITCH_STATUS_SUCCESS;
	char (*list)[HT_UUID_LEN] = NULL;
	switch_bool_t *was_marked = NULL;
	int m, i;

	if (!rep) {
		rep = &local;
	}

	memset(rep, 0, sizeof(*rep));

	if (!uuids || n <= 0) {
		return SWITCH_STATUS_SUCCESS;
	}

	if (n > HT_PURGE_MAX_LIST_UUIDS) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
						  "handoff_takeover: purge list has %d entries, limit is %d; "
						  "the rest is ignored\n", n, HT_PURGE_MAX_LIST_UUIDS);
		n = HT_PURGE_MAX_LIST_UUIDS;
	}

	if (!(list = calloc((size_t) n, sizeof(*list)))) {
		rep->failed++;
		return SWITCH_STATUS_MEMERR;
	}

	m = ht_purge_collect(uuids, n, list, n);
	rep->requested = m;

	if (!(was_marked = calloc((size_t) (m > 0 ? m : 1), sizeof(*was_marked)))) {
		free(list);
		rep->failed++;
		return SWITCH_STATUS_MEMERR;
	}

	if (switch_core_db_handle(&db) != SWITCH_STATUS_SUCCESS) {
		db = NULL;
	}

	/*
	 * Phase 1: mark every target AND its bridged partner BEFORE the first
	 * kill. The first hangup kicks its partner (sofia_on_hangup,
	 * tech_pvt->kick); an unmarked partner would send a BYE.
	 */
	for (i = 0; i < m; i++) {
		switch_core_session_t *session;

		if (!(session = switch_core_session_locate(list[i]))) {
			continue;
		}

		was_marked[i] = SWITCH_TRUE;
		ht_purge_mark(session);
		ht_purge_suppress_partner(switch_core_session_get_channel(session), list[i], rep);
		rep->marked++;

		switch_core_session_rwunlock(session);
	}

	/* Phase 2: kill one by one and classify the outcome. */
	for (i = 0; i < m; i++) {
		switch_core_session_t *probe;
		switch_bool_t present = SWITCH_FALSE;

		if ((probe = switch_core_session_locate(list[i]))) {
			present = SWITCH_TRUE;
			switch_core_session_rwunlock(probe);
		}

		if (!present) {
			/*
			 * Both legs of a bridge can be in the list: killing the first one
			 * makes the core kick the second, so by its turn locate() is NULL.
			 * If it was marked in phase 1, it was extinguished as a side
			 * effect -- count it as cleaned and remove its local SQL rows.
			 */
			if (was_marked[i]) {
				ht_purge_local_sql(db, list[i], switch_core_get_switchname(), rep);
				ht_uuid_csv_add(cleaned, list[i]);
				rep->purged++;
			} else {
				ht_uuid_csv_add(failed, list[i]);
			}
			continue;
		}

		if (ht_purge_one(db, list[i], HT_PURGE_TIMEOUT_MS, rep) == SWITCH_STATUS_SUCCESS) {
			ht_uuid_csv_add(cleaned, list[i]);
		} else {
			ht_uuid_csv_add(failed, list[i]);
			status = SWITCH_STATUS_FALSE;
		}
	}

	free(was_marked);
	free(list);

	if (db) {
		switch_cache_db_release_db_handle(&db);
	}

	return status;
}

switch_status_t ht_uuid_kill_list(const char *const *uuids, int n, ht_purge_report_t *rep)
{
	return ht_purge_kill_list_ex(uuids, n, rep, NULL, NULL);
}

static switch_status_t ht_purge_kill_csv_ex(const char *csv, ht_purge_report_t *rep,
											ht_uuid_csv_t *cleaned, ht_uuid_csv_t *failed)
{
	ht_purge_report_t local;
	char *buf = NULL;
	char *argv[HT_PURGE_MAX_UUIDS];
	unsigned int n, i;
	switch_status_t status;

	if (!rep) {
		rep = &local;
	}

	memset(rep, 0, sizeof(*rep));

	if (zstr(csv)) {
		return SWITCH_STATUS_SUCCESS;
	}

	{
		const char *p;
		unsigned int items = 1;

		for (p = csv; *p; p++) {
			if (*p == ',') {
				items++;
			}
		}

		if (items > HT_PURGE_MAX_UUIDS) {
			switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
							  "handoff_takeover: purge csv has %u entries, limit is %d; "
							  "the rest is ignored (send in chunks)\n",
							  items, HT_PURGE_MAX_UUIDS);
		}
	}

	if (!(buf = strdup(csv))) {
		rep->failed++;
		return SWITCH_STATUS_MEMERR;
	}

	n = switch_separate_string(buf, ',', argv, HT_PURGE_MAX_UUIDS);

	/* trim surrounding blanks: "a, b" is a normal hand-written list */
	for (i = 0; i < n; i++) {
		char *p = argv[i];
		char *e;

		while (*p == ' ' || *p == '\t') {
			p++;
		}

		e = p + strlen(p);

		while (e > p && (e[-1] == ' ' || e[-1] == '\t')) {
			*--e = '\0';
		}

		argv[i] = p;
	}

	status = ht_purge_kill_list_ex((const char *const *) argv, (int) n, rep,
								   cleaned, failed);
	free(buf);

	return status;
}

switch_status_t ht_uuid_kill_csv(const char *csv, ht_purge_report_t *rep)
{
	return ht_purge_kill_csv_ex(csv, rep, NULL, NULL);
}

switch_status_t ht_uuid_kill(const char *uuid, ht_purge_report_t *rep)
{
	const char *one[1];

	if (zstr(uuid)) {
		return ht_uuid_kill_all(rep);
	}

	one[0] = uuid;

	return ht_uuid_kill_list(one, 1, rep);
}

switch_status_t ht_uuid_kill_all(ht_purge_report_t *rep)
{
	ht_purge_report_t local;
	ht_sessions_t snap;
	switch_status_t status = SWITCH_STATUS_SUCCESS;
	const char **ids = NULL;
	int i;

	if (!rep) {
		rep = &local;
	}

	memset(rep, 0, sizeof(*rep));

	/*
	 * "All" means every session currently in this process. It is a
	 * deliberate split-brain recovery tool, not a routine operation:
	 * legitimate local calls are killed too.
	 */
	if (ht_sessions_snapshot(NULL, HT_SESSION_PORTS_MAX, &snap) != SWITCH_STATUS_SUCCESS) {
		rep->failed++;
		return SWITCH_STATUS_FALSE;
	}

	switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_NOTICE,
					  "handoff_takeover: purge-all requested, %d local session(s)\n", snap.n);

	if (snap.n > 0) {
		if (!(ids = calloc((size_t) snap.n, sizeof(*ids)))) {
			ht_sessions_free(&snap);
			rep->failed++;
			return SWITCH_STATUS_MEMERR;
		}

		for (i = 0; i < snap.n; i++) {
			ids[i] = snap.items[i].uuid;
		}

		status = ht_uuid_kill_list(ids, snap.n, rep);
		free(ids);
	}

	ht_sessions_free(&snap);

	return status;
}

/* ------------------------------------------------------------------ */
/* handoff_takeover::sessions_purge subscription (spec v2 11.2)        */
/* ------------------------------------------------------------------ */

static switch_event_node_t *ht_sessions_purge_node = NULL;

struct ht_purge_job {
	char *csv;					/* may be NULL for an empty chunk */
	char target[64];
	char source[64];
	char batch_id[64];			/* schema 2: shared id of the whole batch */
	int chunk_index;			/* schema 2: 0-based index of this chunk */
	int chunk_total;			/* schema 2: number of chunks in the batch */
	switch_bool_t ack_lists;	/* include uuids_cleaned/uuids_failed in the ack */
	switch_memory_pool_t *thd_pool;	/* private pool for the thread attributes */
};

/*
 * Publish handoff_takeover::sessions_purge_done locally on the source
 * (spec v2 11.2.1). The target receives the same event over ESL and re-fires
 * it on its own node, so both sides report one uniform ack.
 *
 * Schema 2: one done per chunk, carrying the shared batch-id and
 * chunk-index/chunk-total. The uuid lists travel in the body.
 */
static void ht_purge_fire_done(const char *source, const char *target,
							   const char *batch_id, int chunk_index, int chunk_total,
							   const char *cleaned, const char *failed,
							   int n_cleaned, int n_failed, switch_bool_t include_lists)
{
	switch_event_t *event = NULL;
	char idx[16], ttl[16];

	switch_snprintf(idx, sizeof(idx), "%d", chunk_index);
	switch_snprintf(ttl, sizeof(ttl), "%d", chunk_total);

	if (ht_event_create_v(&event, HT_EVENT_SESSIONS_PURGE_DONE,
						  HT_EVENT_SCHEMA_VERSION_CHUNKED) == SWITCH_STATUS_SUCCESS) {
		switch_event_add_header_string(event, SWITCH_STACK_BOTTOM, "target", switch_str_nil(target));
		switch_event_add_header_string(event, SWITCH_STACK_BOTTOM, "source", switch_str_nil(source));
		switch_event_add_header_string(event, SWITCH_STACK_BOTTOM, "batch-id", switch_str_nil(batch_id));
		switch_event_add_header_string(event, SWITCH_STACK_BOTTOM, "chunk-index", idx);
		switch_event_add_header_string(event, SWITCH_STACK_BOTTOM, "chunk-total", ttl);
		/* This is the source's real ack, so result is always "ok". */
		switch_event_add_header_string(event, SWITCH_STACK_BOTTOM, "result", "ok");

		switch_event_add_header(event, SWITCH_STACK_BOTTOM, "cleaned", "%d", n_cleaned);
		switch_event_add_header(event, SWITCH_STACK_BOTTOM, "failed", "%d", n_failed);

		/* ack-lists=false keeps the event small: counters only. */
		if (include_lists) {
			char *body = switch_mprintf("cleaned:%s\nfailed:%s\n",
										switch_str_nil(cleaned), switch_str_nil(failed));

			if (body) {
				switch_event_add_body(event, "%s", body);
				free(body);
			}
		}

		switch_event_fire(&event);
	}
}

static void *SWITCH_THREAD_FUNC ht_purge_job_run(switch_thread_t *thread, void *obj)
{
	struct ht_purge_job *job = (struct ht_purge_job *) obj;
	ht_purge_report_t rep;
	switch_status_t status;
	ht_uuid_csv_t cleaned = { 0 };
	ht_uuid_csv_t failed = { 0 };

	(void) thread;

	status = ht_purge_kill_csv_ex(job->csv, &rep, &cleaned, &failed);

	switch_log_printf(SWITCH_CHANNEL_LOG,
					  status == SWITCH_STATUS_SUCCESS ? SWITCH_LOG_NOTICE : SWITCH_LOG_WARNING,
					  "handoff_takeover: sessions_purge from %s: batch=%s chunk=%d/%d "
					  "requested=%d found=%d purged=%d timeouts=%d failed=%d result=%s\n",
					  switch_str_nil(job->target), switch_str_nil(job->batch_id),
					  job->chunk_index, job->chunk_total,
					  rep.requested, rep.found, rep.purged, rep.timeouts, rep.failed,
					  status == SWITCH_STATUS_SUCCESS ? "Ok" : "Failed");

	ht_purge_fire_done(job->source, job->target, job->batch_id,
					   job->chunk_index, job->chunk_total,
					   cleaned.buf, failed.buf, cleaned.n, failed.n, job->ack_lists);

	ht_uuid_csv_free(&cleaned);
	ht_uuid_csv_free(&failed);
	free(job->csv);

	if (job->thd_pool) {
		switch_core_destroy_memory_pool(&job->thd_pool);
	}

	free(job);

	return NULL;
}

/*
 * The schema-2 request carries the CSV in the event body. Accept both the raw
 * CSV ("a,b,c") and a "uuids:<csv>" line, and fall back to the schema-1
 * header. Returns a malloc'ed string or NULL.
 */
static char *ht_purge_event_uuids(switch_event_t *event)
{
	const char *body = switch_event_get_body(event);
	const char *uuids = switch_event_get_header(event, "uuids");
	const char *p;
	const char *e;
	char *out;

	if (zstr(uuids) && !zstr(body)) {
		p = (!strncasecmp(body, "uuids:", 6)) ? body + 6 : body;

		if ((e = strchr(p, '\n'))) {
			while (e > p && (e[-1] == '\r' || e[-1] == ' ' || e[-1] == '\t')) {
				e--;
			}
		} else {
			e = p + strlen(p);
			while (e > p && (e[-1] == '\r' || e[-1] == ' ' || e[-1] == '\t')) {
				e--;
			}
		}

		if (e > p) {
			out = malloc((size_t) (e - p) + 1);
			if (out) {
				memcpy(out, p, (size_t) (e - p));
				out[e - p] = '\0';
			}
			return out;
		}
	}

	return zstr(uuids) ? NULL : strdup(uuids);
}

/*
 * The source node listens permanently: it cannot know when the target will
 * move sessions. A wrong/foreign event (source != this node, target == this
 * node) is ignored without touching session_table. A schema-2 empty chunk
 * (no uuids) is still processed so its done event is published.
 */
static void ht_on_sessions_purge(switch_event_t *event)
{
	const char *src = switch_event_get_header(event, "source");
	const char *target = switch_event_get_header(event, "target");
	const char *batch = switch_event_get_header(event, "batch-id");
	const char *cidx = switch_event_get_header(event, "chunk-index");
	const char *ctot = switch_event_get_header(event, "chunk-total");
	const char *self = ht_globals.switchs_uuid;
	struct ht_purge_job *job;
	switch_threadattr_t *thd_attr = NULL;
	switch_thread_t *thread = NULL;
	switch_memory_pool_t *thd_pool = NULL;
	char *uuids;
	switch_bool_t chunked = (!zstr(batch) || !zstr(cidx) || !zstr(ctot));

	if (zstr(self) || zstr(src) || strcasecmp(src, self)) {
		HT_DEBUG("handoff_takeover: sessions_purge ignored: source=%s self=%s\n",
				 switch_str_nil(src), switch_str_nil(self));
		return;
	}

	if (!zstr(target) && !strcasecmp(target, self)) {
		HT_DEBUG("handoff_takeover: sessions_purge ignored: target==self\n");
		return;
	}

	uuids = ht_purge_event_uuids(event);

	if (zstr(uuids) && !chunked) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
						  "handoff_takeover: sessions_purge without uuids\n");
		free(uuids);
		return;
	}

	if (!(job = calloc(1, sizeof(*job)))) {
		free(uuids);
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR,
						  "handoff_takeover: sessions_purge: out of memory\n");
		return;
	}

	job->csv = uuids;			/* NULL is a valid empty chunk */
	switch_copy_string(job->target, switch_str_nil(target), sizeof(job->target));
	switch_copy_string(job->source, switch_str_nil(src), sizeof(job->source));
	switch_copy_string(job->batch_id, switch_str_nil(batch), sizeof(job->batch_id));
	job->chunk_index = zstr(cidx) ? 0 : atoi(cidx);
	job->chunk_total = zstr(ctot) ? 1 : atoi(ctot);
	if (job->chunk_total < 1) {
		job->chunk_total = 1;
	}
	job->ack_lists = SWITCH_TRUE;

	{
		const ht_config_t *cfg = ht_config_acquire();

		if (cfg) {
			job->ack_lists = cfg->esl_ack_lists;
			ht_config_release(cfg);
		}
	}

	/*
	 * kill_list may wait up to HT_PURGE_TIMEOUT_MS per uuid: never block the
	 * event delivery thread. Run it detached.
	 */
	/*
	 * Thread attributes are used only at switch_thread_create(); allocate them
	 * from a private pool so a stream of sessions_purge events does not grow
	 * ht_globals.pool. The job destroys the pool when the thread ends.
	 */
	if (switch_core_new_memory_pool(&thd_pool) == SWITCH_STATUS_SUCCESS &&
		switch_threadattr_create(&thd_attr, thd_pool) == SWITCH_STATUS_SUCCESS &&
		thd_attr &&
		switch_threadattr_detach_set(thd_attr, 1) == SWITCH_STATUS_SUCCESS) {
		if (switch_thread_create(&thread, thd_attr, ht_purge_job_run, job,
								 ht_globals.pool) == SWITCH_STATUS_SUCCESS) {
			job->thd_pool = thd_pool;
			return;
		}

		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
						  "handoff_takeover: sessions_purge: cannot start thread, "
						  "running inline\n");
	}

	if (thd_pool) {
		switch_core_destroy_memory_pool(&thd_pool);
	}

	ht_purge_job_run(NULL, job);
}

switch_status_t ht_purge_bind_events(void)
{
	if (ht_sessions_purge_node) {
		return SWITCH_STATUS_SUCCESS;
	}

	if (switch_event_bind_removable("handoff_takeover", SWITCH_EVENT_CUSTOM,
									"handoff_takeover::sessions_purge",
									ht_on_sessions_purge, NULL,
									&ht_sessions_purge_node) != SWITCH_STATUS_SUCCESS) {
		ht_sessions_purge_node = NULL;
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR,
						  "handoff_takeover: cannot bind handoff_takeover::sessions_purge\n");
		return SWITCH_STATUS_FALSE;
	}

	switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_NOTICE,
					  "handoff_takeover: subscribed to handoff_takeover::sessions_purge\n");

	return SWITCH_STATUS_SUCCESS;
}

void ht_purge_unbind_events(void)
{
	if (ht_sessions_purge_node) {
		switch_event_unbind(&ht_sessions_purge_node);
		ht_sessions_purge_node = NULL;
	}
}

void ht_purge_report_write(switch_stream_handle_t *stream, const ht_purge_report_t *rep)
{
	if (!stream || !rep) {
		return;
	}

	stream->write_function(stream,
						   "requested=%d found=%d renamed=%d purged=%d "
						   "timeouts=%d failed=%d cleaned=%d partners=%d marked=%d wait=%ums",
						   rep->requested, rep->found, rep->renamed, rep->purged,
						   rep->timeouts, rep->failed, rep->sql_cleaned,
						   rep->partners, rep->marked, rep->max_wait_ms);
}
