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
 * ht_sql.c -- external SQL templates: ${param} substitution and IN lists
 * (spec v2 13.5)
 *
 * Single-pass substitution is the security property here: values inserted by
 * this file are never re-scanned, so a uuid or a profile name containing
 * "${list}" cannot expand anything. Fragments are expanded at load time for
 * the same reason (see ht_config.c).
 */

#include <string.h>
#include <stdlib.h>

#include "mod_handoff_takeover.h"
#include "ht_config.h"
#include "ht_sql.h"

static const char *const ht_sql_param_names[] = {
	"target", "source", "uuid", "profile",
	"technology", "runtime_uuid", "quota", "list", NULL
};

static const char *const ht_sql_param_keys[] = {
	"${target}", "${source}", "${uuid}", "${profile}",
	"${technology}", "${runtime_uuid}", "${quota}", "${list}", NULL
};

static const char *ht_sql_param_get(const ht_sql_params_t *p, const char *name)
{
	if (!p || !name) {
		return NULL;
	}

	if (!strcmp(name, "target")) {
		return p->target;
	}
	if (!strcmp(name, "source")) {
		return p->source;
	}
	if (!strcmp(name, "uuid")) {
		return p->uuid;
	}
	if (!strcmp(name, "profile")) {
		return p->profile;
	}
	if (!strcmp(name, "technology")) {
		return p->technology;
	}
	if (!strcmp(name, "runtime_uuid")) {
		return p->runtime_uuid;
	}
	if (!strcmp(name, "quota")) {
		return p->quota;
	}
	if (!strcmp(name, "list")) {
		return p->list;
	}

	return NULL;
}

char *ht_sql_replace(const char *src, const char *const *keys,
					 const char *const *vals, int n)
{
	size_t cap, len = 0;
	char *out;
	const char *p = src;

	if (!src) {
		return NULL;
	}

	cap = strlen(src) + 64;
	out = malloc(cap);

	if (!out) {
		return NULL;
	}

	while (*p) {
		int i, hit = -1;
		size_t add;
		const char *val = NULL;

		for (i = 0; i < n; i++) {
			size_t klen;

			if (!keys[i] || !vals[i]) {
				continue;
			}

			klen = strlen(keys[i]);

			if (klen && !strncmp(p, keys[i], klen)) {
				hit = i;
				break;
			}
		}

		if (hit >= 0) {
			val = vals[hit];
			add = strlen(val);
		} else {
			add = 1;
		}

		if (len + add + 1 > HT_SQL_MAX_LEN) {
			free(out);
			return NULL;
		}

		if (len + add + 1 > cap) {
			size_t ncap = cap;
			char *tmp;

			while (ncap < len + add + 1) {
				ncap *= 2;
			}

			if (ncap > HT_SQL_MAX_LEN + 1) {
				ncap = HT_SQL_MAX_LEN + 1;
			}

			if (!(tmp = realloc(out, ncap))) {
				free(out);
				return NULL;
			}

			out = tmp;
			cap = ncap;
		}

		if (hit >= 0) {
			memcpy(out + len, val, add);
			len += add;
			p += strlen(keys[hit]);
		} else {
			out[len++] = *p++;
		}
	}

	out[len] = '\0';

	return out;
}

void ht_sql_quote_into(char *dst, switch_size_t dstlen, const char *value)
{
	char *q;

	if (!dst || !dstlen) {
		return;
	}

	q = switch_mprintf("'%q'", switch_str_nil(value));

	if (!q) {
		dst[0] = '\0';
		return;
	}

	switch_copy_string(dst, q, dstlen);
	switch_safe_free(q);
}

char *ht_sql_render(const ht_config_t *cfg, const char *id,
					const ht_sql_params_t *params, ht_sql_status_t *status)
{
	const ht_sql_query_t *q;
	const char *keys[8];
	const char *vals[8];
	char *out;
	int n = 0, i;

	if (status) {
		*status = HT_SQL_OK;
	}

	if (!cfg || zstr(id)) {
		if (status) {
			*status = HT_SQL_MISSING;
		}
		return NULL;
	}

	q = ht_config_query(cfg, id);

	if (!q || zstr(q->sql)) {
		if (status) {
			*status = HT_SQL_MISSING;
		}
		return NULL;
	}

	for (i = 0; ht_sql_param_names[i]; i++) {
		const char *v = ht_sql_param_get(params, ht_sql_param_names[i]);

		if (!v) {
			continue;
		}

		keys[n] = ht_sql_param_keys[i];
		vals[n] = v;
		n++;
	}

	out = ht_sql_replace(q->sql, keys, vals, n);

	if (!out) {
		if (status) {
			*status = HT_SQL_TOO_LONG;
		}
		return NULL;
	}

	return out;
}

