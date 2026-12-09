/*
 * FreeSWITCH Modular Media Switching Software Library / Soft-Switch Application
 * Copyright (C) 2005-2026, Anthony Minessale II <anthm@freeswitch.org>
 *
 * Version: MPL 2.0
 *
 * Contributor(s):
 * Filippov Anatoliy <error.email@mail.ru>
 *
 * ht_config.c -- handoff_takeover.conf.xml parser and live configuration
 *
 * Spec v2 13: the file is read DIRECTLY with switch_xml_parse_file().
 * switch_xml_open_cfg() would only locate the node inside the cached
 * MAIN_XML_ROOT (rebuilt by `reloadxml`), so `reload` after editing the file
 * would be a silent no-op. A consequence of the direct read is that $${...}
 * is not expanded by the FreeSWITCH preprocessor: the module expands it here.
 *
 * Validation and defaults are described in spec v2 7.8.7.
 */

#include <sys/stat.h>

#include "mod_handoff_takeover.h"
#include "ht_config.h"
#include "ht_sql.h"

#define HT_CONF_NAME "handoff_takeover.conf.xml"

static ht_config_t *ht_cfg_current = NULL;
static switch_mutex_t *ht_cfg_mutex = NULL;

/* ------------------------------------------------------------------ */
/* Small helpers                                                      */
/* ------------------------------------------------------------------ */

static void ht_conf_set_err(char *err, switch_size_t errlen, const char *fmt, ...)
{
	va_list ap;

	if (!err || !errlen) {
		return;
	}

	va_start(ap, fmt);
	switch_vsnprintf(err, errlen, fmt, ap);
	va_end(ap);
}

static void ht_conf_path(char *buf, switch_size_t len)
{
	switch_snprintf(buf, len, "%s%sautoload_configs%s%s",
					SWITCH_GLOBAL_dirs.conf_dir, SWITCH_PATH_SEPARATOR,
					SWITCH_PATH_SEPARATOR, HT_CONF_NAME);
}

static char *ht_conf_strdup(const char *s)
{
	char *d;

	if (!s) {
		return NULL;
	}

	d = malloc(strlen(s) + 1);

	if (d) {
		strcpy(d, s);
	}

	return d;
}

static switch_bool_t ht_conf_value_has_reserved(const char *s)
{
	/*
	 * The core restores a session by switch_url_decode()ing every variable
	 * taken from recovery.metadata (switch_core_session.c). That decoder
	 * rewrites only "%XX" sequences; every other character passes through
	 * unchanged. So only '%' can corrupt a value stored with
	 * url-encode="false" -- '@', ':', ';', '=', '&', space etc. are safe.
	 */
	return (s && strchr(s, '%')) ? SWITCH_TRUE : SWITCH_FALSE;
}

/* increment="+N" / "-N": a sign followed by at least one digit (spec v2 7.8.4). */
static switch_bool_t ht_conf_increment_ok(const char *s)
{
	if (!s || (*s != '+' && *s != '-')) {
		return SWITCH_FALSE;
	}

	if (!s[1]) {
		return SWITCH_FALSE;
	}

	for (s++; *s; s++) {
		if (*s < '0' || *s > '9') {
			return SWITCH_FALSE;
		}
	}

	return SWITCH_TRUE;
}

static switch_bool_t ht_conf_regexp_ok(const char *regexp, char *err, switch_size_t errlen)
{
	int code = 0;
	unsigned int offset = 0;
	switch_regex_t *re = NULL;

	re = switch_regex_compile(regexp, 0, &code, &offset, NULL);

	if (!re) {
		ht_conf_set_err(err, errlen, "regexp error at offset %u (code %d)", offset, code);
		return SWITCH_FALSE;
	}

	switch_regex_free(re);

	return SWITCH_TRUE;
}

/*
 * Expand $${name} using the module's own globals. Unknown names are kept
 * literally and reported (spec v2 13.3).
 */
static switch_status_t ht_conf_expand_globals(const char *in, char **out)
{
	switch_stream_handle_t stream = { 0 };
	const char *lit = in, *p;

	SWITCH_STANDARD_STREAM(stream);

	if (out) {
		*out = NULL;
	}

	if (!in) {
		return SWITCH_STATUS_FALSE;
	}

	while ((p = strstr(lit, "$${")) != NULL) {
		const char *end = strchr(p + 3, '}');

		if (p > lit) {
			stream.write_function(&stream, "%.*s", (int)(p - lit), lit);
		}

		if (!end) {
			stream.write_function(&stream, "%s", p);
			lit = p + strlen(p);
			break;
		}

		{
			char name[128];
			switch_size_t n = end - (p + 3);

			if (n >= sizeof(name)) {
				stream.write_function(&stream, "%.*s", (int)(end - p + 1), p);
			} else {
				const char *value;

				memcpy(name, p + 3, n);
				name[n] = '\0';

				value = switch_core_get_variable(name);

				if (value) {
					stream.write_function(&stream, "%s", value);
				} else {
					switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
									  "handoff_takeover: %s: $${%s} is not defined, kept literally\n",
									  HT_CONF_NAME, name);
					stream.write_function(&stream, "%.*s", (int)(end - p + 1), p);
				}
			}
		}

		lit = end + 1;
	}

	if (*lit) {
		stream.write_function(&stream, "%s", lit);
	}

	if (out) {
		*out = stream.data ? stream.data : ht_conf_strdup("");
	} else {
		switch_safe_free(stream.data);
	}

	return SWITCH_STATUS_SUCCESS;
}

/* ------------------------------------------------------------------ */
/* Name policy (spec v2 7.8.7)                                        */
/* ------------------------------------------------------------------ */

switch_bool_t ht_config_name_forbidden(const char *name)
{
	static const char *const media[] = {
		"local_media_ip",
		"local_media_port",
		"advertised_media_ip",
		NULL
	};
	int i;

	if (zstr(name)) {
		return SWITCH_TRUE;
	}

	for (i = 0; ht_peer_var_names[i]; i++) {
		if (!strcmp(name, ht_peer_var_names[i])) {
			return SWITCH_TRUE;
		}
	}

	for (i = 0; media[i]; i++) {
		if (!strcmp(name, media[i])) {
			return SWITCH_TRUE;
		}
	}

	/* system / event variables: FreeSWITCH-Hostname, Event-Date-GMT, ... */
	if (switch_regex_match(name, "^[A-Z][a-zA-Z0-9]*(-[A-Z][a-zA-Z0-9]*)*$") == SWITCH_STATUS_SUCCESS) {
		return SWITCH_TRUE;
	}

	return SWITCH_FALSE;
}

