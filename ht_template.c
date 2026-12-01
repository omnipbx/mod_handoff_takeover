/*
 * FreeSWITCH Modular Media Switching Software Library / Soft-Switch Application
 * Copyright (C) 2005-2026, Anthony Minessale II <anthm@freeswitch.org>
 *
 * Version: MPL 2.0
 *
 * Contributor(s):
 * Filippov Anatoliy <error.email@mail.ru>
 *
 * ht_template.c -- metadata value templates (spec v2 7.8.10)
 *
 * One deterministic pass: literal text and placeholders are split into a
 * linked list, the regexp of every placeholder is compiled once with the
 * FreeSWITCH wrapper (switch_regex_compile) and freed immediately. At
 * expansion time the regexp is performed against the referenced PLAIN value
 * and the first capture group (or the whole match) is substituted.
 */

#include <stdarg.h>

#include "mod_handoff_takeover.h"
#include "ht_template.h"

#define HT_TPL_PREFIX_VARIABLES "{variables."
#define HT_TPL_PREFIX_VARIABLES_LEN 11
#define HT_TPL_PREFIX_RECOVERY "{recovery."
#define HT_TPL_PREFIX_RECOVERY_LEN 10

static void ht_tpl_set_err(char *err, switch_size_t errlen, const char *fmt, ...)
{
	va_list ap;

	if (!err || !errlen) {
		return;
	}

	va_start(ap, fmt);
	switch_vsnprintf(err, errlen, fmt, ap);
	va_end(ap);
}

static switch_bool_t ht_tpl_name_char(unsigned char c, switch_bool_t first)
{
	if (first) {
		return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '_';
	}

	return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
		(c >= '0' && c <= '9') || c == '_';
}

static switch_bool_t ht_tpl_match_prefix(const char *p, ht_tpl_kind_t *kind, switch_size_t *len)
{
	if (!strncmp(p, HT_TPL_PREFIX_VARIABLES, HT_TPL_PREFIX_VARIABLES_LEN)) {
		*kind = HT_TPL_VARIABLES;
		*len = HT_TPL_PREFIX_VARIABLES_LEN;
		return SWITCH_TRUE;
	}

	if (!strncmp(p, HT_TPL_PREFIX_RECOVERY, HT_TPL_PREFIX_RECOVERY_LEN)) {
		*kind = HT_TPL_RECOVERY;
		*len = HT_TPL_PREFIX_RECOVERY_LEN;
		return SWITCH_TRUE;
	}

	return SWITCH_FALSE;
}

static switch_bool_t ht_tpl_regexp_ok(const char *regexp, char *err, switch_size_t errlen)
{
	int code = 0;
	unsigned int offset = 0;
	switch_regex_t *re = NULL;

	re = switch_regex_compile(regexp, 0, &code, &offset, NULL);

	if (!re) {
		ht_tpl_set_err(err, errlen, "regexp error at offset %u (code %d)", offset, code);
		return SWITCH_FALSE;
	}

	switch_regex_free(re);

	return SWITCH_TRUE;
}

static switch_status_t ht_tpl_add_part(ht_template_t *tpl, ht_tpl_kind_t kind,
									   const char *text, switch_size_t text_len,
									   const char *name, switch_size_t name_len,
									   const char *regexp, switch_size_t regexp_len,
									   char *err, switch_size_t errlen)
{
	ht_tpl_part_t *part, *tail;

	if (tpl->parts_n >= HT_TPL_MAX_PARTS) {
		ht_tpl_set_err(err, errlen, "too many template parts (max %d)", HT_TPL_MAX_PARTS);
		return SWITCH_STATUS_FALSE;
	}

	part = malloc(sizeof(*part));

	if (!part) {
		ht_tpl_set_err(err, errlen, "memory allocation failure");
		return SWITCH_STATUS_MEMERR;
	}

	memset(part, 0, sizeof(*part));
	part->kind = kind;

	if (kind == HT_TPL_TEXT) {
		part->text = malloc(text_len + 1);

		if (!part->text) {
			free(part);
			ht_tpl_set_err(err, errlen, "memory allocation failure");
			return SWITCH_STATUS_MEMERR;
		}

		memcpy(part->text, text, text_len);
		part->text[text_len] = '\0';
	} else {
		part->name = malloc(name_len + 1);

		if (!part->name) {
			free(part);
			ht_tpl_set_err(err, errlen, "memory allocation failure");
			return SWITCH_STATUS_MEMERR;
		}

		memcpy(part->name, name, name_len);
		part->name[name_len] = '\0';

		if (regexp) {
			part->regexp = malloc(regexp_len + 1);

			if (!part->regexp) {
				free(part->name);
				free(part);
				ht_tpl_set_err(err, errlen, "memory allocation failure");
				return SWITCH_STATUS_MEMERR;
			}

			memcpy(part->regexp, regexp, regexp_len);
			part->regexp[regexp_len] = '\0';
		}

		tpl->has_placeholders = SWITCH_TRUE;
	}

	if (!tpl->parts) {
		tpl->parts = part;
	} else {
		for (tail = tpl->parts; tail->next; tail = tail->next);
		tail->next = part;
	}

	tpl->parts_n++;

	return SWITCH_STATUS_SUCCESS;
}

