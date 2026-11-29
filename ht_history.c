/*
 * FreeSWITCH Modular Media Switching Software Library / Soft-Switch Application
 * Copyright (C) 2005-2026, Anthony Minessale II <anthm@freeswitch.org>
 *
 * Version: MPL 2.0
 *
 * Contributor(s):
 * Filippov Anatoliy <error.email@mail.ru>
 *
 * ht_history.c -- in-memory takeover history (spec v2 8.5, 8.6)
 *
 * One entry per (type, source switchs_uuid). Every run updates `last_ts`,
 * increments `runs` and adds the verified session count. Capacity is
 * HT_HISTORY_MAX entries; when a new pair appears and the table is full, the
 * oldest entry (by last_ts) is evicted with a WARNING (spec v2 8.5).
 */

#include <stdlib.h>

#include "mod_handoff_takeover.h"
#include "ht_history.h"

struct ht_hist_entry {
	ht_hist_type_t type;
	char source[64];
	uint32_t quota;
	int sessions;
	int runs;
	switch_time_t last_ts;
};

static struct ht_hist_entry ht_hist[HT_HISTORY_MAX];
static int ht_hist_n = 0;
static switch_mutex_t *ht_hist_mutex = NULL;

const char *ht_history_type_name(ht_hist_type_t type)
{
	switch (type) {
	case HT_HIST_FULL:
		return "full";
	case HT_HIST_QUOTA:
		return "quota";
	case HT_HIST_MANUAL:
		return "manual";
	default:
		return "?";
	}
}

switch_status_t ht_history_init(switch_memory_pool_t *pool)
{
	if (!ht_hist_mutex) {
		switch_mutex_init(&ht_hist_mutex, SWITCH_MUTEX_NESTED, pool);
	}

	ht_hist_n = 0;
	memset(ht_hist, 0, sizeof(ht_hist));

	return SWITCH_STATUS_SUCCESS;
}

void ht_history_destroy(void)
{
	if (ht_hist_mutex) {
		switch_mutex_lock(ht_hist_mutex);
	}

	ht_hist_n = 0;
	memset(ht_hist, 0, sizeof(ht_hist));

	if (ht_hist_mutex) {
		switch_mutex_unlock(ht_hist_mutex);
		switch_mutex_destroy(ht_hist_mutex);
		ht_hist_mutex = NULL;
	}
}

static struct ht_hist_entry *ht_hist_find(ht_hist_type_t type, const char *source)
{
	int i;

	for (i = 0; i < ht_hist_n; i++) {
		if (ht_hist[i].type == type && !strcmp(ht_hist[i].source, source)) {
			return &ht_hist[i];
		}
	}

	return NULL;
}

void ht_history_record(ht_hist_type_t type, const char *source,
					   uint32_t quota, int sessions)
{
	struct ht_hist_entry *e;
	int i;

	if (zstr(source)) {
		return;
	}

	if (ht_hist_mutex) {
		switch_mutex_lock(ht_hist_mutex);
	}

	if ((e = ht_hist_find(type, source)) == NULL) {
		if (ht_hist_n < HT_HISTORY_MAX) {
			e = &ht_hist[ht_hist_n++];
		} else {
			int oldest = 0;

			for (i = 1; i < ht_hist_n; i++) {
				if (ht_hist[i].last_ts < ht_hist[oldest].last_ts) {
					oldest = i;
				}
			}

			switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
							  "handoff_takeover: history is full, evicting %s/%s\n",
							  ht_history_type_name(ht_hist[oldest].type),
							  ht_hist[oldest].source);
			e = &ht_hist[oldest];
		}

		memset(e, 0, sizeof(*e));
		e->type = type;
		switch_copy_string(e->source, source, sizeof(e->source));
		e->quota = quota;
	}

	e->sessions += (sessions > 0) ? sessions : 0;
	e->runs++;
	e->last_ts = switch_micro_time_now();

	if (type == HT_HIST_QUOTA) {
		e->quota = quota;
	}

	if (ht_hist_mutex) {
		switch_mutex_unlock(ht_hist_mutex);
	}
}

static void ht_hist_fmt_text(switch_time_t ts, char *buf, switch_size_t len)
{
	switch_time_exp_t tm;
	switch_size_t retsize = 0;

	switch_time_exp_lt(&tm, ts);
	switch_strftime(buf, &retsize, len, "%Y-%m-%d %H:%M:%S", &tm);
}

static void ht_hist_fmt_iso(switch_time_t ts, char *buf, switch_size_t len)
{
	char tmp[64];
	switch_time_exp_t tm;
	switch_size_t retsize = 0;
	size_t n;

	switch_time_exp_lt(&tm, ts);
	switch_strftime(tmp, &retsize, sizeof(tmp), "%Y-%m-%dT%H:%M:%S%z", &tm);

	n = strlen(tmp);

	/* %z yields +0300; the spec (v2 8.5) shows +03:00 */
	if (n >= 5 && (tmp[n - 5] == '+' || tmp[n - 5] == '-')) {
		switch_snprintf(buf, len, "%.*s%c%c%c:%c%c",
						(int) (n - 5), tmp,
						tmp[n - 5], tmp[n - 4], tmp[n - 3], tmp[n - 2], tmp[n - 1]);
	} else {
		switch_copy_string(buf, tmp, len);
	}
}

