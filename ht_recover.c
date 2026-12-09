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
 * ht_recover.c -- per-profile takeover executor (spec v2 7, 8.1, 10)
 *
 * Metadata rewrite order (spec v2 7.8.9):
 *   1. sip_invite_record_route check (7.6) -- before any write;
 *   2. builtin media fields (7.2): local_media_ip, advertised_media_ip;
 *   3. <renames> in document order;
 *   4. <variables> in document order;
 *   5. <removes> in document order;
 *   6. <adds> in document order.
 *
 * The rule block is selected by (recovery.profile_name COLUMN, <direction>
 * from metadata) -- spec v2 7.8.2. Values are handled in PLAIN text: a stored
 * value is URL-decoded before matching and the result is URL-encoded before
 * it is written back when url-encode="true" (spec v2 7.8.6).
 *
 * The core reads the media variables in switch_core_media_recover_session()
 * and regenerates the SDP from them; the metadata is a URL-encoded
 * serialization that the core decodes on restore
 * (src/switch_core_session.c:2254-2259).
 */

#include "mod_handoff_takeover.h"
#include "ht_config.h"
#include "ht_template.h"
#include "ht_recover.h"
#include "ht_recovery_recover.h"
#include "ht_ports.h"
#include "ht_esl.h"

#include <errno.h>

/* URL encoding may grow a value up to three times (spec v2 7.8.6). */
#define HT_ENCODED_MAX_LEN (HT_VALUE_MAX_LEN * 3 + 8)

/*
 * Metadata variables used to locate the peer leg, in priority order
 * (spec v2 6.6). Not used by the media rewrite; kept for the single-call
 * path, the quota selection and the verification.
 */
/* ------------------------------------------------------------------ */
/* Comma-separated uuid lists for events (spec v2 11.2)               */
/* ------------------------------------------------------------------ */

void ht_uuid_csv_add(ht_uuid_csv_t *csv, const char *uuid)
{
	size_t need;
	int r;

	if (!csv || zstr(uuid)) {
		return;
	}

	need = strlen(uuid) + 2;	/* separator + NUL */

	if (csv->len + need > csv->cap) {
		size_t cap = csv->cap ? csv->cap * 2 : 4096;
		char *tmp;

		while (cap < csv->len + need) {
			cap *= 2;
		}

		tmp = realloc(csv->buf, cap);

		if (!tmp) {
			switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
							  "handoff_takeover: uuid list: out of memory, dropping %s "
							  "from the reported set\n", uuid);
			return;
		}

		csv->buf = tmp;
		csv->cap = cap;
	}

	r = switch_snprintf(csv->buf + csv->len, csv->cap - csv->len, "%s%s",
						csv->n ? "," : "", uuid);

	if (r > 0) {
		csv->len += (size_t) r;
		csv->n++;
	}
}

void ht_uuid_csv_free(ht_uuid_csv_t *csv)
{
	if (!csv) {
		return;
	}

	free(csv->buf);
	memset(csv, 0, sizeof(*csv));
}

const char *const ht_peer_var_names[] = {
	"signal_bond",
	"bridge_uuid",
	"bridge_to",
	"last_bridge_to",
	"originator",
	"originating_leg_uuid",
	NULL
};

struct ht_row {
	char uuid[HT_UUID_LEN];
	char hostname[HT_HOSTNAME_LEN];
	char runtime_uuid[HT_UUID_LEN];
	char technology[32];
	char takeover[8];
	char switchs_uuid[64];
	char source_switchs_uuid[64];
	char source_local_ip[64];	/* ESL host of the source node */
	char *meta;
	switch_bool_t alive;
};

struct ht_rows {
	int n;
	struct ht_row *rows;
	const ht_uuid_filter_t *filter;	/* optional uuid scope (spec v2 8.2) */
};

/* Once-per-pass diagnostics for (profile, direction) pairs (spec v2 7.8.2). */
struct ht_pass_seen {
	int n;
	char keys[HT_MAX_PROFILES][HT_PROFILE_LEN + HT_DIRECTION_LEN + 8];
};

static switch_bool_t ht_pass_first(struct ht_pass_seen *seen, const char *key)
{
	int i;

	if (!seen || zstr(key)) {
		return SWITCH_TRUE;
	}

	for (i = 0; i < seen->n; i++) {
		if (!strcmp(seen->keys[i], key)) {
			return SWITCH_FALSE;
		}
	}

	if (seen->n >= HT_MAX_PROFILES) {
		return SWITCH_FALSE;
	}

	switch_copy_string(seen->keys[seen->n++], key, sizeof(seen->keys[0]));

	return SWITCH_TRUE;
}

static int ht_collect_rows_cb(void *pArg, int argc, char **argv, char **columnNames)
{
	struct ht_rows *rs = (struct ht_rows *) pArg;

	if (rs->n >= HT_MAX_ROWS) {
		return 0;
	}

	if (argc < 9 || zstr(argv[0])) {
		return 0;
	}

	/*
	 * A scoped command (<uuid>, <uuid> <profile>, quota) must not touch
	 * claimed rows that belong to another run: the filter keeps the
	 * metadata rewrite, the recovery pass, the recovery-row DELETE and the
	 * channels/calls cleanup inside the requested set (spec v2 6.2, 10).
	 */
	if (!ht_uuid_filter_match(rs->filter, argv[0])) {
		return 0;
	}

	switch_copy_string(rs->rows[rs->n].uuid, argv[0], HT_UUID_LEN);
	switch_copy_string(rs->rows[rs->n].hostname, switch_str_nil(argv[1]), HT_HOSTNAME_LEN);
	rs->rows[rs->n].meta = strdup(switch_str_nil(argv[2]));
	switch_copy_string(rs->rows[rs->n].runtime_uuid, switch_str_nil(argv[3]), HT_UUID_LEN);
	switch_copy_string(rs->rows[rs->n].technology, switch_str_nil(argv[4]), sizeof(rs->rows[rs->n].technology));
	switch_copy_string(rs->rows[rs->n].takeover, switch_str_nil(argv[5]), sizeof(rs->rows[rs->n].takeover));
	switch_copy_string(rs->rows[rs->n].switchs_uuid, switch_str_nil(argv[6]), sizeof(rs->rows[rs->n].switchs_uuid));
	switch_copy_string(rs->rows[rs->n].source_switchs_uuid, switch_str_nil(argv[7]),
					   sizeof(rs->rows[rs->n].source_switchs_uuid));
	switch_copy_string(rs->rows[rs->n].source_local_ip, switch_str_nil(argv[8]),
					   sizeof(rs->rows[rs->n].source_local_ip));
	rs->rows[rs->n].alive = SWITCH_FALSE;
	rs->n++;

	return 0;
}

/*
 * Runtime profile values: JSON API sofia.status.info (spec v2 7.7).
 * Returns SWITCH_STATUS_SUCCESS only when RTP-IP is known.
 */
static switch_status_t ht_profile_media(const char *profile,
										char *rtp_ip, switch_size_t rtp_len,
										char *adv_ip, switch_size_t adv_len)
{
	cJSON *req = NULL;
	cJSON *rep = NULL;
	cJSON *profiles, *prof, *info, *item;
	switch_status_t status = SWITCH_STATUS_FALSE;

	rtp_ip[0] = '\0';
	adv_ip[0] = '\0';

	if (!(req = cJSON_CreateObject())) {
		return SWITCH_STATUS_MEMERR;
	}

	cJSON_AddStringToObject(req, "command", "sofia.status.info");
	cJSON_AddItemToObject(req, "data", cJSON_CreateObject());

	if (switch_json_api_execute(req, NULL, &rep) == SWITCH_STATUS_SUCCESS && rep) {
		profiles = cJSON_GetObjectItemCaseSensitive(rep, "profiles");
		prof = profiles ? cJSON_GetObjectItemCaseSensitive(profiles, profile) : NULL;
		info = prof ? cJSON_GetObjectItemCaseSensitive(prof, "info") : NULL;

		if (info) {
			item = cJSON_GetObjectItemCaseSensitive(info, "rtp-ip");

			if (item && cJSON_IsArray(item) && cJSON_GetArraySize(item) > 0) {
				item = cJSON_GetArrayItem(item, 0);

				if (item && cJSON_IsString(item) && !zstr(item->valuestring)) {
					switch_copy_string(rtp_ip, item->valuestring, rtp_len);
				}
			}

			item = cJSON_GetObjectItemCaseSensitive(info, "ext-rtp-ip");

			if (item && cJSON_IsString(item) && !zstr(item->valuestring)) {
				switch_copy_string(adv_ip, item->valuestring, adv_len);
			}

			if (!zstr(rtp_ip)) {
				status = SWITCH_STATUS_SUCCESS;
			}
		}
	}

	if (rep) {
		cJSON_Delete(rep);
	}
	cJSON_Delete(req);

	return status;
}

/* ------------------------------------------------------------------ */
/* Plain <-> stored value helpers (spec v2 7.8.6)                     */
/* ------------------------------------------------------------------ */

static char *ht_plain_dup(const char *stored, switch_bool_t decode)
{
	char *d = strdup(stored ? stored : "");

	if (d && decode) {
		switch_url_decode(d);
	}

	return d;
}