/*
 * Scan a "[" REGEX "]" container. On success regex_start / regex_len point
 * at the regexp body and *p is positioned on the closing "]" of the
 * container.
 */
static switch_status_t ht_tpl_scan_regexp(const char *input, const char **p,
										  const char **regex_start, switch_size_t *regex_len,
										  char *err, switch_size_t errlen)
{
	const char *s = *p + 1;		/* skip the container "[" */
	switch_bool_t in_class = SWITCH_FALSE;
	switch_bool_t in_quote = SWITCH_FALSE;

	*regex_start = s;
	*regex_len = 0;

	if (*s == ']') {
		ht_tpl_set_err(err, errlen, "empty regexp '[]' at offset %u", (unsigned int)(s - input));
		return SWITCH_STATUS_FALSE;
	}

	while (*s) {
		if (in_quote) {
			if (*s == '\\' && *(s + 1) == 'E') {
				in_quote = SWITCH_FALSE;
				s += 2;
				continue;
			}
			s++;
			continue;
		}

		if (*s == '\\') {
			if (*(s + 1) == '\0') {
				ht_tpl_set_err(err, errlen, "trailing backslash at offset %u", (unsigned int)(s - input));
				return SWITCH_STATUS_FALSE;
			}

			if (!in_class && *(s + 1) == 'Q') {
				in_quote = SWITCH_TRUE;
			}

			s += 2;
			continue;
		}

		if (!in_class) {
			if (*s == '[') {
				in_class = SWITCH_TRUE;
				s++;

				if (*s == '^') {
					s++;
				}

				/* PCRE2: "]" right after "[" or "[^" is a literal, the
				 * container "]" is always a separate bracket (spec v2 7.8.10). */
				if (*s == ']') {
					s++;
				}

				continue;
			}

			if (*s == ']') {
				*regex_len = s - *regex_start;
				*p = s;
				return SWITCH_STATUS_SUCCESS;
			}
		} else {
			/* POSIX classes inside [...]: [[:alpha:]] and friends */
			if (*s == '[' && (*(s + 1) == ':' || *(s + 1) == '.' || *(s + 1) == '=')) {
				char type = *(s + 1);

				s += 2;

				while (*s) {
					if (*s == type && *(s + 1) == ']') {
						s += 2;
						break;
					}
					s++;
				}

				continue;
			}

			if (*s == ']') {
				in_class = SWITCH_FALSE;
			}
		}

		s++;
	}

	ht_tpl_set_err(err, errlen, "unclosed '[' (regexp container or character class)");
	return SWITCH_STATUS_FALSE;
}