switch_bool_t ht_config_name_recovery_critical(const char *name)
{
	static const char *const critical[] = {
		"recovery_profile_name",
		"channel_name",
		"uuid",
		"direction",
		NULL
	};
	int i;

	if (zstr(name)) {
		return SWITCH_FALSE;
	}

	for (i = 0; critical[i]; i++) {
		if (!strcmp(name, critical[i])) {
			return SWITCH_TRUE;
		}
	}

	return SWITCH_FALSE;
}

/* ------------------------------------------------------------------ */
/* Rule / profile / config lifetime                                   */
/* ------------------------------------------------------------------ */

static void ht_rule_free(ht_rule_t *rule)
{
	if (!rule) {
		return;
	}

	ht_template_free(&rule->tpl);
	switch_safe_free(rule->name);
	switch_safe_free(rule->new_name);
	switch_safe_free(rule->regexp);
	switch_safe_free(rule->value_text);
	free(rule);
}

static void ht_rule_list_free(ht_rule_t *rule)
{
	while (rule) {
		ht_rule_t *next = rule->next;
		ht_rule_free(rule);
		rule = next;
	}
}

static void ht_profile_free(ht_profile_rules_t *pr)
{
	if (!pr) {
		return;
	}

	ht_rule_list_free(pr->renames);
	ht_rule_list_free(pr->vars);
	ht_rule_list_free(pr->adds);
	ht_rule_list_free(pr->removes);
	free(pr);
}

static void ht_config_free_inner(ht_config_t *cfg)
{
	ht_profile_rules_t *pr, *next;
	int i;

	if (!cfg) {
		return;
	}

	for (pr = cfg->profiles; pr; pr = next) {
		next = pr->next;
		ht_profile_free(pr);
	}

	for (i = 0; i < cfg->n_queries; i++) {
		switch_safe_free(cfg->queries[i].sql);
	}

	for (i = 0; i < cfg->n_fragments; i++) {
		switch_safe_free(cfg->fragments[i].sql);
	}

	free(cfg);
}

typedef enum {
	HT_PROFILE_NONE = -1,
	HT_PROFILE_RENAMES = 0,
	HT_PROFILE_VARS,
	HT_PROFILE_ADDS,
	HT_PROFILE_REMOVES
} ht_profile_section_t;

static ht_profile_section_t ht_profile_find_name(const ht_profile_rules_t *pr, const char *name)
{
	const ht_rule_t *r;

	for (r = pr->renames; r; r = r->next) {
		if (!strcmp(r->name, name)) {
			return HT_PROFILE_RENAMES;
		}
	}

	for (r = pr->vars; r; r = r->next) {
		if (!strcmp(r->name, name)) {
			return HT_PROFILE_VARS;
		}
	}

	for (r = pr->adds; r; r = r->next) {
		if (!strcmp(r->name, name)) {
			return HT_PROFILE_ADDS;
		}
	}

	for (r = pr->removes; r; r = r->next) {
		if (!strcmp(r->name, name)) {
			return HT_PROFILE_REMOVES;
		}
	}

	return HT_PROFILE_NONE;
}

static const char *ht_rule_kind_name(ht_rule_kind_t kind)
{
	switch (kind) {
	case HT_RULE_ADD:
		return "adds";
	case HT_RULE_REMOVE:
		return "removes";
	case HT_RULE_RENAME:
		return "renames";
	case HT_RULE_SET:
	default:
		return "variables";
	}
}

static const char *ht_profile_section_name(ht_profile_section_t sec)
{
	switch (sec) {
	case HT_PROFILE_RENAMES:
		return "renames";
	case HT_PROFILE_VARS:
		return "variables";
	case HT_PROFILE_ADDS:
		return "adds";
	case HT_PROFILE_REMOVES:
		return "removes";
	case HT_PROFILE_NONE:
	default:
		return "none";
	}
}

static void ht_rule_append(ht_rule_t **head, ht_rule_t *rule)
{
	ht_rule_t *tail;

	if (!*head) {
		*head = rule;
		return;
	}

	for (tail = *head; tail->next; tail = tail->next);
	tail->next = rule;
}

/* ------------------------------------------------------------------ */
/* XML -> rules                                                       */
/* ------------------------------------------------------------------ */