static char *ht_encoded_dup(const char *plain)
{
	size_t need = strlen(plain) * 3 + 1;
	char *buf = malloc(need);

	if (!buf) {
		return NULL;
	}

	if (!switch_url_encode(plain, buf, need)) {
		free(buf);
		return NULL;
	}

	return buf;
}

static switch_status_t ht_meta_set(switch_xml_t variables, const char *name, const char *value)
{
	switch_xml_t x = switch_xml_child(variables, name);

	if (!x) {
		x = switch_xml_add_child_d(variables, name, 0);
	}

	if (!x || !switch_xml_set_txt_d(x, value)) {
		return SWITCH_STATUS_FALSE;
	}

	return SWITCH_STATUS_SUCCESS;
}

/* ------------------------------------------------------------------ */
/* Template lookup: {variables.NAME} -> PLAIN value                   */
/* ------------------------------------------------------------------ */

struct ht_var_ctx {
	switch_xml_t variables;
	char *owned[HT_TPL_MAX_PARTS + 4];
	int n_owned;
};

static const char *ht_var_lookup(void *ctx, const char *name)
{
	struct ht_var_ctx *vc = (struct ht_var_ctx *) ctx;
	switch_xml_t x;
	const char *txt;
	char *dup;

	if (!vc || !vc->variables) {
		return NULL;
	}

	if (!(x = switch_xml_child(vc->variables, name))) {
		return NULL;
	}

	txt = switch_xml_txt(x);

	if (!txt) {
		return NULL;
	}

	if (!(dup = ht_plain_dup(txt, SWITCH_TRUE))) {
		return NULL;
	}

	if (vc->n_owned >= (int) (sizeof(vc->owned) / sizeof(vc->owned[0]))) {
		free(dup);
		return NULL;
	}

	vc->owned[vc->n_owned++] = dup;

	return dup;
}

static void ht_var_ctx_free(struct ht_var_ctx *vc)
{
	int i;

	for (i = 0; i < vc->n_owned; i++) {
		switch_safe_free(vc->owned[i]);
	}

	vc->n_owned = 0;
}

static void ht_debug_keep(const char *uuid, const char *profile, const char *direction,
						  const char *var, const char *reason, const char *old)
{
	HT_DEBUG(
					  "handoff_takeover: uuid=%s profile=%s dir=%s var=%s "
					  "action=keep reason=%s old=\"%s\"\n",
					  uuid, profile, direction, var, reason, old ? old : "");
}

static void ht_log_rule(const char *uuid, const char *profile, const char *direction,
						const char *var, const char *action,
						const char *old_plain, const char *stored,
						const char *new_plain, const char *write_value,
						switch_bool_t url_encode, const ht_rule_t *rule)
{
	if (url_encode) {
		HT_DEBUG(
						  "handoff_takeover: uuid=%s profile=%s dir=%s var=%s action=%s "
						  "mode=%s old=\"%s\" stored=\"%s\" new=\"%s\" write=\"%s\" "
						  "rule={regexp=\"%s\", value=\"%s\"}\n",
						  uuid, profile, direction, var, action,
						  rule->regexp ? "regexp" : "plain",
						  old_plain ? old_plain : "", stored ? stored : "",
						  new_plain ? new_plain : "", write_value ? write_value : "",
						  rule->regexp ? rule->regexp : "",
						  rule->value_text ? rule->value_text : "");
	} else {
		HT_DEBUG(
						  "handoff_takeover: uuid=%s profile=%s dir=%s var=%s action=%s "
						  "mode=%s old=\"%s\" new=\"%s\" "
						  "rule={regexp=\"%s\", value=\"%s\"}\n",
						  uuid, profile, direction, var, action,
						  rule->regexp ? "regexp" : "plain",
						  old_plain ? old_plain : "",
						  new_plain ? new_plain : "",
						  rule->regexp ? rule->regexp : "",
						  rule->value_text ? rule->value_text : "");
	}
}

/* ------------------------------------------------------------------ */
/* increment="+N"/"-N" (spec v2 7.8.4)                                */
/* ------------------------------------------------------------------ */

/*
 * Best-effort integer increment. Parses buf as a base-10 integer, adds delta
 * and rewrites buf in place. On a non-numeric value or an out-of-range result
 * the buffer is left untouched and SWITCH_FALSE is returned; the caller logs
 * HT_DEBUG and keeps the value as is (increment is optional).
 */
static switch_bool_t ht_increment_value(char *buf, switch_size_t len, long long delta)
{
	char *end = NULL;
	long long v;

	if (zstr(buf)) {
		return SWITCH_FALSE;
	}

	errno = 0;
	v = strtoll(buf, &end, 10);

	if (errno != 0 || end == buf || *end != '\0') {
		return SWITCH_FALSE;
	}

	v += delta;

	/* CSeq and friends are 32-bit unsigned (RFC 3261); keep the result sane. */
	if (v < 0 || v > 4294967295LL) {
		return SWITCH_FALSE;
	}

	switch_snprintf(buf, len, "%lld", v);

	return SWITCH_TRUE;
}

/* ------------------------------------------------------------------ */
/* <variables>                                                        */
/* ------------------------------------------------------------------ */

static void ht_apply_set_rule(switch_xml_t variables, const ht_rule_t *rule,
							  const ht_recovery_ctx_t *rctx,
							  const char *uuid, const char *profile, const char *direction)
{
	switch_xml_t x = switch_xml_child(variables, rule->name);
	const char *stored;
	char *old_plain = NULL;
	char *write_dup = NULL;
	const char *write_value;
	char expanded[HT_VALUE_MAX_LEN + 1];
	char new_plain[HT_VALUE_MAX_LEN + 1];
	char tpl_err[256];
	struct ht_var_ctx vc;
	switch_status_t st;
	const char *action = "set";

	if (!x) {
		ht_debug_keep(uuid, profile, direction, rule->name, "absent", "");
		return;
	}

	stored = switch_xml_txt(x);

	if (!stored) {
		stored = "";
	}

	if (!(old_plain = ht_plain_dup(stored, rule->url_encode))) {
		return;
	}

	memset(&vc, 0, sizeof(vc));
	vc.variables = variables;

	st = ht_template_expand(&rule->tpl, ht_var_lookup, &vc, NULL, (void *) rctx,
							expanded, sizeof(expanded), tpl_err, sizeof(tpl_err));

	ht_var_ctx_free(&vc);

	if (st == SWITCH_STATUS_NOTFOUND) {
		ht_debug_keep(uuid, profile, direction, rule->name, "no-match", old_plain);
		free(old_plain);
		return;
	}

	if (st != SWITCH_STATUS_SUCCESS) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
						  "handoff_takeover: uuid=%s var=%s template error: %s\n",
						  uuid, rule->name, tpl_err);
		free(old_plain);
		return;
	}

	if (rule->regexp) {
		switch_regex_t *re = NULL;
		switch_regex_match_t *md = NULL;
		int mc = switch_regex_perform(old_plain, rule->regexp, &re, &md);

		if (mc <= 0) {
			switch_regex_match_safe_free(md);
			switch_regex_safe_free(re);
			ht_debug_keep(uuid, profile, direction, rule->name, "no-match", old_plain);
			free(old_plain);
			return;
		}

		switch_perform_substitution(md, expanded, new_plain, sizeof(new_plain));

		switch_regex_match_safe_free(md);
		switch_regex_safe_free(re);

		action = "regexp";
	} else {
		switch_copy_string(new_plain, expanded, sizeof(new_plain));
	}

	if (rule->has_increment && !ht_increment_value(new_plain, sizeof(new_plain), rule->increment)) {
		HT_DEBUG(
						  "handoff_takeover: uuid=%s profile=%s dir=%s var=%s "
						  "action=increment reason=not-a-number value=\"%s\" delta=%+lld\n",
						  uuid, profile, direction, rule->name, new_plain, rule->increment);
	}

	if (!strcmp(new_plain, old_plain)) {
		ht_debug_keep(uuid, profile, direction, rule->name, "no-change", old_plain);
		free(old_plain);
		return;
	}

	if (rule->url_encode) {
		write_dup = ht_encoded_dup(new_plain);
		write_value = write_dup ? write_dup : new_plain;
	} else {
		write_value = new_plain;
	}

	/* log before writing: the final value is known, `stored` is still valid */
	ht_log_rule(uuid, profile, direction, rule->name, action,
				old_plain, stored, new_plain, write_value, rule->url_encode, rule);

	if (ht_meta_set(variables, rule->name, write_value) != SWITCH_STATUS_SUCCESS) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
						  "handoff_takeover: uuid=%s var=%s: cannot set metadata value\n",
						  uuid, rule->name);
	}

	switch_safe_free(write_dup);
	free(old_plain);
}

/* ------------------------------------------------------------------ */
/* <adds>                                                             */
/* ------------------------------------------------------------------ */