switch_status_t ht_template_parse(const char *input, ht_template_t *out,
								  char *err, switch_size_t errlen)
{
	const char *p, *text_start;
	switch_status_t status = SWITCH_STATUS_SUCCESS;

	if (!out) {
		return SWITCH_STATUS_FALSE;
	}

	memset(out, 0, sizeof(*out));

	if (err && errlen) {
		err[0] = '\0';
	}

	if (!input) {
		ht_tpl_set_err(err, errlen, "NULL template");
		return SWITCH_STATUS_FALSE;
	}

	if (strlen(input) > HT_TPL_MAX_LEN) {
		ht_tpl_set_err(err, errlen, "template too long (max %d)", HT_TPL_MAX_LEN);
		return SWITCH_STATUS_FALSE;
	}

	p = input;
	text_start = p;

	while (*p) {
		switch_bool_t escaped = (p > input && *(p - 1) == '$');
		ht_tpl_kind_t kind = HT_TPL_TEXT;
		switch_size_t prefix_len = 0;

		if (*p != '{' || escaped || !ht_tpl_match_prefix(p, &kind, &prefix_len)) {
			p++;
			continue;
		}

		if (p > text_start) {
			status = ht_tpl_add_part(out, HT_TPL_TEXT, text_start, p - text_start,
									 NULL, 0, NULL, 0, err, errlen);

			if (status != SWITCH_STATUS_SUCCESS) {
				goto fail;
			}
		}

		{
			const char *obj_start = p;
			const char *name_start;
			const char *regex_start = NULL;
			switch_size_t regex_len = 0;

			p += prefix_len;
			name_start = p;

			while (*p && *p != '[' && *p != '}') {
				if (!ht_tpl_name_char((unsigned char)*p, p == name_start)) {
					ht_tpl_set_err(err, errlen, "invalid character in name at offset %u",
								   (unsigned int)(p - input));
					status = SWITCH_STATUS_FALSE;
					goto fail;
				}
				p++;
			}

			if (p == name_start) {
				ht_tpl_set_err(err, errlen, "empty name at offset %u", (unsigned int)(p - input));
				status = SWITCH_STATUS_FALSE;
				goto fail;
			}

			if (!*p) {
				ht_tpl_set_err(err, errlen, "unclosed '{' at offset %u", (unsigned int)(obj_start - input));
				status = SWITCH_STATUS_FALSE;
				goto fail;
			}

			if (*p == '[') {
				status = ht_tpl_scan_regexp(input, &p, &regex_start, &regex_len, err, errlen);

				if (status != SWITCH_STATUS_SUCCESS) {
					goto fail;
				}

				/* p is on the container "]" */
				{
					char regex_buf[HT_TPL_MAX_LEN + 1];

					if (regex_len > HT_TPL_MAX_LEN) {
						ht_tpl_set_err(err, errlen, "regexp too long at offset %u",
									   (unsigned int)(regex_start - input));
						status = SWITCH_STATUS_FALSE;
						goto fail;
					}

					memcpy(regex_buf, regex_start, regex_len);
					regex_buf[regex_len] = '\0';

					if (!ht_tpl_regexp_ok(regex_buf, err, errlen)) {
						status = SWITCH_STATUS_FALSE;
						goto fail;
					}
				}

				p++;			/* skip the container "]" */

				if (!*p) {
					ht_tpl_set_err(err, errlen, "unclosed '}' at offset %u",
								   (unsigned int)(obj_start - input));
					status = SWITCH_STATUS_FALSE;
					goto fail;
				}

				if (*p != '}') {
					ht_tpl_set_err(err, errlen, "unexpected character after ']' at offset %u",
								   (unsigned int)(p - input));
					status = SWITCH_STATUS_FALSE;
					goto fail;
				}
			}

			status = ht_tpl_add_part(out, kind, NULL, 0,
									 name_start, p - name_start,
									 regex_start, regex_len, err, errlen);

			if (status != SWITCH_STATUS_SUCCESS) {
				goto fail;
			}

			p++;				/* skip '}' */
			text_start = p;
		}
	}

	if (p > text_start) {
		status = ht_tpl_add_part(out, HT_TPL_TEXT, text_start, p - text_start,
								 NULL, 0, NULL, 0, err, errlen);

		if (status != SWITCH_STATUS_SUCCESS) {
			goto fail;
		}
	}

	return SWITCH_STATUS_SUCCESS;

 fail:
	ht_template_free(out);
	return status;
}

void ht_template_free(ht_template_t *tpl)
{
	ht_tpl_part_t *part, *next;

	if (!tpl) {
		return;
	}

	for (part = tpl->parts; part; part = next) {
		next = part->next;
		switch_safe_free(part->text);
		switch_safe_free(part->name);
		switch_safe_free(part->regexp);
		free(part);
	}

	memset(tpl, 0, sizeof(*tpl));
}

switch_bool_t ht_template_is_literal(const ht_template_t *tpl)
{
	return (tpl && !tpl->has_placeholders) ? SWITCH_TRUE : SWITCH_FALSE;
}

switch_bool_t ht_recovery_field_known(const char *field)
{
	static const char *const fields[] = {
		"hostname",
		"profile_name",
		"uuid",
		"runtime_uuid",
		"technology",
		"takeover",
		"switchs_uuid",
		"source_switchs_uuid",
		NULL
	};
	int i;

	if (zstr(field)) {
		return SWITCH_FALSE;
	}

	for (i = 0; fields[i]; i++) {
		if (!strcmp(fields[i], field)) {
			return SWITCH_TRUE;
		}
	}

	return SWITCH_FALSE;
}

