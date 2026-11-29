/*
 * FreeSWITCH Modular Media Switching Software Library / Soft-Switch Application
 * Copyright (C) 2005-2026, Anthony Minessale II <anthm@freeswitch.org>
 *
 * Version: MPL 2.0
 *
 * Contributor(s):
 * Filippov Anatoliy <error.email@mail.ru>
 *
 * ht_sql.h -- external SQL templates: ${param} substitution and IN lists
 *
 * Spec v2 13: the SQL lives in <queries> of handoff_takeover.conf.xml and is
 * rendered here. Substitution is single-pass: a substituted value is never
 * scanned for further ${...} occurrences, so a value cannot inject a
 * placeholder. Fragments are expanded at configuration load time for the
 * same reason (ht_config.c).
 *
 * Parameter values are passed PRE-QUOTED (the caller wraps them with
 * ht_sql_quote_into(), i.e. '...'), so the templates contain
 *
 *     ... WHERE uuid = ${uuid}
 *
 * and never deal with quoting themselves. HT_TECHNOLOGY / runtime uuid are
 * system parameters filled by the module, never by the operator.
 */

#ifndef _HT_SQL_H_
#define _HT_SQL_H_

#include "mod_handoff_takeover.h"
#include "ht_config.h"

typedef enum {
	HT_SQL_OK = 0,
	HT_SQL_MISSING,				/* <query id="..."> is not configured */
	HT_SQL_EMPTY,				/* nothing to substitute / empty list */
	HT_SQL_TOO_LONG,			/* HT_SQL_MAX_LEN exceeded */
	HT_SQL_MEMERR
} ht_sql_status_t;

typedef struct ht_sql_params {
	const char *target;			/* 'this node' */
	const char *source;			/* 'current owner' */
	const char *uuid;			/* 'requested uuid' */
	const char *profile;		/* 'requested leg profile' */
	const char *technology;		/* system: 'sofia' */
	const char *runtime_uuid;	/* system: this process uuid */
	const char *quota;			/* decimal */
	const char *list;			/* 'u1','u2' (no parentheses) */
} ht_sql_params_t;

/*
 * Single-pass multi-replacement. keys[]/vals[] must have n entries; NULL
 * entries are skipped. Returns a malloc'd string or NULL (memory / length).
 */
char *ht_sql_replace(const char *src, const char *const *keys,
					 const char *const *vals, int n);

/* Writes 'value' (single quotes included); empty/NULL becomes ''. */
void ht_sql_quote_into(char *dst, switch_size_t dstlen, const char *value);

/*
 * Renders the configured query `id` with the given parameters.
 * *status receives HT_SQL_MISSING when the id is unknown.
 */
char *ht_sql_render(const ht_config_t *cfg, const char *id,
					const ht_sql_params_t *params, ht_sql_status_t *status);

/*
 * Renders "update_base" and, when params->list is not NULL, appends
 * "update_tail" with ${list}. Returns NULL with *status == HT_SQL_EMPTY when
 * list is an empty string (IN () would be a syntax error).
 */
char *ht_sql_update(const ht_config_t *cfg, const ht_sql_params_t *params,
					ht_sql_status_t *status);

/* Builds 'u1','u2',... ; *status == HT_SQL_EMPTY for n <= 0. */
char *ht_sql_in_list(const char *const *uuids, int n, ht_sql_status_t *status);

const char *ht_sql_status_name(ht_sql_status_t status);

#endif /* _HT_SQL_H_ */