static void ht_apply_add_rule(switch_xml_t variables, const ht_rule_t *rule,
							  const ht_recovery_ctx_t *rctx,
							  const char *uuid, const char *profile, const char *direction)
{
	char *write_dup = NULL;
	const char *write_value;
	char expanded[HT_VALUE_MAX_LEN + 1];
	char tpl_err[256];
	struct ht_var_ctx vc;
	switch_status_t st;

	if (switch_xml_child(variables, rule->name)) {
		ht_debug_keep(uuid, profile, direction, rule->name, "exists", "");
		return;
	}

	memset(&vc, 0, sizeof(vc));
	vc.variables = variables;

	st = ht_template_expand(&rule->tpl, ht_var_lookup, &vc, NULL, (void *) rctx,
							expanded, sizeof(expanded), tpl_err, sizeof(tpl_err));

	ht_var_ctx_free(&vc);

	if (st == SWITCH_STATUS_NOTFOUND) {
		ht_debug_keep(uuid, profile, direction, rule->name, "no-match", "");
		return;
	}

	if (st != SWITCH_STATUS_SUCCESS) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
						  "handoff_takeover: uuid=%s add %s: template error: %s\n",
						  uuid, rule->name, tpl_err);
		return;
	}

	if (rule->has_increment && !ht_increment_value(expanded, sizeof(expanded), rule->increment)) {
		HT_DEBUG(
						  "handoff_takeover: uuid=%s profile=%s dir=%s var=%s "
						  "action=increment reason=not-a-number value=\"%s\" delta=%+lld\n",
						  uuid, profile, direction, rule->name, expanded, rule->increment);
	}

	if (rule->url_encode) {
		write_dup = ht_encoded_dup(expanded);
		write_value = write_dup ? write_dup : expanded;
	} else {
		write_value = expanded;
	}

	ht_log_rule(uuid, profile, direction, rule->name, "add",
				"", "", expanded, write_value, rule->url_encode, rule);

	if (ht_meta_set(variables, rule->name, write_value) != SWITCH_STATUS_SUCCESS) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
						  "handoff_takeover: uuid=%s add %s: cannot set metadata value\n",
						  uuid, rule->name);
	}

	switch_safe_free(write_dup);
}

/* ------------------------------------------------------------------ */
/* <removes>                                                          */
/* ------------------------------------------------------------------ */

static void ht_apply_remove_rule(switch_xml_t variables, const ht_rule_t *rule,
								 const ht_recovery_ctx_t *rctx,
								 const char *uuid, const char *profile, const char *direction)
{
	switch_xml_t x = switch_xml_child(variables, rule->name);
	const char *stored;
	char *old_plain = NULL;
	char expanded[HT_VALUE_MAX_LEN + 1];
	char target[HT_VALUE_MAX_LEN + 1];
	char tpl_err[256];
	struct ht_var_ctx vc;
	switch_status_t st;

	if (!x) {
		ht_debug_keep(uuid, profile, direction, rule->name, "absent", "");
		return;
	}

	stored = switch_xml_txt(x);

	if (!stored) {
		stored = "";
	}

	if (!(old_plain = ht_plain_dup(stored, rule->url_encode))) {
		return;
	}

	if (rule->remove_always) {
		HT_DEBUG(
						  "handoff_takeover: uuid=%s profile=%s dir=%s var=%s "
						  "action=remove mode=always old=\"%s\" stored=\"%s\"\n",
						  uuid, profile, direction, rule->name, old_plain, stored);
		switch_xml_remove(x);
		free(old_plain);
		return;
	}

	memset(&vc, 0, sizeof(vc));
	vc.variables = variables;

	st = ht_template_expand(&rule->tpl, ht_var_lookup, &vc, NULL, (void *) rctx,
							expanded, sizeof(expanded), tpl_err, sizeof(tpl_err));

	ht_var_ctx_free(&vc);

	if (st == SWITCH_STATUS_NOTFOUND) {
		ht_debug_keep(uuid, profile, direction, rule->name, "no-match", old_plain);
		free(old_plain);
		return;
	}

	if (st != SWITCH_STATUS_SUCCESS) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
						  "handoff_takeover: uuid=%s remove %s: template error: %s\n",
						  uuid, rule->name, tpl_err);
		free(old_plain);
		return;
	}

	if (rule->regexp) {
		switch_regex_t *re = NULL;
		switch_regex_match_t *md = NULL;
		int mc = switch_regex_perform(old_plain, rule->regexp, &re, &md);

		if (mc <= 0) {
			switch_regex_match_safe_free(md);
			switch_regex_safe_free(re);
			ht_debug_keep(uuid, profile, direction, rule->name, "no-match", old_plain);
			free(old_plain);
			return;
		}

		switch_perform_substitution(md, expanded, target, sizeof(target));

		switch_regex_match_safe_free(md);
		switch_regex_safe_free(re);
	} else {
		switch_copy_string(target, expanded, sizeof(target));
	}

	if (!strcmp(target, old_plain)) {
		HT_DEBUG(
						  "handoff_takeover: uuid=%s profile=%s dir=%s var=%s "
						  "action=remove mode=cmp old=\"%s\" stored=\"%s\"\n",
						  uuid, profile, direction, rule->name, old_plain, stored);
		switch_xml_remove(x);
	} else {
		HT_DEBUG(
						  "handoff_takeover: uuid=%s profile=%s dir=%s var=%s "
						  "action=keep reason=target!=old old=\"%s\" target=\"%s\"\n",
						  uuid, profile, direction, rule->name, old_plain, target);
	}

	free(old_plain);
}

/* ------------------------------------------------------------------ */
/* <renames>                                                          */
/* ------------------------------------------------------------------ */

/*
	* Moves the value of rule->name to rule->new_name, optionally transforming
	* it (regexp + value, or a plain value template). The source is removed only
	* on a successful write. This is the "transform + move + drop source"
	* primitive (spec v2 7.8.x).
	*
	* Spec v2 7.6: sip_invite_record_route is gated by allow-record-route. This
	* guard is per-rule: without the profile flag the rename of that single field
	* is skipped (the field stays and the normal gate rejects the row); other
	* <rename> rules are unaffected.
	*/
static void ht_apply_rename_rule(switch_xml_t variables, const ht_rule_t *rule,
								 const ht_recovery_ctx_t *rctx,
								 const char *uuid, const char *profile, const char *direction,
								 switch_bool_t allow_record_route)
{
	switch_xml_t x = switch_xml_child(variables, rule->name);
	const char *stored;
	char *old_plain = NULL;
	char *write_dup = NULL;
	const char *write_value;
	char expanded[HT_VALUE_MAX_LEN + 1];
	char new_plain[HT_VALUE_MAX_LEN + 1];
	char tpl_err[256];
	struct ht_var_ctx vc;
	switch_status_t st;

	if (!strcmp(rule->name, "sip_invite_record_route") && !allow_record_route) {
		ht_debug_keep(uuid, profile, direction, rule->name, "allow-record-route=false", "");
		return;
	}

	if (!x) {
		ht_debug_keep(uuid, profile, direction, rule->name, "absent", "");
		return;
	}

	stored = switch_xml_txt(x);

	if (!stored) {
		stored = "";
	}

	if (!(old_plain = ht_plain_dup(stored, rule->url_encode))) {
		return;
	}

	/* value template (optional: without it the value is moved as-is) */
	if (rule->value_text) {
		memset(&vc, 0, sizeof(vc));
		vc.variables = variables;

		st = ht_template_expand(&rule->tpl, ht_var_lookup, &vc, NULL, (void *) rctx,
								expanded, sizeof(expanded), tpl_err, sizeof(tpl_err));

		ht_var_ctx_free(&vc);

		if (st == SWITCH_STATUS_NOTFOUND) {
			/* do not consume the source when the value cannot be computed */
			ht_debug_keep(uuid, profile, direction, rule->name, "no-match", old_plain);
			free(old_plain);
			return;
		}

		if (st != SWITCH_STATUS_SUCCESS) {
			switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
							  "handoff_takeover: uuid=%s rename %s: template error: %s\n",
							  uuid, rule->name, tpl_err);
			free(old_plain);
			return;
		}
	}

	if (rule->regexp) {
		switch_regex_t *re = NULL;
		switch_regex_match_t *md = NULL;
		int mc = switch_regex_perform(old_plain, rule->regexp, &re, &md);

		if (mc <= 0) {
			switch_regex_match_safe_free(md);
			switch_regex_safe_free(re);
			ht_debug_keep(uuid, profile, direction, rule->name, "no-match", old_plain);
			free(old_plain);
			return;
		}

		if (rule->value_text) {
			switch_perform_substitution(md, expanded, new_plain, sizeof(new_plain));
		} else {
			switch_copy_string(new_plain, old_plain, sizeof(new_plain));
		}

		switch_regex_match_safe_free(md);
		switch_regex_safe_free(re);
	} else if (rule->value_text) {
		switch_copy_string(new_plain, expanded, sizeof(new_plain));
	} else {
		switch_copy_string(new_plain, old_plain, sizeof(new_plain));
	}

	if (rule->has_increment && !ht_increment_value(new_plain, sizeof(new_plain), rule->increment)) {
		HT_DEBUG(
						  "handoff_takeover: uuid=%s profile=%s dir=%s var=%s "
						  "action=increment reason=not-a-number value=\"%s\" delta=%+lld\n",
						  uuid, profile, direction, rule->name, new_plain, rule->increment);
	}

	if (rule->url_encode) {
		write_dup = ht_encoded_dup(new_plain);
		write_value = write_dup ? write_dup : new_plain;
	} else {
		write_value = new_plain;
	}

	HT_DEBUG(
					  "handoff_takeover: uuid=%s profile=%s dir=%s var=%s action=rename "
					  "new-name=%s mode=%s old=\"%s\" new=\"%s\" "
					  "rule={regexp=\"%s\", value=\"%s\"}\n",
					  uuid, profile, direction, rule->name, rule->new_name,
					  rule->regexp ? "regexp" : "plain", old_plain, new_plain,
					  rule->regexp ? rule->regexp : "",
					  rule->value_text ? rule->value_text : "");

	if (!strcmp(rule->name, rule->new_name)) {
		/* rename to itself: behave like <variables> (in-place set) */
		if (ht_meta_set(variables, rule->name, write_value) != SWITCH_STATUS_SUCCESS) {
			switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
							  "handoff_takeover: uuid=%s rename %s: cannot set metadata value\n",
							  uuid, rule->name);
		}
	} else if (ht_meta_set(variables, rule->new_name, write_value) != SWITCH_STATUS_SUCCESS) {
		/* keep the source: the target could not be written */
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
						  "handoff_takeover: uuid=%s rename %s->%s: cannot set metadata value\n",
						  uuid, rule->name, rule->new_name);
	} else {
		switch_xml_remove(x);
	}

	switch_safe_free(write_dup);
	free(old_plain);
}