static switch_status_t ht_rule_from_xml(ht_profile_rules_t *pr, ht_rule_kind_t kind,
										switch_xml_t node, ht_config_t *cfg,
										char *err, switch_size_t errlen)
{
	const char *name = switch_xml_attr(node, "name");
	const char *new_name = switch_xml_attr(node, "new-name");
	const char *value = switch_xml_attr(node, "value");
	const char *regexp = switch_xml_attr(node, "regexp");
	const char *increment = switch_xml_attr(node, "increment");
	const char *urlenc = switch_xml_attr(node, "url-encode");
	/*
	 * Spec v2 7.8.6: url-encode defaults to TRUE. recovery.metadata is a
	 * URL-encoded serialization and the core switch_url_decode()s every
	 * variable on restore, so by default a rule writes encode(value) and
	 * compares against decode(stored). An explicit url-encode="false"
	 * stores the plain value (only safe when it contains no '%').
	 */
	switch_bool_t url_encode = (urlenc && !switch_true(urlenc)) ? SWITCH_FALSE : SWITCH_TRUE;
	char *expanded = NULL;
	ht_rule_t *rule = NULL;
	char tpl_err[256];

	if (zstr(name)) {
		ht_conf_set_err(err, errlen, "profile '%s/%s': rule without a name",
						pr->name, pr->direction);
		return SWITCH_STATUS_FALSE;
	}

	if (ht_config_name_forbidden(name)) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
						  "handoff_takeover: %s: profile '%s/%s': variable '%s' is protected, rule skipped\n",
						  HT_CONF_NAME, pr->name, pr->direction, name);
		cfg->n_skipped++;
		return SWITCH_STATUS_SUCCESS;
	}

	if (kind == HT_RULE_RENAME && !zstr(new_name) && ht_config_name_forbidden(new_name)) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
						  "handoff_takeover: %s: profile '%s/%s': rename target '%s' is protected, rule skipped\n",
						  HT_CONF_NAME, pr->name, pr->direction, new_name);
		cfg->n_skipped++;
		return SWITCH_STATUS_SUCCESS;
	}

	if (ht_config_name_recovery_critical(name)) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_NOTICE,
						  "handoff_takeover: %s: profile '%s/%s': '%s' is recovery-critical, verify the rule\n",
						  HT_CONF_NAME, pr->name, pr->direction, name);
	}

	/*
	 * Spec v2 7.8.7: rules are executed in document order. A name may carry
	 * several rules (dispatch by regexp / fallback chains); a name match is
	 * NEVER a reason to skip. Report it to the console only.
	 */
	{
		ht_profile_section_t seen = ht_profile_find_name(pr, name);

		if (seen != HT_PROFILE_NONE) {
			switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_INFO,
							  "handoff_takeover: %s: profile '%s/%s': additional rule for '%s' "
							  "(section=%s, already in %s); executed in document order\n",
							  HT_CONF_NAME, pr->name, pr->direction, name,
							  ht_rule_kind_name(kind), ht_profile_section_name(seen));
		}
	}

	if (kind == HT_RULE_REMOVE) {
		if (regexp && zstr(value)) {
			ht_conf_set_err(err, errlen,
							"profile '%s/%s': <remove name=\"%s\"> has regexp but no value",
							pr->name, pr->direction, name);
			return SWITCH_STATUS_FALSE;
		}
	} else if (kind == HT_RULE_RENAME) {
		/* <rename> requires the target name; value is optional (pure move). */
		if (zstr(new_name)) {
			ht_conf_set_err(err, errlen,
							"profile '%s/%s': <rename name=\"%s\"> requires new-name",
							pr->name, pr->direction, name);
			return SWITCH_STATUS_FALSE;
		}
	} else if (zstr(value)) {
		ht_conf_set_err(err, errlen, "profile '%s/%s': <%s name=\"%s\"> requires value",
						pr->name, pr->direction,
						kind == HT_RULE_ADD ? "add" : "variable", name);
		return SWITCH_STATUS_FALSE;
	}

	if (!zstr(increment)) {
		if (kind == HT_RULE_REMOVE) {
			switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
							  "handoff_takeover: %s: profile '%s/%s': increment is ignored on <remove name=\"%s\">\n",
							  HT_CONF_NAME, pr->name, pr->direction, name);
		} else if (!ht_conf_increment_ok(increment)) {
			ht_conf_set_err(err, errlen,
							"profile '%s/%s': <%s name=\"%s\">: increment must be +N or -N",
							pr->name, pr->direction,
							kind == HT_RULE_ADD ? "add" : (kind == HT_RULE_RENAME ? "rename" : "variable"),
							name);
			return SWITCH_STATUS_FALSE;
		}
	}

	if (regexp && !ht_conf_regexp_ok(regexp, err, errlen)) {
		char tmp[256];

		switch_snprintf(tmp, sizeof(tmp), "profile '%s/%s': <%s name=\"%s\">: %s",
						pr->name, pr->direction,
						kind == HT_RULE_REMOVE ? "remove" :
						(kind == HT_RULE_ADD ? "add" : (kind == HT_RULE_RENAME ? "rename" : "variable")),
						name, err);
		ht_conf_set_err(err, errlen, "%s", tmp);
		return SWITCH_STATUS_FALSE;
	}

	if (!zstr(value)) {
		/*
		 * Spec v2 7.8.6: the configured value is ALWAYS plain -- the
		 * operator does not URL-encode it, and we must not decode it here.
		 * url-encode only controls how the value is stored in / read from
		 * recovery.metadata (encode on write, decode on read).
		 */
		if (!url_encode && ht_conf_value_has_reserved(value)) {
			switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
							  "handoff_takeover: %s: profile '%s/%s': value of '%s' "
							  "contains '%%' but url-encode=\"false\"; the core will "
							  "URL-decode it on recovery and may corrupt the value\n",
							  HT_CONF_NAME, pr->name, pr->direction, name);
		}

		if (ht_conf_expand_globals(value, &expanded) != SWITCH_STATUS_SUCCESS || !expanded) {
			ht_conf_set_err(err, errlen, "memory allocation failure");
			return SWITCH_STATUS_MEMERR;
		}
	}

	rule = calloc(1, sizeof(*rule));

	if (!rule) {
		switch_safe_free(expanded);
		ht_conf_set_err(err, errlen, "memory allocation failure");
		return SWITCH_STATUS_MEMERR;
	}

	rule->kind = kind;
	rule->url_encode = url_encode;
	if (kind != HT_RULE_REMOVE && !zstr(increment)) {
		rule->has_increment = SWITCH_TRUE;
		rule->increment = strtoll(increment, NULL, 10);
	}
	rule->name = ht_conf_strdup(name);
	rule->new_name = (kind == HT_RULE_RENAME) ? ht_conf_strdup(new_name) : NULL;
	rule->regexp = zstr(regexp) ? NULL : ht_conf_strdup(regexp);
	/*
	 * ALWAYS is "no value attribute at all" (spec v2 7.8.5). value="" is a
	 * valid CMP rule: it removes the variable only when its plain value is
	 * empty.
	 */
	rule->remove_always = (kind == HT_RULE_REMOVE && !rule->regexp && value == NULL)
		? SWITCH_TRUE : SWITCH_FALSE;

	if (!rule->name || (kind == HT_RULE_RENAME && !rule->new_name) || (regexp && !rule->regexp)) {
		ht_rule_free(rule);
		switch_safe_free(expanded);
		ht_conf_set_err(err, errlen, "memory allocation failure");
		return SWITCH_STATUS_MEMERR;
	}

	if (expanded) {
		if (ht_template_parse(expanded, &rule->tpl, tpl_err, sizeof(tpl_err)) != SWITCH_STATUS_SUCCESS) {
			ht_conf_set_err(err, errlen, "profile '%s/%s': <%s name=\"%s\">: %s",
							pr->name, pr->direction,
							kind == HT_RULE_REMOVE ? "remove" :
							(kind == HT_RULE_ADD ? "add" : (kind == HT_RULE_RENAME ? "rename" : "variable")),
							name, tpl_err);
			ht_rule_free(rule);
			switch_safe_free(expanded);
			return SWITCH_STATUS_FALSE;
		}

		/* keep the expanded source for the DEBUG log (spec v2 7.8.8) */
		rule->value_text = expanded;
		expanded = NULL;
	}

	switch (kind) {
	case HT_RULE_RENAME:
		ht_rule_append(&pr->renames, rule);
		cfg->n_renames++;
		break;
	case HT_RULE_ADD:
		ht_rule_append(&pr->adds, rule);
		cfg->n_adds++;
		break;
	case HT_RULE_REMOVE:
		ht_rule_append(&pr->removes, rule);
		cfg->n_removes++;
		break;
	case HT_RULE_SET:
	default:
		ht_rule_append(&pr->vars, rule);
		cfg->n_vars++;
		break;
	}

	switch_safe_free(expanded);

	return SWITCH_STATUS_SUCCESS;
}

/*
 * restore-point="disable|clone-of|re-bridge|clone-of,re-bridge"
 * (mod_handoff_takeover__restore_point.md). The tokens are independent:
 *   clone-of  -> clone the first callflow;
 *   re-bridge -> drop origination/originatee in the first callflow.
 * Unknown tokens are ignored with a WARNING; "disable" (or a missing
 * attribute) turns both flags off. The attribute is mandatory, so its
 * absence is reported once per profile at load.
 */