char *ht_sql_in_list(const char *const *uuids, int n, ht_sql_status_t *status)
{
	size_t cap, len = 0;
	char *out;
	int i;

	if (status) {
		*status = HT_SQL_OK;
	}

	if (!uuids || n <= 0) {
		if (status) {
			*status = HT_SQL_EMPTY;
		}
		return NULL;
	}

	if (n > HT_SQL_MAX_IN_UUIDS) {
		if (status) {
			*status = HT_SQL_TOO_LONG;
		}
		return NULL;
	}

	cap = (size_t) n * (HT_UUID_LEN + 4) + 1;
	out = malloc(cap);

	if (!out) {
		if (status) {
			*status = HT_SQL_MEMERR;
		}
		return NULL;
	}

	out[0] = '\0';

	for (i = 0; i < n; i++) {
		char *q;
		size_t qlen;

		if (zstr(uuids[i])) {
			continue;
		}

		q = switch_mprintf("'%q'", uuids[i]);

		if (!q) {
			free(out);
			if (status) {
				*status = HT_SQL_MEMERR;
			}
			return NULL;
		}

		qlen = strlen(q);

		if (len + qlen + 2 > cap) {
			char *tmp = realloc(out, len + qlen + 2);

			if (!tmp) {
				switch_safe_free(q);
				free(out);
				if (status) {
					*status = HT_SQL_MEMERR;
				}
				return NULL;
			}

			out = tmp;
			cap = len + qlen + 2;
		}

		if (len) {
			out[len++] = ',';
		}

		memcpy(out + len, q, qlen);
		len += qlen;
		out[len] = '\0';

		switch_safe_free(q);

		if (len > HT_SQL_MAX_LEN) {
			free(out);
			if (status) {
				*status = HT_SQL_TOO_LONG;
			}
			return NULL;
		}
	}

	if (!len) {
		free(out);
		if (status) {
			*status = HT_SQL_EMPTY;
		}
		return NULL;
	}

	return out;
}

char *ht_sql_update(const ht_config_t *cfg, const ht_sql_params_t *params,
					ht_sql_status_t *status)
{
	char *base = NULL, *tail = NULL, *out = NULL;
	ht_sql_status_t st = HT_SQL_OK;

	if (status) {
		*status = HT_SQL_OK;
	}

	if (!params || zstr(params->target) || zstr(params->source)) {
		if (status) {
			*status = HT_SQL_EMPTY;
		}
		return NULL;
	}

	if (params->list && zstr(params->list)) {
		if (status) {
			*status = HT_SQL_EMPTY;
		}
		return NULL;
	}

	base = ht_sql_render(cfg, "update_base", params, &st);

	if (!base) {
		if (status) {
			*status = st;
		}
		return NULL;
	}

	if (params->list) {
		tail = ht_sql_render(cfg, "update_tail", params, &st);

		if (!tail) {
			switch_safe_free(base);
			if (status) {
				*status = st;
			}
			return NULL;
		}

		out = switch_mprintf("%s %s", base, tail);
		switch_safe_free(tail);
		switch_safe_free(base);
	} else {
		out = base;
	}

	if (!out) {
		if (status) {
			*status = HT_SQL_MEMERR;
		}
		return NULL;
	}

	if (strlen(out) > HT_SQL_MAX_LEN) {
		switch_safe_free(out);
		if (status) {
			*status = HT_SQL_TOO_LONG;
		}
		return NULL;
	}

	return out;
}

const char *ht_sql_status_name(ht_sql_status_t status)
{
	switch (status) {
	case HT_SQL_OK:
		return "ok";
	case HT_SQL_MISSING:
		return "query is not configured";
	case HT_SQL_EMPTY:
		return "nothing to apply";
	case HT_SQL_TOO_LONG:
		return "statement is too long";
	case HT_SQL_MEMERR:
		return "memory allocation failure";
	default:
		break;
	}

	return "unknown error";
}