/* ------------------------------------------------------------------ */
/* Shared rule pass: <renames> -> <variables> -> <removes> -> <adds>  */
/* ------------------------------------------------------------------ */

/*
	* Spec v2 7.8.9. Every rule is applied in document order; a name may carry
	* several rules (dispatch by regexp / fallback). <renames> runs first so a
	* value can be transformed and moved into a new field before the source is
	* dropped; the source is consumed only on success, so a non-matching rule
	* leaves it for the next one. <removes> runs before <adds> so `remove X` +
	* `add X` still means "rewrite from scratch".
	*
	* Used by both the live pass and `handoff_takeover test`.
	*/
void ht_recover_apply_rules(switch_xml_t variables, const ht_profile_rules_t *rules,
							const ht_recovery_ctx_t *rctx,
							const char *profile, const char *direction)
{
	const ht_rule_t *r;

	if (!variables || !rules || !rctx) {
		return;
	}

	for (r = rules->renames; r; r = r->next) {
		ht_apply_rename_rule(variables, r, rctx, rctx->uuid, profile, direction,
							 rules->allow_record_route);
	}

	for (r = rules->vars; r; r = r->next) {
		ht_apply_set_rule(variables, r, rctx, rctx->uuid, profile, direction);
	}

	for (r = rules->removes; r; r = r->next) {
		ht_apply_remove_rule(variables, r, rctx, rctx->uuid, profile, direction);
	}

	for (r = rules->adds; r; r = r->next) {
		ht_apply_add_rule(variables, r, rctx, rctx->uuid, profile, direction);
	}
}

/* ------------------------------------------------------------------ */
/* Restore point (mod_handoff_takeover__restore_point.md)             */
/* ------------------------------------------------------------------ */

/*
 * Recovery reads only the FIRST <callflow> and executes its <extension> from
 * the head, so the only way to resume at a later application is to physically
 * drop the earlier ones. These helpers run when the profile enables
 * restore-point and the first callflow was NOT bridged (bridged_time == 0):
 * they neutralise the stale bridge signal, optionally clone the callflow
 * (keeping the original CDR history) and trim the extension to the LAST
 * HT-RESTORE-POINT=true marker ABOVE the last_executed boundary.
 */

/* bridged_time of the FIRST callflow is "0" (the call was not bridged). */
static switch_bool_t ht_meta_bridged_time_zero(switch_xml_t cdr)
{
	switch_xml_t cf, times;
	const char *bt;

	if (!(cf = switch_xml_child(cdr, "callflow"))) {
		return SWITCH_FALSE;
	}

	if (!(times = switch_xml_child(cf, "times"))) {
		return SWITCH_FALSE;
	}

	bt = switch_xml_txt(switch_xml_child(times, "bridged_time"));

	return (!zstr(bt) && !strcmp(bt, "0")) ? SWITCH_TRUE : SWITCH_FALSE;
}

/* Remove <origination>/<originatee> from the caller_profile of `callflow`. */
static switch_bool_t ht_meta_re_bridge(switch_xml_t callflow)
{
	switch_xml_t cp, x;
	switch_bool_t done = SWITCH_FALSE;

	if (!callflow || !(cp = switch_xml_child(callflow, "caller_profile"))) {
		return SWITCH_FALSE;
	}

	while ((x = switch_xml_child(cp, "origination"))) {
		switch_xml_remove(x);
		done = SWITCH_TRUE;
	}

	while ((x = switch_xml_child(cp, "originatee"))) {
		switch_xml_remove(x);
		done = SWITCH_TRUE;
	}

	return done;
}

/*
 * Drop the stale bridge signal so the core does not set CF_RECOVERING_BRIDGE
 * on a row whose bridged_time is 0: switch_channel_get_partner_uuid() reads
 * signal_bond/originate_signal_bond. <variables> is shared by the whole CDR.
 */
static void ht_meta_remove_bond_vars(switch_xml_t cdr)
{
	static const char *const names[] = {
		"signal_bond",
		"originate_signal_bond",
		"bridge_to",
		"last_bridge_to",
		NULL
	};
	switch_xml_t variables;
	int i;

	if (!(variables = switch_xml_child(cdr, "variables"))) {
		return;
	}

	for (i = 0; names[i]; i++) {
		switch_xml_t x;

		while ((x = switch_xml_child(variables, names[i]))) {
			switch_xml_remove(x);
		}
	}
}

/*
 * The LAST <application app_name="set" app_data="HT-RESTORE-POINT=true"> that
 * sits ABOVE the last_executed boundary. The core marks the current execution
 * cursor with last_executed="true" (switch_ivr.c); everything at or below it
 * has not run yet, so a marker below the boundary is ignored ("its time has
 * not come"). Only the value "true" (case-insensitive) is a marker. If the
 * boundary is absent, the anchor is invalid (NULL) and the step is not applied.
 */
static switch_xml_t ht_meta_last_anchor(switch_xml_t ext)
{
	switch_xml_t ap, last = NULL;
	const size_t mlen = sizeof(HT_META_RESTORE_POINT) - 1;
	switch_bool_t have_boundary = SWITCH_FALSE;

	for (ap = switch_xml_child(ext, "application"); ap; ap = ap->next) {
		const char *app = switch_xml_attr(ap, "app_name");
		const char *data = switch_xml_attr(ap, "app_data");
		const char *le = switch_xml_attr(ap, "last_executed");

		/* boundary: the current execution cursor; do not search below it */
		if (!zstr(le) && !strcasecmp(le, "true")) {
			have_boundary = SWITCH_TRUE;
			break;
		}

		if (zstr(app) || strcasecmp(app, "set") || zstr(data)) {
			continue;
		}

		if (strncasecmp(data, HT_META_RESTORE_POINT, mlen) || data[mlen] != '=') {
			continue;
		}

		if (!strcasecmp(data + mlen + 1, "true")) {
			last = ap;
		}
	}

	return have_boundary ? last : NULL;
}

/* profile_index attr with a fallback (1) and a WARNING when unusable. */
static int ht_meta_profile_index(switch_xml_t callflow, const char *uuid)
{
	const char *v = switch_xml_attr(callflow, "profile_index");
	int val;

	if (zstr(v)) {
		HT_DEBUG("handoff_takeover: uuid=%s callflow has no profile_index, using 1\n", uuid);
		return 1;
	}

	val = atoi(v);

	if (val <= 0) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
						  "handoff_takeover: uuid=%s callflow profile_index='%s' is not a "
						  "number, using 1\n", uuid, v);
		return 1;
	}

	return val;
}

/*
 * Clone the first callflow and place the clone FIRST (recovery reads the first
 * <callflow> by position, not by profile_index). The clone keeps the trimmed
 * extension and always drops origination/originatee. Returns TRUE when the
 * clone was built and inserted.
 */
static switch_bool_t ht_meta_clone_of(switch_xml_t cdr, const char *uuid,
									  struct ht_pass_seen *seen)
{
	switch_xml_t cf, ext, clone, cext, canchor, ap;
	char orig_uid[SWITCH_UUID_FORMATTED_LENGTH + 1] = "";
	char new_uid[SWITCH_UUID_FORMATTED_LENGTH + 1];
	char idx[16];
	switch_size_t off;

	if (!(cf = switch_xml_child(cdr, "callflow"))) {
		return SWITCH_FALSE;
	}

	if (!(ext = switch_xml_child(cf, "extension"))) {
		return SWITCH_FALSE;
	}

	if (!ht_meta_last_anchor(ext)) {
		char key[HT_UUID_LEN + 32];

		switch_snprintf(key, sizeof(key), "A/%s", uuid);

		if (ht_pass_first(seen, key)) {
			switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
							  "handoff_takeover: uuid=%s: restore-point marker '%s=true' "
							  "not found above the last_executed boundary in the first "
							  "callflow, step skipped\n",
							  uuid, HT_META_RESTORE_POINT);
		}