const char *ht_recovery_field(const ht_recovery_ctx_t *ctx, const char *field)
{
	if (!ctx || zstr(field)) {
		return NULL;
	}

	if (!strcmp(field, "hostname")) {
		return ctx->hostname;
	}
	if (!strcmp(field, "profile_name")) {
		return ctx->profile_name;
	}
	if (!strcmp(field, "uuid")) {
		return ctx->uuid;
	}
	if (!strcmp(field, "runtime_uuid")) {
		return ctx->runtime_uuid;
	}
	if (!strcmp(field, "technology")) {
		return ctx->technology;
	}
	if (!strcmp(field, "takeover")) {
		return ctx->takeover;
	}
	if (!strcmp(field, "switchs_uuid")) {
		return ctx->switchs_uuid;
	}
	if (!strcmp(field, "source_switchs_uuid")) {
		return ctx->source_switchs_uuid;
	}

	return NULL;
}

static const char *ht_tpl_rec_lookup(void *ctx, const char *name)
{
	return ht_recovery_field((const ht_recovery_ctx_t *) ctx, name);
}

switch_status_t ht_template_expand(const ht_template_t *tpl,
								   ht_tpl_lookup_t var_lookup, void *var_ctx,
								   ht_tpl_lookup_t rec_lookup, void *rec_ctx,
								   char *out, switch_size_t outlen,
								   char *err, switch_size_t errlen)
{
	ht_tpl_part_t *part;
	switch_size_t used = 0;

	if (err && errlen) {
		err[0] = '\0';
	}

	if (!tpl || !out || !outlen) {
		ht_tpl_set_err(err, errlen, "invalid arguments");
		return SWITCH_STATUS_FALSE;
	}

	out[0] = '\0';

	if (!rec_lookup) {
		/*
		 * Use the default recovery-field lookup with the caller's rec_ctx
		 * (a ht_recovery_ctx_t). Do NOT reset rec_ctx to NULL here: callers
		 * pass rec_lookup = NULL precisely to get this default while still
		 * supplying the context, and discarding it makes every
		 * {recovery.*} placeholder resolve to "absent" (SWITCH_STATUS_NOTFOUND).
		 */
		rec_lookup = ht_tpl_rec_lookup;
	}

	for (part = tpl->parts; part; part = part->next) {
		const char *piece = NULL;
		char tmp[HT_TPL_MAX_LEN + 1];

		if (part->kind == HT_TPL_TEXT) {
			piece = part->text;
		} else {
			const char *value;

			if (part->kind == HT_TPL_VARIABLES) {
				value = var_lookup ? var_lookup(var_ctx, part->name) : NULL;
			} else {
				value = rec_lookup(rec_ctx, part->name);
			}

			if (!value) {
				ht_tpl_set_err(err, errlen, "%s.%s is absent",
							   part->kind == HT_TPL_VARIABLES ? "variables" : "recovery",
							   part->name);
				return SWITCH_STATUS_NOTFOUND;
			}

			if (part->regexp) {
				switch_regex_t *re = NULL;
				switch_regex_match_t *md = NULL;
				int mc;
				size_t size = sizeof(tmp);
				int rc;

				mc = switch_regex_perform(value, part->regexp, &re, &md);

				if (mc <= 0) {
					switch_regex_match_safe_free(md);
					switch_regex_safe_free(re);
					ht_tpl_set_err(err, errlen, "regexp did not match %s.%s",
								   part->kind == HT_TPL_VARIABLES ? "variables" : "recovery",
								   part->name);
					return SWITCH_STATUS_NOTFOUND;
				}

				rc = switch_regex_copy_substring(md, 1, tmp, &size);

				if (rc < 0) {
					size = sizeof(tmp);
					rc = switch_regex_copy_substring(md, 0, tmp, &size);
				}

				switch_regex_match_safe_free(md);
				switch_regex_safe_free(re);

				if (rc < 0) {
					ht_tpl_set_err(err, errlen, "cannot extract match of %s.%s",
								   part->kind == HT_TPL_VARIABLES ? "variables" : "recovery",
								   part->name);
					return SWITCH_STATUS_NOTFOUND;
				}

				piece = tmp;
			} else {
				piece = value;
			}
		}

		{
			switch_size_t n = (switch_size_t) strlen(piece);

			if (used + n + 1 > outlen) {
				ht_tpl_set_err(err, errlen, "expanded value too long (max %u)", (unsigned int)outlen);
				return SWITCH_STATUS_FALSE;
			}

			memcpy(out + used, piece, n);
			used += n;
			out[used] = '\0';
		}
	}

	return SWITCH_STATUS_SUCCESS;
}