static void ht_conf_parse_restore_point(const char *value, ht_profile_rules_t *pr,
										const char *name, const char *direction)
{
	char *buf;
	char *argv[8];
	unsigned int n, i;
	switch_bool_t disable = SWITCH_FALSE, other = SWITCH_FALSE;

	pr->clone_of = SWITCH_FALSE;
	pr->re_bridge = SWITCH_FALSE;

	if (!value) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
						  "handoff_takeover: %s: profile '%s/%s': restore-point is "
						  "mandatory (disable|clone-of|re-bridge); the restore-point "
						  "step is off\n", HT_CONF_NAME, name, direction);
		return;
	}

	if (!(buf = ht_conf_strdup(value))) {
		return;
	}

	n = switch_separate_string(buf, ',', argv, 8);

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

		if (!*p) {
			continue;
		}

		if (!strcasecmp(p, "clone-of")) {
			pr->clone_of = SWITCH_TRUE;
			other = SWITCH_TRUE;
		} else if (!strcasecmp(p, "re-bridge")) {
			pr->re_bridge = SWITCH_TRUE;
			other = SWITCH_TRUE;
		} else if (!strcasecmp(p, "disable")) {
			disable = SWITCH_TRUE;
		} else {
			switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
							  "handoff_takeover: %s: profile '%s/%s': unknown "
							  "restore-point token '%s', ignored\n",
							  HT_CONF_NAME, name, direction, p);
		}
	}

	if (disable) {
		pr->clone_of = SWITCH_FALSE;
		pr->re_bridge = SWITCH_FALSE;

		if (other) {
			switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
							  "handoff_takeover: %s: profile '%s/%s': restore-point "
							  "'disable' has priority, the restore-point step is off\n",
							  HT_CONF_NAME, name, direction);
		}
	}

	free(buf);
}

static switch_status_t ht_profile_from_xml(ht_config_t *cfg, switch_xml_t node,
										   char *err, switch_size_t errlen)
{
	const char *name = switch_xml_attr(node, "name");
	const char *direction = switch_xml_attr(node, "direction");
	ht_profile_rules_t *pr, *tail;
	switch_xml_t section, x;

	if (zstr(name)) {
		ht_conf_set_err(err, errlen, "<profile> without a name");
		return SWITCH_STATUS_FALSE;
	}

	if (zstr(direction) ||
		(strcmp(direction, "inbound") && strcmp(direction, "outbound"))) {
		ht_conf_set_err(err, errlen, "<profile name=\"%s\">: direction must be inbound or outbound",
						name);
		return SWITCH_STATUS_FALSE;
	}

	if (strlen(name) >= HT_PROFILE_LEN) {
		ht_conf_set_err(err, errlen, "<profile name=\"%s\">: name too long", name);
		return SWITCH_STATUS_FALSE;
	}

	for (pr = cfg->profiles; pr; pr = pr->next) {
		if (!strcmp(pr->name, name) && !strcmp(pr->direction, direction)) {
			ht_conf_set_err(err, errlen, "duplicate <profile name=\"%s\" direction=\"%s\">",
							name, direction);
			return SWITCH_STATUS_FALSE;
		}
	}

	pr = calloc(1, sizeof(*pr));

	if (!pr) {
		ht_conf_set_err(err, errlen, "memory allocation failure");
		return SWITCH_STATUS_MEMERR;
	}

	switch_copy_string(pr->name, name, sizeof(pr->name));
	switch_copy_string(pr->direction, direction, sizeof(pr->direction));
	/*
	 * allow-record-route="true|false" (spec v2 7.6): by default a row with
	 * sip_invite_record_route is rejected, because the recovered INVITE
	 * would follow a route set pointing at the source node. With a live
	 * proxy in the path (route set points at the proxy, not at the FS node)
	 * the operator can allow the migration explicitly.
	 */
	pr->allow_record_route = switch_true(switch_xml_attr(node, "allow-record-route"))
		? SWITCH_TRUE : SWITCH_FALSE;

	ht_conf_parse_restore_point(switch_xml_attr(node, "restore-point"), pr, name, direction);

	if (!cfg->profiles) {
		cfg->profiles = pr;
	} else {
		for (tail = cfg->profiles; tail->next; tail = tail->next);
		tail->next = pr;
	}

	cfg->n_profiles++;

	if ((section = switch_xml_child(node, "renames"))) {
		for (x = switch_xml_child(section, "rename"); x; x = x->next) {
			if (ht_rule_from_xml(pr, HT_RULE_RENAME, x, cfg, err, errlen) != SWITCH_STATUS_SUCCESS) {
				return SWITCH_STATUS_FALSE;
			}
		}
	}

	if ((section = switch_xml_child(node, "variables"))) {
		for (x = switch_xml_child(section, "variable"); x; x = x->next) {
			if (ht_rule_from_xml(pr, HT_RULE_SET, x, cfg, err, errlen) != SWITCH_STATUS_SUCCESS) {
				return SWITCH_STATUS_FALSE;
			}
		}
	}

	if ((section = switch_xml_child(node, "adds"))) {
		for (x = switch_xml_child(section, "add"); x; x = x->next) {
			if (ht_rule_from_xml(pr, HT_RULE_ADD, x, cfg, err, errlen) != SWITCH_STATUS_SUCCESS) {
				return SWITCH_STATUS_FALSE;
			}
		}
	}

	if ((section = switch_xml_child(node, "removes"))) {
		for (x = switch_xml_child(section, "remove"); x; x = x->next) {
			if (ht_rule_from_xml(pr, HT_RULE_REMOVE, x, cfg, err, errlen) != SWITCH_STATUS_SUCCESS) {
				return SWITCH_STATUS_FALSE;
			}
		}
	}

	return SWITCH_STATUS_SUCCESS;
}

/* ------------------------------------------------------------------ */
/* Standalone <profile> for `handoff_takeover test` (spec v2 8.12)    */
/* ------------------------------------------------------------------ */

void ht_profile_rules_free(ht_profile_rules_t *pr)
{
	ht_profile_free(pr);
}

switch_status_t ht_config_parse_profile(switch_xml_t node, ht_profile_rules_t **out,
										char *err, switch_size_t errlen)
{
	ht_config_t tmp;
	switch_status_t st;

	if (!out) {
		ht_conf_set_err(err, errlen, "internal: no output");
		return SWITCH_STATUS_FALSE;
	}

	*out = NULL;

	if (!node) {
		ht_conf_set_err(err, errlen, "no <profile> element");
		return SWITCH_STATUS_FALSE;
	}

	/*
	 * The counters in ht_config_t are only used by the load summary; a stack
	 * instance keeps the parser unchanged and leaves the live config alone.
	 */
	memset(&tmp, 0, sizeof(tmp));

	st = ht_profile_from_xml(&tmp, node, err, errlen);

	if (st != SWITCH_STATUS_SUCCESS) {
		ht_profile_free(tmp.profiles);
		return st;
	}

	*out = tmp.profiles;
	tmp.profiles = NULL;

	return SWITCH_STATUS_SUCCESS;
}