		return SWITCH_FALSE;
	}

	/* unique-id of the original, for the cosmetic clone-of attribute */
	{
		const char *uid = switch_xml_attr(cf, "unique-id");
		switch_xml_t cp;

		if (zstr(uid) && (cp = switch_xml_child(cf, "caller_profile"))) {
			uid = switch_xml_txt(switch_xml_child(cp, "uuid"));
		}

		switch_copy_string(orig_uid, switch_str_nil(uid), sizeof(orig_uid));
	}

	if (!(clone = switch_xml_dup(cf))) {
		return SWITCH_FALSE;
	}

	cext = switch_xml_child(clone, "extension");
	canchor = cext ? ht_meta_last_anchor(cext) : NULL;

	if (!cext || !canchor) {
		switch_xml_free(clone);
		return SWITCH_FALSE;
	}

	/* drop every application before the last marker (keep the marker) */
	while ((ap = switch_xml_child(cext, "application")) && ap != canchor) {
		switch_xml_remove(ap);
	}

	/* the clone never carries a bridge history */
	ht_meta_re_bridge(clone);

	switch_uuid_str(new_uid, sizeof(new_uid));
	switch_xml_set_attr_d(clone, "unique-id", new_uid);

	if (!zstr(orig_uid)) {
		switch_xml_set_attr_d(clone, "clone-of", orig_uid);
	}

	switch_snprintf(idx, sizeof(idx), "%d", ht_meta_profile_index(cf, uuid) + 1);
	switch_xml_set_attr_d(clone, "profile_index", idx);

	/*
	 * Insert the clone before the original. switch_xml_insert() orders by
	 * `off`; use off-1 (or bump the original off 0 -> 1 first) so the clone is
	 * the first <callflow> even when there is no <app_log> to separate it.
	 */
	off = cf->off;

	if (off == 0) {
		cf->off = 1;
		off = 0;
	} else {
		off = off - 1;
	}

	switch_xml_insert(clone, cdr, off);

	HT_DEBUG("handoff_takeover: uuid=%s: restore-point clone %s (clone-of=%s)\n",
			 uuid, new_uid, zstr(orig_uid) ? "(none)" : orig_uid);

	return SWITCH_TRUE;
}

/*
	* Rewrites recovery.metadata before the recovery pass.
 *
 * `profile_column` is recovery.profile_name (the SQL column); `direction`
 * is read from <variables><direction>. Rules are looked up by the pair
 * (spec v2 7.8.2). Rejected rows (spec v2 7.6): sip_invite_record_route
 * present -- the recovery-INVITE would follow a Route set pointing at the
 * source node.
 */
/* meta is char *: switch_xml_parse_str_dup() takes a non-const buffer */
static switch_status_t ht_rewrite_metadata(char *meta,
										   const char *profile_column,
										   const ht_config_t *cfg,
										   const ht_recovery_ctx_t *rctx,
										   struct ht_pass_seen *seen,
										   ht_ports_t *ports, switch_bool_t *deferred,
										   const char *rtp_ip, const char *adv_ip,
										   char **out, const char **reason)
{
	switch_xml_t cdr = NULL, variables = NULL, x = NULL;
	char *xml_text = NULL;
	const char *lip, *lport, *vport, *direction, *meta_profile, *old_adv;
	const ht_profile_rules_t *rules = NULL;
	switch_bool_t mux;
	char port_buf[16];
	int port_val, new_port;

	*out = NULL;

	if (!(cdr = switch_xml_parse_str_dup(meta))) {
		*reason = "metadata XML parse error";
		return SWITCH_STATUS_FALSE;
	}

	if (!(variables = switch_xml_child(cdr, "variables"))) {
		*reason = "metadata has no <variables>";
		goto fail;
	}

	lip = switch_xml_txt(switch_xml_child(variables, "local_media_ip"));
	lport = switch_xml_txt(switch_xml_child(variables, "local_media_port"));

	if (zstr(lip) || zstr(lport)) {
		*reason = "metadata lacks local_media_ip/local_media_port";
		goto fail;
	}

	direction = switch_xml_txt(switch_xml_child(variables, "direction"));

	/*
	 * Spec v2 7.6/7.8.2: rules are selected by (recovery.profile_name column,
	 * metadata direction). allow-record-route="true" in the profile lets a
	 * row with sip_invite_record_route through (a live proxy stays in the
	 * signaling path); the default rejects it, because the recovered INVITE
	 * would follow a route set pointing at the source node.
	 */
	rules = zstr(direction) ? NULL : ht_config_find(cfg, profile_column, direction);

	x = switch_xml_child(variables, "sip_invite_record_route");

	if (x && !zstr(switch_xml_txt(x))) {
		if (!(rules && rules->allow_record_route)) {
			*reason = "sip_invite_record_route is set (proxy in the signaling path)";
			goto fail;
		}

		{
			char key[HT_PROFILE_LEN + HT_DIRECTION_LEN + 8];

			switch_snprintf(key, sizeof(key), "R/%s/%s", profile_column, direction);

			if (ht_pass_first(seen, key)) {
				switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_NOTICE,
								  "handoff_takeover: profile=%s dir=%s: "
								  "sip_invite_record_route allowed by allow-record-route\n",
								  profile_column, direction);
			}
		}
	}

	/*
	 * Spec v2 7.8.2: recovery.profile_name (column) vs recovery_profile_name
	 * (metadata). A mismatch means the recovery-INVITE will go to the
	 * metadata profile while the rules were selected by the column.
	 */
	meta_profile = switch_xml_txt(switch_xml_child(variables, "recovery_profile_name"));

	if (!zstr(meta_profile) && !zstr(profile_column) && strcmp(meta_profile, profile_column)) {
		char key[HT_PROFILE_LEN + HT_PROFILE_LEN + 8];

		switch_snprintf(key, sizeof(key), "W/%s/%s", profile_column, meta_profile);

		if (ht_pass_first(seen, key)) {
			switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
							  "handoff_takeover: recovery.profile_name='%s' but metadata "
							  "recovery_profile_name='%s'; rules are selected by the column\n",
							  profile_column, meta_profile);
		}
	}

	/* 2. builtin media rewrite (spec v2 7.2) -- always, before the rules */
	old_adv = switch_xml_txt(switch_xml_child(variables, "advertised_media_ip"));

	HT_DEBUG(
					  "handoff_takeover: uuid=%s profile=%s dir=%s var=local_media_ip "
					  "action=builtin old=\"%s\" new=\"%s\"\n",
					  rctx->uuid, profile_column, zstr(direction) ? "(none)" : direction, lip, rtp_ip);

	HT_DEBUG(
					  "handoff_takeover: uuid=%s profile=%s dir=%s var=advertised_media_ip "
					  "action=builtin old=\"%s\" new=\"%s\"\n",
					  rctx->uuid, profile_column, zstr(direction) ? "(none)" : direction,
					  switch_str_nil(old_adv), adv_ip);

	if (!(x = switch_xml_child(variables, "local_media_ip")) || !switch_xml_set_txt_d(x, rtp_ip)) {
		*reason = "cannot set local_media_ip";
		goto fail;
	}

	if (!(x = switch_xml_child(variables, "advertised_media_ip"))) {
		x = switch_xml_add_child_d(variables, "advertised_media_ip", 0);
	}

	if (!x || !switch_xml_set_txt_d(x, adv_ip)) {
		*reason = "cannot set advertised_media_ip";
		goto fail;
	}

	/*
	 * 2b. RTP port policy (spec v2 7.4.3): audio always, video when present.
	 * rtcp_mux is the state of THIS leg; the partner is not consulted
	 * (spec v2 7.4.6). A row without a port is deferred (takeover = 2) by
	 * the caller instead of being restored on a port that does not exist.
	 */
	mux = switch_true(switch_xml_txt(switch_xml_child(variables, "rtcp_mux")));
	port_val = atoi(lport);
	new_port = port_val;

	if (ports && ht_ports_choose(ports, rtp_ip, port_val, mux, rctx->uuid, &new_port) != SWITCH_STATUS_SUCCESS) {
		if (deferred) {
			*deferred = SWITCH_TRUE;
		}
		*reason = "no RTP ports available";
		goto fail;
	}

	if (new_port > 0) {
		switch_snprintf(port_buf, sizeof(port_buf), "%d", new_port);

		if (!(x = switch_xml_child(variables, "local_media_port")) ||
			!switch_xml_set_txt_d(x, port_buf)) {
			*reason = "cannot set local_media_port";
			goto fail;
		}
	}

	vport = switch_xml_txt(switch_xml_child(variables, "local_video_port"));

	if (!zstr(vport) && atoi(vport) > 0) {
		port_val = atoi(vport);
		new_port = port_val;

		if (ports && ht_ports_choose(ports, rtp_ip, port_val, mux, rctx->uuid, &new_port) != SWITCH_STATUS_SUCCESS) {
			if (deferred) {
				*deferred = SWITCH_TRUE;
			}
			*reason = "no RTP ports available (video)";
			goto fail;
		}

		switch_snprintf(port_buf, sizeof(port_buf), "%d", new_port);

		if (!(x = switch_xml_child(variables, "local_video_port")) ||
			!switch_xml_set_txt_d(x, port_buf)) {
			*reason = "cannot set local_video_port";
			goto fail;
		}
	}

	/* 3. configured rules: selected by (column profile, metadata direction) */
	if (zstr(direction)) {
		char key[HT_PROFILE_LEN + 8];

		switch_snprintf(key, sizeof(key), "N/%s", profile_column);

		if (ht_pass_first(seen, key)) {
			HT_DEBUG(
							  "handoff_takeover: profile=%s: metadata has no <direction>, "
							  "variable rules are not applied\n", profile_column);
		}
	} else if (!rules) {
		char key[HT_PROFILE_LEN + HT_DIRECTION_LEN + 8];

		switch_snprintf(key, sizeof(key), "M/%s/%s", profile_column, direction);

		if (ht_pass_first(seen, key)) {
			HT_DEBUG(
							  "handoff_takeover: profile=%s dir=%s: no matching <profile> "
							  "block, variable rules are not applied\n", profile_column, direction);
		}
	} else {
		/* spec v2 7.8.9: renames -> variables -> removes -> adds */
		ht_recover_apply_rules(variables, rules, rctx, profile_column, direction);
	}

	/*
		* Restore point (mod_handoff_takeover__restore_point.md): only for a
		* non-bridged first callflow. clone_of clones it (keeping the original CDR
		* history) and always drops origination/originatee; re_bridge drops them in
		* the first callflow. The stale bridge signal is removed so the core does
		* not set CF_RECOVERING_BRIDGE and actually executes the extension.
		*/
	if (rules && (rules->clone_of || rules->re_bridge) && ht_meta_bridged_time_zero(cdr)) {
		ht_meta_remove_bond_vars(cdr);

		if (rules->clone_of && ht_meta_clone_of(cdr, rctx->uuid, seen)) {
			ht_meta_re_bridge(switch_xml_child(cdr, "callflow"));
		} else if (rules->re_bridge) {
			ht_meta_re_bridge(switch_xml_child(cdr, "callflow"));
		}
	}

	if (!(xml_text = switch_xml_toxml_nolock(cdr, SWITCH_FALSE))) {
		*reason = "metadata serialize error";
		goto fail;
	}

	switch_xml_free(cdr);
	*out = xml_text;

	return SWITCH_STATUS_SUCCESS;

  fail:
	switch_xml_free(cdr);
	return SWITCH_STATUS_FALSE;
}