static int ht_hist_cmp_asc(const void *a, const void *b)
{
	const struct ht_hist_entry *ea = (const struct ht_hist_entry *) a;
	const struct ht_hist_entry *eb = (const struct ht_hist_entry *) b;

	if (ea->last_ts < eb->last_ts) {
		return -1;
	}
	if (ea->last_ts > eb->last_ts) {
		return 1;
	}

	return 0;
}

void ht_history_show_text(switch_stream_handle_t *stream)
{
	struct ht_hist_entry copy[HT_HISTORY_MAX];
	int n, i;

	if (!stream) {
		return;
	}

	if (ht_hist_mutex) {
		switch_mutex_lock(ht_hist_mutex);
	}

	n = ht_hist_n;
	if (n > 0) {
		memcpy(copy, ht_hist, sizeof(copy[0]) * n);
	}

	if (ht_hist_mutex) {
		switch_mutex_unlock(ht_hist_mutex);
	}

	if (n == 0) {
		stream->write_function(stream, "+OK no takeovers recorded\n");
		return;
	}

	qsort(copy, n, sizeof(copy[0]), ht_hist_cmp_asc);

	stream->write_function(stream,
						   "+OK handoff_takeover history (%d entries, this node only)\n", n);
	stream->write_function(stream,
						   "last takeover        type    source switchs_uuid                   sessions  quota\n");

	for (i = 0; i < n; i++) {
		char ts[32] = "";

		ht_hist_fmt_text(copy[i].last_ts, ts, sizeof(ts));

		if (copy[i].type == HT_HIST_QUOTA) {
			stream->write_function(stream, "%s  %-6s  %s  %-8d  %u\n",
								   ts, ht_history_type_name(copy[i].type),
								   copy[i].source, copy[i].sessions, copy[i].quota);
		} else {
			stream->write_function(stream, "%s  %-6s  %s  %-8d  -\n",
								   ts, ht_history_type_name(copy[i].type),
								   copy[i].source, copy[i].sessions);
		}
	}
}

void ht_history_show_json(switch_stream_handle_t *stream)
{
	struct ht_hist_entry copy[HT_HISTORY_MAX];
	cJSON *root = NULL, *entries = NULL;
	char *json = NULL;
	const char *node;
	int n, i;

	if (!stream) {
		return;
	}

	if (ht_hist_mutex) {
		switch_mutex_lock(ht_hist_mutex);
	}

	n = ht_hist_n;
	if (n > 0) {
		memcpy(copy, ht_hist, sizeof(copy[0]) * n);
	}

	if (ht_hist_mutex) {
		switch_mutex_unlock(ht_hist_mutex);
	}

	if (n > 0) {
		qsort(copy, n, sizeof(copy[0]), ht_hist_cmp_asc);
	}

	root = cJSON_CreateObject();

	if (!root) {
		stream->write_function(stream, "-ERR memory allocation failure\n");
		return;
	}

	node = switch_core_get_hostname();
	cJSON_AddStringToObject(root, "node", zstr(node) ? "" : node);
	cJSON_AddStringToObject(root, "switchs_uuid",
							zstr(ht_globals.switchs_uuid) ? "" : ht_globals.switchs_uuid);

	entries = cJSON_AddArrayToObject(root, "entries");

	if (!entries) {
		cJSON_Delete(root);
		stream->write_function(stream, "-ERR memory allocation failure\n");
		return;
	}

	for (i = 0; i < n; i++) {
		cJSON *item = cJSON_CreateObject();
		char ts[64] = "";

		if (!item) {
			continue;
		}

		ht_hist_fmt_iso(copy[i].last_ts, ts, sizeof(ts));

		cJSON_AddStringToObject(item, "last", ts);
		cJSON_AddStringToObject(item, "type", ht_history_type_name(copy[i].type));
		cJSON_AddStringToObject(item, "source", copy[i].source);
		cJSON_AddNumberToObject(item, "sessions", (double) copy[i].sessions);

		if (copy[i].type == HT_HIST_QUOTA) {
			cJSON_AddNumberToObject(item, "quota", (double) copy[i].quota);
		} else {
			cJSON_AddNullToObject(item, "quota");
		}

		cJSON_AddNumberToObject(item, "runs", (double) copy[i].runs);

		cJSON_AddItemToArray(entries, item);
	}

	json = cJSON_PrintUnformatted(root);
	cJSON_Delete(root);

	if (!json) {
		stream->write_function(stream, "-ERR JSON serialization failure\n");
		return;
	}

	stream->write_function(stream, "%s\n", json);
	cJSON_free(json);
}

int ht_history_reset(void)
{
	int n;

	if (ht_hist_mutex) {
		switch_mutex_lock(ht_hist_mutex);
	}

	n = ht_hist_n;
	ht_hist_n = 0;
	memset(ht_hist, 0, sizeof(ht_hist));

	if (ht_hist_mutex) {
		switch_mutex_unlock(ht_hist_mutex);
	}

	return n;
}

int ht_history_count(void)
{
	int n;

	if (ht_hist_mutex) {
		switch_mutex_lock(ht_hist_mutex);
	}

	n = ht_hist_n;

	if (ht_hist_mutex) {
		switch_mutex_unlock(ht_hist_mutex);
	}

	return n;
}