/* ------------------------------------------------------------------ */
/* <queries> (spec v2 13.5)                                           */
/* ------------------------------------------------------------------ */

static char *ht_conf_trim(char *s)
{
	char *end;

	while (*s == ' ' || *s == '\t' || *s == '\r' || *s == '\n') {
		s++;
	}

	end = s + strlen(s);

	while (end > s && (end[-1] == ' ' || end[-1] == '\t' ||
					   end[-1] == '\r' || end[-1] == '\n' || end[-1] == ';')) {
		*--end = '\0';
	}

	return s;
}

static switch_status_t ht_conf_sql_dup(const char *text, char **out, const char *what,
									   char *err, switch_size_t errlen)
{
	char *dup, *trimmed;

	if (zstr(text)) {
		ht_conf_set_err(err, errlen, "%s: empty SQL", what);
		return SWITCH_STATUS_FALSE;
	}

	if (strlen(text) > HT_SQL_MAX_FRAGMENT) {
		ht_conf_set_err(err, errlen, "%s: SQL is longer than %d bytes",
						what, HT_SQL_MAX_FRAGMENT);
		return SWITCH_STATUS_FALSE;
	}

	if (!(dup = ht_conf_strdup(text))) {
		ht_conf_set_err(err, errlen, "memory allocation failure");
		return SWITCH_STATUS_MEMERR;
	}

	trimmed = ht_conf_trim(dup);

	if (trimmed != dup) {
		memmove(dup, trimmed, strlen(trimmed) + 1);
	}

	/*
	 * A single statement per template: a stray ';' would silently truncate
	 * the statement on some backends (spec v2 13.5).
	 */
	if (strchr(dup, ';')) {
		ht_conf_set_err(err, errlen, "%s: ';' is not allowed inside a query or fragment", what);
		switch_safe_free(dup);
		return SWITCH_STATUS_FALSE;
	}

	*out = dup;

	return SWITCH_STATUS_SUCCESS;
}

/*
 * Expands ${fragment-name} references. Fragments are expanded in declaration
 * order and their bodies are NOT re-scanned (single level), so a fragment
 * cannot reference another fragment.
 */
static switch_status_t ht_conf_expand_fragments(ht_config_t *cfg, char **sqlp,
												char *err, switch_size_t errlen)
{
	char *cur = *sqlp;
	int i;

	for (i = 0; i < cfg->n_fragments; i++) {
		char key[HT_SQL_ID_LEN + 4];
		const char *keys[1];
		const char *vals[1];
		char *next;

		switch_snprintf(key, sizeof(key), "${%s}", cfg->fragments[i].name);

		if (!strstr(cur, key)) {
			continue;
		}

		keys[0] = key;
		vals[0] = cfg->fragments[i].sql;
		next = ht_sql_replace(cur, keys, vals, 1);

		if (!next) {
			ht_conf_set_err(err, errlen,
							"fragment '${%s}': expansion failed (length limit or memory)",
							cfg->fragments[i].name);
			return SWITCH_STATUS_FALSE;
		}

		switch_safe_free(cur);
		cur = next;
	}

	*sqlp = cur;

	return SWITCH_STATUS_SUCCESS;
}

static switch_status_t ht_fragment_from_xml(ht_config_t *cfg, switch_xml_t node,
											char *err, switch_size_t errlen)
{
	const char *name = switch_xml_attr(node, "name");
	switch_xml_t sql = switch_xml_child(node, "sql");
	char what[128];
	char *dup = NULL;
	int i;

	if (zstr(name)) {
		ht_conf_set_err(err, errlen, "<fragment> without a name");
		return SWITCH_STATUS_FALSE;
	}

	if (strlen(name) >= HT_SQL_ID_LEN) {
		ht_conf_set_err(err, errlen, "<fragment name=\"%s\">: name too long", name);
		return SWITCH_STATUS_FALSE;
	}

	if (cfg->n_fragments >= HT_SQL_MAX_FRAGMENTS) {
		ht_conf_set_err(err, errlen, "<fragments>: more than %d entries", HT_SQL_MAX_FRAGMENTS);
		return SWITCH_STATUS_FALSE;
	}

	for (i = 0; i < cfg->n_fragments; i++) {
		if (!strcmp(cfg->fragments[i].name, name)) {
			ht_conf_set_err(err, errlen, "duplicate <fragment name=\"%s\">", name);
			return SWITCH_STATUS_FALSE;
		}
	}

	if (!sql) {
		ht_conf_set_err(err, errlen, "<fragment name=\"%s\"> requires <sql>", name);
		return SWITCH_STATUS_FALSE;
	}

	switch_snprintf(what, sizeof(what), "<fragment name=\"%s\">", name);

	if (ht_conf_sql_dup(sql->txt, &dup, what, err, errlen) != SWITCH_STATUS_SUCCESS) {
		return SWITCH_STATUS_FALSE;
	}

	switch_copy_string(cfg->fragments[cfg->n_fragments].name, name, HT_SQL_ID_LEN);
	cfg->fragments[cfg->n_fragments].sql = dup;
	cfg->n_fragments++;

	return SWITCH_STATUS_SUCCESS;
}

static switch_status_t ht_query_from_xml(ht_config_t *cfg, switch_xml_t node,
										 char *err, switch_size_t errlen)
{
	const char *id = switch_xml_attr(node, "id");
	switch_xml_t sql = switch_xml_child(node, "sql");
	char what[128];
	char *dup = NULL;

	if (zstr(id)) {
		ht_conf_set_err(err, errlen, "<query> without an id");
		return SWITCH_STATUS_FALSE;
	}

	if (strlen(id) >= HT_SQL_ID_LEN) {
		ht_conf_set_err(err, errlen, "<query id=\"%s\">: id too long", id);
		return SWITCH_STATUS_FALSE;
	}

	if (cfg->n_queries >= HT_SQL_MAX_QUERIES) {
		ht_conf_set_err(err, errlen, "<queries>: more than %d entries", HT_SQL_MAX_QUERIES);
		return SWITCH_STATUS_FALSE;
	}

	if (ht_config_query(cfg, id)) {
		ht_conf_set_err(err, errlen, "duplicate <query id=\"%s\">", id);
		return SWITCH_STATUS_FALSE;
	}

	if (!sql) {
		ht_conf_set_err(err, errlen, "<query id=\"%s\"> requires <sql>", id);
		return SWITCH_STATUS_FALSE;
	}

	switch_snprintf(what, sizeof(what), "<query id=\"%s\">", id);

	if (ht_conf_sql_dup(sql->txt, &dup, what, err, errlen) != SWITCH_STATUS_SUCCESS) {
		return SWITCH_STATUS_FALSE;
	}

	if (ht_conf_expand_fragments(cfg, &dup, err, errlen) != SWITCH_STATUS_SUCCESS) {
		switch_safe_free(dup);
		return SWITCH_STATUS_FALSE;
	}

	switch_copy_string(cfg->queries[cfg->n_queries].id, id, HT_SQL_ID_LEN);
	cfg->queries[cfg->n_queries].sql = dup;
	cfg->n_queries++;

	return SWITCH_STATUS_SUCCESS;
}