static void ht_cleanup_source_rows(switch_cache_db_handle_t *db, const char *uuid, const char *hostname)
{
	char *sql;

	/* spec v2 10: the core addresses its own UPDATE/DELETE by uuid only,
	 * so the source rows must be removed by (uuid, hostname). */
	sql = switch_mprintf("delete from channels where uuid='%q' and hostname='%q'", uuid, hostname);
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
}

/*
 * Publish handoff_takeover::sessions_purge_done on this node (spec v2 11.2.1).
 * The same event travels back over ESL from the source; the target re-fires it
 * locally so a consumer sees one uniform ack regardless of who reports.
 *
 * Schema 2: every chunk gets its own done event carrying the shared batch-id
 * and chunk-index/chunk-total, so a consumer can sum the chunks. The uuid
 * lists travel in the body ("cleaned:<csv>\nfailed:<csv>"); the numeric
 * counters stay as headers.
 */
static void ht_fire_purge_done(const char *source, const char *target,
							   const char *batch_id, int chunk_index, int chunk_total,
							   const char *cleaned, const char *failed,
							   int n_cleaned, int n_failed, switch_bool_t include_lists,
							   const char *result)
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
		/*
		 * result: "ok" for a real ack from the source, "fail connect" /
		 * "no response" for the synthetic ack the target publishes itself.
		 */
		switch_event_add_header_string(event, SWITCH_STACK_BOTTOM, "result", switch_str_nil(result));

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

/*
 * Publish handoff_takeover::source_unreachable when the source did not confirm
 * sessions_purge: either the ESL connect never succeeded ("fail connect") or
 * the connection was up but no ack arrived within ack-timeout-ms
 * ("no response"). The `event` header names the request that was not
 * confirmed, so a consumer knows the context.
 */
static void ht_fire_source_unreachable(const char *source, const char *target,
									   const char *host, int port,
									   const char *reason, int requested,
									   const char *batch_id, const char *result)
{
	switch_event_t *event = NULL;
	char hostport[128];

	switch_snprintf(hostport, sizeof(hostport), "%s:%d", switch_str_nil(host), port);

	if (ht_event_create(&event, HT_EVENT_SOURCE_UNREACHABLE) == SWITCH_STATUS_SUCCESS) {
		switch_event_add_header_string(event, SWITCH_STACK_BOTTOM, "target", switch_str_nil(target));
		switch_event_add_header_string(event, SWITCH_STACK_BOTTOM, "source", switch_str_nil(source));
		switch_event_add_header_string(event, SWITCH_STACK_BOTTOM, "host", hostport);
		switch_event_add_header_string(event, SWITCH_STACK_BOTTOM, "reason", switch_str_nil(reason));
		switch_event_add_header(event, SWITCH_STACK_BOTTOM, "requested", "%d", requested);
		switch_event_add_header_string(event, SWITCH_STACK_BOTTOM, "event", HT_EVENT_SESSIONS_PURGE);
		switch_event_add_header_string(event, SWITCH_STACK_BOTTOM, "batch-id", switch_str_nil(batch_id));
		switch_event_add_header_string(event, SWITCH_STACK_BOTTOM, "result", switch_str_nil(result));
		switch_event_fire(&event);
	}
}

/* Split a CSV into a heap array of uuid pointers (the buffer owns the text). */
static int ht_purge_split_csv(const char *csv, int requested, char **out_buf, char ***out_argv)
{
	char *buf;
	char **argv;
	int n;

	*out_buf = NULL;
	*out_argv = NULL;

	if (zstr(csv) || requested <= 0) {
		return 0;
	}

	if (!(buf = strdup(csv))) {
		return 0;
	}

	if (!(argv = calloc((size_t) requested, sizeof(*argv)))) {
		free(buf);
		return 0;
	}

	n = switch_separate_string(buf, ',', argv, requested);

	*out_buf = buf;
	*out_argv = argv;

	return n;
}

/* One done event per chunk; a single source_unreachable per failed batch. */
struct ht_purge_notify_ctx {
	const char *source;
	const char *target;
	const char *host;
	int port;
	switch_bool_t ack_lists;
	int requested;
	int unreachable_fired;
};

static void ht_purge_chunk_cb(void *ctx, const ht_esl_chunk_result_t *chunk)
{
	struct ht_purge_notify_ctx *c = (struct ht_purge_notify_ctx *) ctx;
	switch_bool_t ok = !strcmp(switch_str_nil(chunk->result), "ok");

	if (!ok && !c->unreachable_fired) {
		c->unreachable_fired = 1;
		ht_fire_source_unreachable(c->source, c->target, c->host, c->port,
								   chunk->result, c->requested,
								   chunk->batch_id, chunk->result);
	}

	ht_fire_purge_done(c->source, c->target, chunk->batch_id,
					   chunk->chunk_index, chunk->chunk_total,
					   chunk->uuids_cleaned, chunk->uuids_failed,
					   chunk->cleaned, chunk->failed, c->ack_lists, chunk->result);
}

/*
 * No ESL host: publish a synthetic "fail connect" done per chunk locally, so
 * the outcome is never silent even when the source address is unknown.
 */
static void ht_purge_notify_no_host(const char *source, const char *target,
									const char *csv, int requested,
									switch_bool_t ack_lists)
{
	char batch_id[SWITCH_UUID_FORMATTED_LENGTH + 1];
	char *buf = NULL;
	char **argv = NULL;
	int n = 0;
	int total = (requested <= 0) ? 1 : (requested + HT_CHUNK_MAX - 1) / HT_CHUNK_MAX;
	int i;

	switch_uuid_str(batch_id, sizeof(batch_id));
	n = ht_purge_split_csv(csv, requested, &buf, &argv);

	ht_fire_source_unreachable(source, target, "", 0, "no source_local_ip",
							   requested, batch_id, "fail connect");

	for (i = 0; i < total; i++) {
		int off = i * HT_CHUNK_MAX;
		int cnt = 0;
		char *failed_csv = NULL;

		if (requested > 0) {
			cnt = requested - off;

			if (cnt > HT_CHUNK_MAX) {
				cnt = HT_CHUNK_MAX;
			}
			if (cnt < 0) {
				cnt = 0;
			}
		}

		if (ack_lists && cnt > 0 && argv) {
			int j;
			size_t cap = (size_t) cnt * HT_UUID_LEN + 1;
			size_t len = 0;

			if ((failed_csv = malloc(cap))) {
				failed_csv[0] = '\0';

				for (j = 0; j < cnt && off + j < n; j++) {
					len += switch_snprintf(failed_csv + len, cap - len, "%s%s",
										   j ? "," : "", argv[off + j]);
				}
			}
		}

		ht_fire_purge_done(source, target, batch_id, i, total,
						   NULL, failed_csv, 0, cnt, ack_lists, "fail connect");
		free(failed_csv);
	}

	free(argv);
	free(buf);
}

/*
 * Ask the source node to drop its live copies of the moved sessions
 * (spec v2 11.2). Without it the source keeps relaying RTP and its hangup
 * deletes the recovery row for EVERY node. Best effort: a timeout does not
 * stop the transfer, because the normal failure case is a dead source.
 *
 * The batch is sent in HT_CHUNK_MAX-sized chunks over ONE ESL connection. The
 * source answers each chunk with sessions_purge_done; a timeout at chunk i
 * synthetically completes i..N-1 as "no response" (connect failures become
 * "fail connect"). One done event is published locally per chunk.
 */
