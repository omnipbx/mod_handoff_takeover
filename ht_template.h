/*
 * FreeSWITCH Modular Media Switching Software Library / Soft-Switch Application
 * Copyright (C) 2005-2026, Anthony Minessale II <anthm@freeswitch.org>
 *
 * Version: MPL 2.0
 *
 * Contributor(s):
 * Filippov Anatoliy <error.email@mail.ru>
 *
 * ht_template.h -- metadata value templates (spec v2 7.8.10)
 *
 * A template is a sequence of literal text and placeholders:
 *
 *   sip{variables.from_user[^(\d{10})$]}:$${switchs_uuid}
 *   {recovery.hostname}:{recovery.uuid}
 *
 * Placeholders:
 *   {variables.NAME}          -- channel variable from recovery.metadata
 *   {variables.NAME[REGEX]}   -- same, with PCRE2 extraction (group 1 or the
 *                                whole match; no match -> the template fails)
 *   {recovery.FIELD}          -- field of the recovery row snapshot
 *   {recovery.FIELD[REGEX]}   -- same, with extraction
 *
 * The engine works on PLAIN strings: the caller decodes the stored metadata
 * value before the lookup and encodes the result before writing it back
 * (spec v2 7.8.6). Regex syntax is the FreeSWITCH wrapper
 * switch_regex_perform()/switch_regex_copy_substring(); PCRE2 is not included
 * directly, so the module does not need PCRE2_CFLAGS or -lpcre2-8.
 *
 * Grammar (normative, spec v2 7.8.10):
 *   template    := ( TEXT | PLACEHOLDER )*
 *   PLACEHOLDER := "{" ( "variables." NAME | "recovery." FIELD )
 *                      ( "[" REGEX "]" )? "}"
 *   NAME        := [A-Za-z_][A-Za-z0-9_]*
 *   FIELD       := hostname | profile_name | uuid | runtime_uuid
 *                | technology | takeover | switchs_uuid | source_switchs_uuid
 *   REGEX       := PCRE2; the container "]" is always a separate bracket; a
 *                  literal "]" at the start of a class is written "[]]]" /
 *                  "[^]]]" or escaped as "[\]]".
 *
 * A "{" preceded by "$" is literal text (FreeSWITCH's $${...}/${...} syntax
 * is expanded by the module itself, never by this engine).
 */

#ifndef _HT_TEMPLATE_H_
#define _HT_TEMPLATE_H_

#include "mod_handoff_takeover.h"

typedef enum {
	HT_TPL_TEXT = 0,
	HT_TPL_VARIABLES,
	HT_TPL_RECOVERY
} ht_tpl_kind_t;

typedef struct ht_tpl_part {
	ht_tpl_kind_t kind;
	char *text;					/* HT_TPL_TEXT */
	char *name;					/* HT_TPL_VARIABLES / HT_TPL_RECOVERY */
	char *regexp;				/* optional, NULL when absent */
	struct ht_tpl_part *next;
} ht_tpl_part_t;

typedef struct ht_template {
	ht_tpl_part_t *parts;
	int parts_n;
	switch_bool_t has_placeholders;
} ht_template_t;

/* Immutable snapshot of the recovery row, captured before the claim UPDATE. */
typedef struct ht_recovery_ctx {
	const char *hostname;
	const char *profile_name;
	const char *uuid;
	const char *runtime_uuid;
	const char *technology;
	const char *takeover;
	const char *switchs_uuid;
	const char *source_switchs_uuid;
	const char *source_local_ip;	/* ESL host of the source node */
} ht_recovery_ctx_t;

/* Returns the PLAIN value or NULL when the name is absent. */
typedef const char *(*ht_tpl_lookup_t)(void *ctx, const char *name);

/*
 * Parse a template. On failure fills err[] and returns SWITCH_STATUS_FALSE.
 * On success the caller owns *out and must call ht_template_free().
 */
switch_status_t ht_template_parse(const char *input, ht_template_t *out,
								  char *err, switch_size_t errlen);

void ht_template_free(ht_template_t *tpl);

/* SWITCH_TRUE when the template has no placeholders (pure literal). */
switch_bool_t ht_template_is_literal(const ht_template_t *tpl);

/*
 * Expand a template into out[] (PLAIN text).
 *
 * Returns SWITCH_STATUS_SUCCESS, or SWITCH_STATUS_NOTFOUND when a referenced
 * variable/field is absent or a regexp did not match -- the caller then skips
 * the whole rule (spec v2 7.8.5/7.8.10). SWITCH_STATUS_MEMERR /
 * SWITCH_STATUS_FALSE (too long / bad arguments) fill err[].
 */
switch_status_t ht_template_expand(const ht_template_t *tpl,
								   ht_tpl_lookup_t var_lookup, void *var_ctx,
								   ht_tpl_lookup_t rec_lookup, void *rec_ctx,
								   char *out, switch_size_t outlen,
								   char *err, switch_size_t errlen);

/* recovery.* field vocabulary (spec v2 7.8.10). */
switch_bool_t ht_recovery_field_known(const char *field);
const char *ht_recovery_field(const ht_recovery_ctx_t *ctx, const char *field);

#endif /* _HT_TEMPLATE_H_ */