static switch_status_t ht_queries_validate(ht_config_t *cfg, char *err, switch_size_t errlen)
{
	static const char *const required[] = {
		"source_by_uuid", "pairs_uuid", "pairs_uuid_profile",
		"pairs_limit", "update_base", "update_tail", NULL
	};
	static const char *const scoped[] = {
		"source_by_uuid", "pairs_uuid", "pairs_uuid_profile",
		"pairs_limit", "update_base", NULL
	};
	int i;

	for (i = 0; required[i]; i++) {
		if (!ht_config_query(cfg, required[i])) {
			ht_conf_set_err(err, errlen,
							"<queries>: required <query id=\"%s\"> is missing", required[i]);
			return SWITCH_STATUS_FALSE;
		}
	}

	/*
	 * technology and runtime_uuid are the two filters that keep the module
	 * inside its own rows (spec v2 13.4). Their absence is a configuration
	 * error, not a warning: without them a takeover would touch foreign
	 * rows or already-restored sessions.
	 */
	for (i = 0; scoped[i]; i++) {
		const ht_sql_query_t *q = ht_config_query(cfg, scoped[i]);

		if (!strstr(q->sql, "${technology}")) {
			ht_conf_set_err(err, errlen,
							"<query id=\"%s\"> must use ${technology}", scoped[i]);
			return SWITCH_STATUS_FALSE;
		}

		if (!strstr(q->sql, "${runtime_uuid}")) {
			ht_conf_set_err(err, errlen,
							"<query id=\"%s\"> must use ${runtime_uuid}", scoped[i]);
			return SWITCH_STATUS_FALSE;
		}
	}

	if (!strstr(ht_config_query(cfg, "update_tail")->sql, "${list}")) {
		ht_conf_set_err(err, errlen, "<query id=\"update_tail\"> must use ${list}");
		return SWITCH_STATUS_FALSE;
	}

	return SWITCH_STATUS_SUCCESS;
}

static switch_status_t ht_queries_from_xml(ht_config_t *cfg, switch_xml_t node,
										   char *err, switch_size_t errlen)
{
	const char *mode = switch_xml_attr(node, "mode");
	switch_xml_t frags, x;

	switch_copy_string(cfg->sql_mode, zstr(mode) ? "select-then-update" : mode,
					   sizeof(cfg->sql_mode));

	if (strcmp(cfg->sql_mode, "select-then-update") &&
		strcmp(cfg->sql_mode, "single-statement")) {
		ht_conf_set_err(err, errlen,
						"<queries mode=\"%s\">: expected select-then-update or single-statement",
						cfg->sql_mode);
		return SWITCH_STATUS_FALSE;
	}

	if (!strcmp(cfg->sql_mode, "single-statement")) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
						  "handoff_takeover: %s: mode=\"single-statement\" "
						  "is not verified on the stand yet\n", HT_CONF_NAME);
	}

	if ((frags = switch_xml_child(node, "fragments"))) {
		for (x = switch_xml_child(frags, "fragment"); x; x = x->next) {
			if (ht_fragment_from_xml(cfg, x, err, errlen) != SWITCH_STATUS_SUCCESS) {
				return SWITCH_STATUS_FALSE;
			}
		}
	}

	for (x = switch_xml_child(node, "query"); x; x = x->next) {
		if (ht_query_from_xml(cfg, x, err, errlen) != SWITCH_STATUS_SUCCESS) {
			return SWITCH_STATUS_FALSE;
		}
	}

	return ht_queries_validate(cfg, err, errlen);
}

/*
 * <settings><ports policy="check|remap|skip" probe="true|false"/></settings>
 * (spec v2 7.4.3, 13.2). Absent section keeps the defaults: check + probe.
 */
static void ht_ports_settings_from_xml(ht_config_t *cfg, switch_xml_t root)
{
	switch_xml_t settings, ports;
	const char *policy, *probe;

	if (!(settings = switch_xml_child(root, "settings"))) {
		return;
	}

	if (!(ports = switch_xml_child(settings, "ports"))) {
		return;
	}

	policy = switch_xml_attr(ports, "policy");

	if (!zstr(policy)) {
		if (strcasecmp(policy, "check") && strcasecmp(policy, "remap") &&
			strcasecmp(policy, "skip")) {
			switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
							  "handoff_takeover: <ports policy=\"%s\">: expected "
							  "check|remap|skip, keeping check\n", policy);
		} else {
			switch_copy_string(cfg->ports_policy, policy, sizeof(cfg->ports_policy));
		}
	}

	probe = switch_xml_attr(ports, "probe");

	if (!zstr(probe)) {
		cfg->ports_probe = switch_true(probe) ? SWITCH_TRUE : SWITCH_FALSE;
	}
}

/*
	* <settings><esl user="" password="ClueCon" port="8021"
	*                timeout-ms="3000"/></settings> (spec v2 13.2).
	* The host is not configured here: it comes from recovery.source_local_ip.
	*/