static void ht_notify_source_purge(const ht_config_t *cfg, const char *host,
								   const char *source_uuid, const char *csv, int requested)
{
	ht_esl_cfg_t ecfg;
	struct ht_purge_notify_ctx ctx;
	char *buf = NULL;
	char **argv = NULL;
	int n = 0;
	int out_cleaned = 0, out_failed = 0, out_chunks = 0;
	switch_status_t status;
	switch_time_t started;

	if (zstr(host)) {
		return;
	}

	memset(&ecfg, 0, sizeof(ecfg));
	ecfg.ack_lists = SWITCH_TRUE;

	if (cfg) {
		switch_copy_string(ecfg.user, cfg->esl_user, sizeof(ecfg.user));
		switch_copy_string(ecfg.password, cfg->esl_password, sizeof(ecfg.password));
		ecfg.port = cfg->esl_port;
		ecfg.timeout_ms = cfg->esl_timeout_ms;
		ecfg.retry = cfg->esl_retry;
		ecfg.retry_interval_ms = cfg->esl_retry_interval_ms;
		ecfg.ack_timeout_ms = cfg->esl_ack_timeout_ms;
		ecfg.ack_lists = cfg->esl_ack_lists;
	}

	if (ecfg.port == 0) {
		ecfg.port = 8021;
	}

	if (ecfg.timeout_ms <= 0) {
		ecfg.timeout_ms = 3000;
	}

	if (ecfg.retry_interval_ms <= 0) {
		ecfg.retry_interval_ms = HT_ESL_RETRY_INTERVAL_DEF;
	}

	if (ecfg.ack_timeout_ms <= 0) {
		ecfg.ack_timeout_ms = HT_ESL_ACK_TIMEOUT_DEF;
	}

	if (zstr(ecfg.password)) {
		switch_copy_string(ecfg.password, "ClueCon", sizeof(ecfg.password));
	}

	n = ht_purge_split_csv(csv, requested, &buf, &argv);

	memset(&ctx, 0, sizeof(ctx));
	ctx.source = source_uuid;
	ctx.target = ht_globals.switchs_uuid;
	ctx.host = host;
	ctx.port = (int) ecfg.port;
	ctx.ack_lists = ecfg.ack_lists;
	ctx.requested = requested;

	started = switch_micro_time_now();
	status = ht_esl_sessions_purge_batch(host, &ecfg, source_uuid, ht_globals.switchs_uuid,
										 (const char *const *) argv, n,
										 ht_purge_chunk_cb, &ctx,
										 &out_cleaned, &out_failed, &out_chunks);

	HT_DEBUG("handoff_takeover: switchs_uuid=%s source=%s:%d result=%s took=%dms\n",
			 switch_str_nil(source_uuid), host, (int) ecfg.port,
			 status == SWITCH_STATUS_SUCCESS ? "Ok" : "Failed",
			 (int) ((switch_micro_time_now() - started) / 1000));

	if (status == SWITCH_STATUS_SUCCESS) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_NOTICE,
						  "handoff_takeover: sessions_purge to %s:%d: purged=%d failed=%d chunks=%d\n",
						  host, (int) ecfg.port, out_cleaned, out_failed, out_chunks);
	} else {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
						  "handoff_takeover: sessions_purge to %s:%d not confirmed on every "
						  "chunk; the source keeps its sessions, continuing\n",
						  host, (int) ecfg.port);
	}

	free(argv);
	free(buf);
}

/* ------------------------------------------------------------------ */
/* sessions_purge fan-out by (source_local_ip, source_switchs_uuid)    */
/* ------------------------------------------------------------------ */

/*
	* A batch may contain rows claimed from different source nodes (leftovers of
	* earlier runs). Each destination must receive only its own uuids, and host
	* and source uuid must come from the SAME row (spec v2 11.2).
	*/
struct ht_purge_group {
	char host[64];
	char source_uuid[64];
	ht_uuid_csv_t csv;
};

static int ht_purge_group_add(struct ht_purge_group *groups, int *n_groups, int max,
							  const char *host, const char *source_uuid, const char *uuid)
{
	const char *h = switch_str_nil(host);
	const char *s = switch_str_nil(source_uuid);
	int i;

	for (i = 0; i < *n_groups; i++) {
		if (!strcmp(groups[i].host, h) && !strcmp(groups[i].source_uuid, s)) {
			ht_uuid_csv_add(&groups[i].csv, uuid);
			return 0;
		}
	}

	if (*n_groups >= max) {
		return -1;
	}

	switch_copy_string(groups[*n_groups].host, h, sizeof(groups[*n_groups].host));
	switch_copy_string(groups[*n_groups].source_uuid, s, sizeof(groups[*n_groups].source_uuid));
	ht_uuid_csv_add(&groups[*n_groups].csv, uuid);
	(*n_groups)++;

	return 0;
}

switch_status_t ht_recover_profile(const char *profile_name, const ht_uuid_filter_t *filter,
								   int *recovered, int *verified, int *cleaned,
								   ht_uuid_csv_t *ok, ht_uuid_csv_t *fail,
								   switch_stream_handle_t *stream)
{
	switch_cache_db_handle_t *db = NULL;
	struct ht_rows *rs = NULL;
	const ht_config_t *cfg = NULL;
	struct ht_pass_seen seen;
	char *sql = NULL;
	char *errmsg = NULL;
	char rtp_ip[64] = "";
	char adv_ip[64] = "";
	const char *my = ht_globals.switchs_uuid;
	ht_ports_t *ports = NULL;
	ht_ports_stats_t pstats;
	struct ht_purge_group *groups = NULL;
	int n_groups = 0;
	int i, rewritten = 0, skipped = 0, deferred_n = 0;

	*recovered = 0;
	*verified = 0;

	if (cleaned) {
		*cleaned = 0;
	}

	if (zstr(profile_name) || zstr(my)) {
		HT_WRITE(stream, "-ERR no switchs_uuid on this node\n");
		return SWITCH_STATUS_FALSE;
	}

	if (ht_profile_media(profile_name, rtp_ip, sizeof(rtp_ip), adv_ip, sizeof(adv_ip)) != SWITCH_STATUS_SUCCESS) {
		HT_WRITE(stream, "-ERR profile %s: cannot read RTP-IP/Ext-RTP-IP via sofia.status.info\n", profile_name);
		return SWITCH_STATUS_FALSE;
	}

	if (zstr(adv_ip)) {
		switch_copy_string(adv_ip, rtp_ip, sizeof(adv_ip));
	}

	/* snapshot the live configuration; reload cannot free it under us */
	cfg = ht_config_acquire();

	if (switch_core_db_handle(&db) != SWITCH_STATUS_SUCCESS) {
		HT_WRITE(stream, "-ERR cannot open core db\n");
		ht_config_release(cfg);
		return SWITCH_STATUS_FALSE;
	}

	/*
	 * Port policy (spec v2 7.4): the busy hash is built from the in-memory
	 * session snapshot. Without the snapshot the batch is aborted and rolled
	 * back (spec v2 7.4.7) instead of restoring rows blindly.
	 */
	ports = ht_ports_new(ht_ports_parse_policy(cfg ? cfg->ports_policy : NULL),
						 cfg ? cfg->ports_probe : SWITCH_TRUE);

	if (!ports) {
		HT_WRITE(stream, "-ERR cannot take the session snapshot; batch aborted\n");
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR,
						  "handoff_takeover: session snapshot failed, aborting the batch\n");
		ht_recovery_rollback(db, "snapshot_failed");
		switch_cache_db_release_db_handle(&db);
		ht_config_release(cfg);
		return SWITCH_STATUS_FALSE;
	}

	rs = calloc(1, sizeof(*rs));

	if (rs) {
		rs->rows = calloc(HT_MAX_ROWS, sizeof(*rs->rows));
		rs->filter = filter;
	}

	if (!rs || !rs->rows) {
		HT_WRITE(stream, "-ERR memory allocation failure\n");
		goto done;
	}

	/* one group per distinct (host, source uuid); bounded by the row cap */
	if (!(groups = calloc(HT_MAX_ROWS, sizeof(*groups)))) {
		HT_WRITE(stream, "-ERR memory allocation failure\n");
		goto done;
	}

	memset(&seen, 0, sizeof(seen));

	/* 1. claimed rows of this profile (spec v2 6.2 scope) */
	sql = switch_mprintf("select uuid, hostname, metadata, runtime_uuid, technology, takeover, "
						 "switchs_uuid, source_switchs_uuid, source_local_ip "
						 "from recovery "
						 "where technology='%q' and profile_name='%q' and takeover=1 "
						 "and switchs_uuid='%q' and runtime_uuid!='%q'",
						 HT_TECHNOLOGY, profile_name, my, switch_core_get_uuid());

	if (!sql) {
		HT_WRITE(stream, "-ERR memory allocation failure\n");
		goto done;
	}

	switch_cache_db_execute_sql_callback(db, sql, ht_collect_rows_cb, rs, &errmsg);

	if (errmsg) {
		HT_WRITE(stream, "-ERR SQL error: %s\n", errmsg);
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "handoff_takeover: SQL error: %s\n", errmsg);
		switch_safe_free(errmsg);
	}
	switch_safe_free(sql);

	if (rs->n == 0) {
		goto done;
	}

	/* 2. rewrite media addresses and configured variables (spec v2 7) */
	for (i = 0; i < rs->n; i++) {
		char *new_meta = NULL;
		const char *reason = NULL;
		switch_bool_t deferred = SWITCH_FALSE;
		ht_recovery_ctx_t rctx;

		if (zstr(rs->rows[i].meta)) {
			skipped++;
			continue;
		}

		memset(&rctx, 0, sizeof(rctx));
		rctx.hostname = rs->rows[i].hostname;
		rctx.profile_name = profile_name;
		rctx.uuid = rs->rows[i].uuid;
		rctx.runtime_uuid = rs->rows[i].runtime_uuid;
		rctx.technology = rs->rows[i].technology;
		rctx.takeover = rs->rows[i].takeover;
		rctx.switchs_uuid = rs->rows[i].switchs_uuid;
		/*
		 * source_switchs_uuid is the row's origin (spec v2 4.2). It does not
		 * affect selection, quota or recovery; it is exposed to templates
		 * only, for configurations written before the column was deprecated.
		 */
		rctx.source_switchs_uuid = rs->rows[i].source_switchs_uuid;
		rctx.source_local_ip = rs->rows[i].source_local_ip;

		if (ht_rewrite_metadata(rs->rows[i].meta, profile_name, cfg, &rctx, &seen,
								ports, &deferred, rtp_ip, adv_ip,
								&new_meta, &reason) != SWITCH_STATUS_SUCCESS) {
			if (deferred) {
				/*
				 * Spec v2 7.4.6: keep the row in the DB, out of every pass,
				 * until `takeover retry` puts it back into the queue.
				 */
				sql = switch_mprintf("update recovery set takeover=2 "
									 "where uuid='%q' and hostname='%q' "
									 "and takeover=1 and switchs_uuid='%q'",
									 rs->rows[i].uuid, rs->rows[i].hostname, my);

				if (sql) {
					switch_cache_db_execute_sql(db, sql, NULL);
					switch_safe_free(sql);
				}

				deferred_n++;
				HT_WRITE(stream, "  deferred %s: %s\n", rs->rows[i].uuid, switch_str_nil(reason));
				switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
								  "handoff_takeover: %s deferred (takeover=2): %s\n",
								  rs->rows[i].uuid, switch_str_nil(reason));
			} else {
				switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
								  "handoff_takeover: %s skipped: %s\n", rs->rows[i].uuid, switch_str_nil(reason));
				HT_WRITE(stream, "  skipped %s: %s\n", rs->rows[i].uuid, switch_str_nil(reason));
				skipped++;
			}
			continue;
		}

		sql = switch_mprintf("update recovery set metadata='%q' "
							 "where uuid='%q' and hostname='%q' and takeover=1 and switchs_uuid='%q'",
							 new_meta, rs->rows[i].uuid, rs->rows[i].hostname, my);

		if (sql && switch_cache_db_execute_sql(db, sql, &errmsg) == SWITCH_STATUS_SUCCESS) {
			rewritten++;
			/*
			 * The row is rewritten and will be resurrected: the source must
			 * drop its live copy (spec v2 11.2). Added only after the confirmed
			 * UPDATE, so a failed write never purges a session that will not
			 * come back. Grouped by the row's own (host, source uuid).
			 */
			if (ht_purge_group_add(groups, &n_groups, HT_MAX_ROWS,
								   rs->rows[i].source_local_ip,
								   rs->rows[i].source_switchs_uuid,
								   rs->rows[i].uuid) != 0) {
				switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
								  "handoff_takeover: profile %s: too many purge destinations, "
								  "%s is not reported to the source\n",
								  profile_name, rs->rows[i].uuid);
			}
		} else {
			switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
							  "handoff_takeover: metadata update failed for %s: %s\n",
							  rs->rows[i].uuid, switch_str_nil(errmsg));
			switch_safe_free(errmsg);
		}

		switch_safe_free(sql);
		switch_safe_free(new_meta);
	}

	/*
	 * 2c. Tell the source node to purge its live copies BEFORE the recovery
	 * pass (spec v2 11.2). Best effort: if the source is unreachable it is
	 * most likely dead, which is the normal failure case.
	 */
	for (i = 0; i < n_groups; i++) {
		struct ht_purge_group *g = &groups[i];

		if (g->csv.n <= 0) {
			continue;
		}

		if (zstr(g->host)) {
			switch_bool_t ack_lists = (cfg && !cfg->esl_ack_lists) ? SWITCH_FALSE : SWITCH_TRUE;

			switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
							  "handoff_takeover: profile %s: no source_local_ip, cannot "
							  "ask the source to purge %d session(s)\n",
							  profile_name, g->csv.n);

			/*
			 * No host to connect to: report the same machine-readable signal
			 * a failed connect produces (one source_unreachable plus one done
			 * per chunk), so the purge outcome is never silent.
			 */
			ht_purge_notify_no_host(g->source_uuid, ht_globals.switchs_uuid,
									g->csv.buf, g->csv.n, ack_lists);
		} else {
			ht_notify_source_purge(cfg, g->host, g->source_uuid, g->csv.buf, g->csv.n);
		}
	}

	/* 3. recovery pass (spec v2 6), scoped by the same uuid filter */
	if (rewritten > 0) {
		int r = ht_recovery_recover(profile_name, filter);
		*recovered = (r > 0) ? r : 0;
	}

	/* 4. verify: sessions must exist on this node */
	for (i = 0; i < rs->n; i++) {
		switch_core_session_t *session = switch_core_session_locate(rs->rows[i].uuid);

		if (session) {
			rs->rows[i].alive = SWITCH_TRUE;
			(*verified)++;
			ht_uuid_csv_add(ok, rs->rows[i].uuid);
			switch_core_session_rwunlock(session);
		} else {
			ht_uuid_csv_add(fail, rs->rows[i].uuid);
		}
	}

	/*
	 * 5. clean the source node rows for verified sessions (spec v2 10).
	 * The surviving session emits the platform CDR; the source rows are
	 * bookkeeping only and would otherwise produce a phantom CDR.
	 */
	for (i = 0; i < rs->n; i++) {
		if (rs->rows[i].alive) {
			ht_cleanup_source_rows(db, rs->rows[i].uuid, rs->rows[i].hostname);

			/*
			 * Spec v2 6.3: delete the recovery row only after the session is
			 * confirmed alive. Rows that were not resurrected stay claimed for
			 * diagnostics/retry. `rewritten > 0` means the recovery pass ran
			 * for this profile; otherwise a pre-existing local session must
			 * not consume the row.
			 */
			if (rewritten > 0) {
				sql = switch_mprintf("delete from recovery where uuid='%q' and hostname='%q' "
									 "and profile_name='%q' and takeover=1 and switchs_uuid='%q'",
									 rs->rows[i].uuid, rs->rows[i].hostname,
									 profile_name, my);
				if (sql) {
					switch_cache_db_execute_sql(db, sql, NULL);
					switch_safe_free(sql);
				}
			}

			if (cleaned) {
				(*cleaned)++;
			}
		}
	}

	ht_ports_get_stats(ports, &pstats);

	/*
	 * Port policy visibility (spec v2 7.4, 11.1): one NOTICE per profile with
	 * the whole picture, and a WARNING when a port was kept without the
	 * allocator reservation (risk R14).
	 */
	switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_NOTICE,
					  "handoff_takeover: profile %s ports: checked=%d kept=%d "
					  "remapped=%d conflicts=%d batch_hits=%d failed=%d db_dups=%d\n",
					  profile_name, pstats.checked, pstats.kept, pstats.remapped,
					  pstats.conflicts, pstats.batch_hits, pstats.failed, pstats.db_dups);

	if (pstats.kept > 0) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
						  "handoff_takeover: profile %s: %d port(s) kept without an "
						  "allocator reservation (risk R14); policy=remap avoids it\n",
						  profile_name, pstats.kept);
	}

	if (pstats.failed > 0 || deferred_n > 0) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
						  "handoff_takeover: profile %s: %d row(s) deferred (takeover=2), "
						  "%d port request(s) failed; `takeover retry` re-queues them\n",
						  profile_name, deferred_n, pstats.failed);
	}

	HT_WRITE(stream, "  profile %s: claimed=%d rewritten=%d skipped=%d deferred=%d "
			 "recovered=%d verified=%d cleaned=%d ports: kept=%d remapped=%d "
			 "conflicts=%d failed=%d\n",
			 profile_name, rs->n, rewritten, skipped, deferred_n, *recovered, *verified,
			 cleaned ? *cleaned : 0, pstats.kept, pstats.remapped,
			 pstats.conflicts, pstats.failed);

	 done:
	/* reservations that never reached a session are a leak (spec v2 7.4.5) */
	ht_ports_release_unused(ports);
	ht_ports_destroy(&ports);

	if (groups) {
	 for (i = 0; i < n_groups; i++) {
	 	ht_uuid_csv_free(&groups[i].csv);
	 }
	 free(groups);
	}

	if (rs) {
		if (rs->rows) {
			for (i = 0; i < rs->n; i++) {
				switch_safe_free(rs->rows[i].meta);
			}
			free(rs->rows);
		}
		free(rs);
	}
	switch_cache_db_release_db_handle(&db);
	ht_config_release(cfg);

	return SWITCH_STATUS_SUCCESS;
}