static void ht_esl_settings_from_xml(ht_config_t *cfg, switch_xml_t root)
{
	switch_xml_t settings, esl;
	const char *v;

	if (!(settings = switch_xml_child(root, "settings"))) {
		return;
	}

	if (!(esl = switch_xml_child(settings, "esl"))) {
		return;
	}

	if ((v = switch_xml_attr(esl, "user")) != NULL) {
		switch_copy_string(cfg->esl_user, v, sizeof(cfg->esl_user));
	}

	if ((v = switch_xml_attr(esl, "password")) != NULL && !zstr(v)) {
		switch_copy_string(cfg->esl_password, v, sizeof(cfg->esl_password));
	}

	if ((v = switch_xml_attr(esl, "port")) != NULL && !zstr(v)) {
		int port = atoi(v);

		if (port > 0 && port <= 65535) {
			cfg->esl_port = (switch_port_t) port;
		} else {
			switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
							  "handoff_takeover: <esl port=\"%s\">: expected 1..65535, "
							  "keeping %d\n", v, (int) cfg->esl_port);
		}
	}

	if ((v = switch_xml_attr(esl, "timeout-ms")) != NULL && !zstr(v)) {
		int timeout = atoi(v);

		if (timeout > 0) {
			cfg->esl_timeout_ms = timeout;
		} else {
			switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
							  "handoff_takeover: <esl timeout-ms=\"%s\">: expected > 0, "
							  "keeping %d\n", v, cfg->esl_timeout_ms);
		}
	}

	/*
	 * ack-timeout-ms="100..3000": DEADLINE for sessions_purge_done per
	 * attempt. It is not a sleep: the wait ends as soon as the ack arrives;
	 * this is only the cap when the source module does not answer. Default
	 * 1000.
	 */
	if ((v = switch_xml_attr(esl, "ack-timeout-ms")) != NULL && !zstr(v)) {
		int ack_timeout = atoi(v);

		if (ack_timeout >= HT_ESL_ACK_TIMEOUT_MIN && ack_timeout <= HT_ESL_ACK_TIMEOUT_MAX) {
			cfg->esl_ack_timeout_ms = ack_timeout;
		} else {
			switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
							  "handoff_takeover: <esl ack-timeout-ms=\"%s\">: expected %d..%d, "
							  "keeping %d\n", v, HT_ESL_ACK_TIMEOUT_MIN,
							  HT_ESL_ACK_TIMEOUT_MAX, cfg->esl_ack_timeout_ms);
		}
	}

	/*
	 * retry="0..5": how many times the CONNECT is repeated when the ESL
	 * connection cannot be established (transient network/host failure).
	 * retry-interval-ms="100..5000": pause between connect retries, ms.
	 * Defaults: 0 and 1000.
	 */
	if ((v = switch_xml_attr(esl, "retry")) != NULL && !zstr(v)) {
		int retry = atoi(v);

		if (retry >= 0 && retry <= HT_ESL_RETRY_MAX) {
			cfg->esl_retry = retry;
		} else {
			switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
							  "handoff_takeover: <esl retry=\"%s\">: expected 0..%d, "
							  "keeping %d\n", v, HT_ESL_RETRY_MAX, cfg->esl_retry);
		}
	}

	if ((v = switch_xml_attr(esl, "retry-interval-ms")) != NULL && !zstr(v)) {
		int interval = atoi(v);

		if (interval >= HT_ESL_RETRY_INTERVAL_MIN && interval <= HT_ESL_RETRY_INTERVAL_MAX) {
			cfg->esl_retry_interval_ms = interval;
		} else {
			switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
							  "handoff_takeover: <esl retry-interval-ms=\"%s\">: expected %d..%d, "
							  "keeping %d\n", v, HT_ESL_RETRY_INTERVAL_MIN,
							  HT_ESL_RETRY_INTERVAL_MAX, cfg->esl_retry_interval_ms);
		}
	}

	/*
	 * ack-lists="true|false" (default true): include the (potentially large,
	 * up to ~37 KiB) uuids_cleaned/uuids_failed lists in
	 * sessions_purge_done. When false, the ack carries only the numeric
	 * cleaned=<n>/failed=<n> counters, which keeps the event small.
	 */
	if ((v = switch_xml_attr(esl, "ack-lists")) != NULL && !zstr(v)) {
		cfg->esl_ack_lists = switch_true(v) ? SWITCH_TRUE : SWITCH_FALSE;
	}
}

static switch_status_t ht_config_build(ht_config_t *cfg)
{
	switch_xml_t xml, profiles, queries, x;
	struct stat st;

	memset(cfg, 0, sizeof(*cfg));
	ht_conf_path(cfg->path, sizeof(cfg->path));

	/* defaults before the optional <settings> section is applied */
	switch_copy_string(cfg->ports_policy, "check", sizeof(cfg->ports_policy));
	cfg->ports_probe = SWITCH_TRUE;
	switch_copy_string(cfg->esl_password, "ClueCon", sizeof(cfg->esl_password));
	cfg->esl_port = 8021;
	cfg->esl_timeout_ms = 3000;
	cfg->esl_retry = 0;
	cfg->esl_retry_interval_ms = HT_ESL_RETRY_INTERVAL_DEF;
	cfg->esl_ack_timeout_ms = HT_ESL_ACK_TIMEOUT_DEF;
	cfg->esl_ack_lists = SWITCH_TRUE;

	if (stat(cfg->path, &st) == 0 && st.st_size > HT_SQL_MAX_FILE) {
		switch_snprintf(cfg->error, sizeof(cfg->error),
						"%s is larger than %d bytes", cfg->path, HT_SQL_MAX_FILE);
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR,
						  "handoff_takeover: %s\n", cfg->error);
		return SWITCH_STATUS_FALSE;
	}

	if (!(xml = switch_xml_parse_file(cfg->path))) {
		switch_snprintf(cfg->error, sizeof(cfg->error), "cannot read %s", cfg->path);
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
						  "handoff_takeover: %s\n", cfg->error);
		return SWITCH_STATUS_FALSE;
	}

	if (!zstr(switch_xml_error(xml))) {
		switch_snprintf(cfg->error, sizeof(cfg->error), "invalid XML in %s: %s",
						cfg->path, switch_xml_error(xml));
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR,
						  "handoff_takeover: %s\n", cfg->error);
		switch_xml_free(xml);
		return SWITCH_STATUS_FALSE;
	}

	if (zstr(xml->name) || strcmp(xml->name, "configuration")) {
		switch_snprintf(cfg->error, sizeof(cfg->error),
						"%s: root element is <%s>, expected <configuration>",
						cfg->path, xml->name ? xml->name : "?");
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR,
						  "handoff_takeover: %s\n", cfg->error);
		switch_xml_free(xml);
		return SWITCH_STATUS_FALSE;
	}

	if (stat(cfg->path, &st) == 0) {
		cfg->mtime = (long) st.st_mtime;
		cfg->size = (long) st.st_size;
	}

	ht_ports_settings_from_xml(cfg, xml);
	ht_esl_settings_from_xml(cfg, xml);

	if ((profiles = switch_xml_child(xml, "profiles"))) {
		for (x = switch_xml_child(profiles, "profile"); x; x = x->next) {
			char err[256];

			err[0] = '\0';

			if (ht_profile_from_xml(cfg, x, err, sizeof(err)) != SWITCH_STATUS_SUCCESS) {
				switch_snprintf(cfg->error, sizeof(cfg->error), "%s", err);
				switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR,
								  "handoff_takeover: %s: %s\n", cfg->path, cfg->error);
				switch_xml_free(xml);
				return SWITCH_STATUS_FALSE;
			}
		}
	}

	if ((queries = switch_xml_child(xml, "queries"))) {
		char err[256];

		err[0] = '\0';

		if (ht_queries_from_xml(cfg, queries, err, sizeof(err)) != SWITCH_STATUS_SUCCESS) {
			switch_snprintf(cfg->error, sizeof(cfg->error), "%s", err);
			switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR,
							  "handoff_takeover: %s: %s\n", cfg->path, cfg->error);
			switch_xml_free(xml);
			return SWITCH_STATUS_FALSE;
		}
	} else {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_NOTICE,
						  "handoff_takeover: %s: no <queries> section; "
						  "single-call and quota commands are unavailable\n", HT_CONF_NAME);
	}

	switch_xml_free(xml);

	cfg->loaded = SWITCH_TRUE;

	switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_INFO,
					  "handoff_takeover: configuration loaded from %s "
					  "(profiles=%d renames=%d vars=%d adds=%d removes=%d skipped=%d "
					  "queries=%d fragments=%d mode=%s ports=%s probe=%s "
					  "esl-user=%s esl-port=%d esl-timeout=%dms)\n",
					  cfg->path, cfg->n_profiles, cfg->n_renames, cfg->n_vars, cfg->n_adds,
					  cfg->n_removes, cfg->n_skipped, cfg->n_queries,
					  cfg->n_fragments,
					  zstr(cfg->sql_mode) ? "select-then-update" : cfg->sql_mode,
					  cfg->ports_policy, cfg->ports_probe ? "on" : "off",
					  zstr(cfg->esl_user) ? "(none)" : cfg->esl_user,
					  (int) cfg->esl_port, cfg->esl_timeout_ms);

	return SWITCH_STATUS_SUCCESS;
}

/* ------------------------------------------------------------------ */
/* Public API                                                         */
/* ------------------------------------------------------------------ */

switch_status_t ht_config_init(switch_memory_pool_t *pool)
{
	ht_config_t *cfg;

	if (!ht_cfg_mutex) {
		switch_mutex_init(&ht_cfg_mutex, SWITCH_MUTEX_NESTED, pool);
	}

	cfg = calloc(1, sizeof(*cfg));

	if (!cfg) {
		return SWITCH_STATUS_MEMERR;
	}

	if (ht_config_build(cfg) != SWITCH_STATUS_SUCCESS) {
		/* Keep an empty configuration: the builtin media rewrite still works. */
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
						  "handoff_takeover: running without variable rules (%s)\n",
						  cfg->error);
	}

	cfg->generation = 1;

	ht_cfg_current = cfg;

	return SWITCH_STATUS_SUCCESS;
}

void ht_config_destroy(void)
{
	ht_config_t *cfg;

	if (ht_cfg_mutex) {
		switch_mutex_lock(ht_cfg_mutex);
	}

	cfg = ht_cfg_current;
	ht_cfg_current = NULL;

	if (ht_cfg_mutex) {
		switch_mutex_unlock(ht_cfg_mutex);
	}

	ht_config_free_inner(cfg);

	if (ht_cfg_mutex) {
		switch_mutex_destroy(ht_cfg_mutex);
		ht_cfg_mutex = NULL;
	}
}

const ht_config_t *ht_config_lock(void)
{
	if (ht_cfg_mutex) {
		switch_mutex_lock(ht_cfg_mutex);
	}

	return ht_cfg_current;
}

void ht_config_unlock(void)
{
	if (ht_cfg_mutex) {
		switch_mutex_unlock(ht_cfg_mutex);
	}
}

switch_status_t ht_config_reload(char *err, switch_size_t errlen, switch_bool_t *changed)
{
	ht_config_t *fresh, *old;

	if (changed) {
		*changed = SWITCH_FALSE;
	}

	fresh = calloc(1, sizeof(*fresh));

	if (!fresh) {
		ht_conf_set_err(err, errlen, "memory allocation failure");
		return SWITCH_STATUS_FALSE;
	}

	if (ht_config_build(fresh) != SWITCH_STATUS_SUCCESS) {
		ht_conf_set_err(err, errlen, "%s", fresh->error);
		ht_config_free_inner(fresh);
		return SWITCH_STATUS_FALSE;
	}

	ht_config_lock();
	old = ht_cfg_current;

	if (changed) {
		*changed = (!old || old->mtime != fresh->mtime || old->size != fresh->size)
			? SWITCH_TRUE : SWITCH_FALSE;
	}

	fresh->generation = (old ? old->generation : 0) + 1;

	ht_cfg_current = fresh;

	if (old && old->refs == 0) {
		/* no operation is using the old snapshot -- free it now */
		ht_config_unlock();
		ht_config_free_inner(old);
	} else {
		/* refs > 0: ht_config_release() frees it after the last user */
		ht_config_unlock();
	}

	return SWITCH_STATUS_SUCCESS;
}

const ht_config_t *ht_config_acquire(void)
{
	const ht_config_t *cfg = NULL;

	if (ht_cfg_mutex) {
		switch_mutex_lock(ht_cfg_mutex);
	}

	if (ht_cfg_current) {
		ht_cfg_current->refs++;
		cfg = ht_cfg_current;
	}

	if (ht_cfg_mutex) {
		switch_mutex_unlock(ht_cfg_mutex);
	}

	return cfg;
}

void ht_config_release(const ht_config_t *cfg)
{
	ht_config_t *dead = NULL;

	if (!cfg) {
		return;
	}

	if (ht_cfg_mutex) {
		switch_mutex_lock(ht_cfg_mutex);
	}

	((ht_config_t *) cfg)->refs--;

	if (cfg->refs <= 0 && cfg != ht_cfg_current) {
		dead = (ht_config_t *) cfg;
	}

	if (ht_cfg_mutex) {
		switch_mutex_unlock(ht_cfg_mutex);
	}

	if (dead) {
		ht_config_free_inner(dead);
	}
}

const ht_profile_rules_t *ht_config_find(const ht_config_t *cfg,
										 const char *profile, const char *direction)
{
	const ht_profile_rules_t *pr;

	if (!cfg || zstr(profile) || zstr(direction)) {
		return NULL;
	}

	for (pr = cfg->profiles; pr; pr = pr->next) {
		if (!strcmp(pr->name, profile) && !strcmp(pr->direction, direction)) {
			return pr;
		}
	}

	return NULL;
}

const char *ht_config_restore_point_str(const ht_profile_rules_t *pr,
										char *buf, switch_size_t len)
{
	if (!buf || !len) {
		return "";
	}

	if (pr && pr->clone_of && pr->re_bridge) {
		switch_copy_string(buf, "clone-of,re-bridge", len);
	} else if (pr && pr->clone_of) {
		switch_copy_string(buf, "clone-of", len);
	} else if (pr && pr->re_bridge) {
		switch_copy_string(buf, "re-bridge", len);
	} else {
		switch_copy_string(buf, "disable", len);
	}

	return buf;
}

const ht_sql_query_t *ht_config_query(const ht_config_t *cfg, const char *id)
{
	int i;

	if (!cfg || zstr(id)) {
		return NULL;
	}

	for (i = 0; i < cfg->n_queries; i++) {
		if (!strcmp(cfg->queries[i].id, id)) {
			return &cfg->queries[i];
		}
	}

	return NULL;
}

switch_bool_t ht_config_sql_single_statement(const ht_config_t *cfg)
{
	return (cfg && !strcmp(cfg->sql_mode, "single-statement"))
		? SWITCH_TRUE : SWITCH_FALSE;
}
