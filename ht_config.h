/*
 * FreeSWITCH Modular Media Switching Software Library / Soft-Switch Application
 * Copyright (C) 2005-2026, Anthony Minessale II <anthm@freeswitch.org>
 *
 * Version: MPL 2.0
 *
 * Contributor(s):
 * Filippov Anatoliy <error.email@mail.ru>
 *
 * ht_config.h -- handoff_takeover.conf.xml (spec v2 13)
 *
 * File layout:
 *
 *   <configuration name="handoff_takeover.conf">
 *     <profiles>
 *       <profile name="internal" direction="outbound">
 *         <variables>
 *           <variable name="sofia_profile_url"
 *                     regexp="^sip:mod_sofia@[^:]+:(\d+)$"
 *                     value="sip:mod_sofia@192.168.92.102:$1"
 *                     url-encode="true"/>
 *         </variables>
 *         <adds>
 *           <add name="handoff_source" value="{recovery.hostname}"/>
 *         </adds>
 *         <removes>
 *           <remove name="sip_recover_via"/>
 *           <remove name="sip_full_route"
 *                   regexp="^<sip:([0-9.]+);lr>$"
 *                   value="<sip:$1;lr>"/>
 *         </removes>
 *       </profile>
 *     </profiles>
 *   </configuration>
 *
 * `name` is matched against the recovery.profile_name COLUMN, `direction`
 * against <variables><direction> of recovery.metadata (spec v2 7.8.2).
 *
 * The file is read directly with switch_xml_parse_file() (not
 * switch_xml_open_cfg(), which sees the cached MAIN_XML_ROOT), so `reload`
 * really re-reads the file. $${...} is expanded by the module itself.
 */

#ifndef _HT_CONFIG_H_
#define _HT_CONFIG_H_

#include "mod_handoff_takeover.h"
#include "ht_template.h"

/*
 * <esl retry="0..5" retry-interval-ms="100..5000"
 *      ack-timeout-ms="100..3000"/> (spec v2 13.2)
 *
 * timeout-ms    -- connect only;
 * retry              -- connect retries (transient network/host failure);
 * retry-interval-ms  -- pause between connect retries;
 * ack-timeout-ms-- DEADLINE for sessions_purge_done per attempt: the wait
 *                  ends as soon as the ack arrives, this is only the cap
 *                  when the source module does not answer.
 */
#define HT_ESL_RETRY_MAX            5
#define HT_ESL_RETRY_INTERVAL_MIN   100
#define HT_ESL_RETRY_INTERVAL_MAX   5000
#define HT_ESL_RETRY_INTERVAL_DEF   1000
#define HT_ESL_ACK_TIMEOUT_MIN      100
#define HT_ESL_ACK_TIMEOUT_MAX      3000
#define HT_ESL_ACK_TIMEOUT_DEF      1000

typedef enum {
	HT_RULE_SET = 0,
	HT_RULE_ADD,
	HT_RULE_REMOVE,
	HT_RULE_RENAME
} ht_rule_kind_t;

typedef struct ht_rule {
	ht_rule_kind_t kind;
	char *name;					/* source variable (SET/ADD/REMOVE/RENAME) */
	char *new_name;				/* RENAME target (NULL otherwise) */
	char *regexp;				/* optional rule regexp (NULL when absent) */
	ht_template_t tpl;			/* value template (SET/ADD/RENAME, CMP target for REMOVE) */
	char *value_text;			/* expanded template source, for logs/status */
	switch_bool_t url_encode;	/* metadata value is URL-encoded (default true) */
	switch_bool_t has_increment;/* increment="+N"/"-N" was given (SET/ADD/RENAME) */
	long long increment;		/* signed delta applied to the plain value */
	switch_bool_t remove_always;/* REMOVE without value and regexp */
	struct ht_rule *next;
} ht_rule_t;

typedef struct ht_profile_rules {
	char name[HT_PROFILE_LEN];
	char direction[HT_DIRECTION_LEN];	/* "inbound" / "outbound" */
	/*
	 * <profile ... allow-record-route="true|false"> (spec v2 7.6).
	 * false (default): a row with sip_invite_record_route is rejected;
	 * true: the row is migrated as is (the proxy stays in the path).
	 */
	switch_bool_t allow_record_route;
	/*
	 * <profile ... restore-point="disable|clone-of|re-bridge|clone-of,re-bridge">
	 * (mod_handoff_takeover__restore_point.md). Independent flags:
	 *   clone_of  -- clone the first callflow (the clone always drops
	 *                origination/originatee);
	 *   re_bridge -- drop origination/originatee in the first callflow.
	 * Both false (or "disable", or the attribute absent) -> the restore-point
	 * step is off.
	 */
	switch_bool_t clone_of;
	switch_bool_t re_bridge;
	ht_rule_t *renames;			/* <renames> (runs first, spec v2 7.8.9) */
	ht_rule_t *vars;
	ht_rule_t *adds;
	ht_rule_t *removes;
	struct ht_profile_rules *next;
} ht_profile_rules_t;

/*
 * <queries> (spec v2 13.5). Every <query> is a SQL template with ${param}
 * placeholders; ${fragment-name} references are expanded at load time.
 * `mode` is "select-then-update" (default) or "single-statement".
 */
typedef struct ht_sql_query {
	char id[HT_SQL_ID_LEN];
	char *sql;
} ht_sql_query_t;

typedef struct ht_sql_fragment {
	char name[HT_SQL_ID_LEN];
	char *sql;
} ht_sql_fragment_t;

typedef struct ht_config {
	ht_profile_rules_t *profiles;
	/*
	 * <settings><ports policy="check|remap|skip" probe="true|false"/>
	 * (spec v2 7.4, 13.2). Defaults: check + probe on.
	 */
	char ports_policy[16];
	switch_bool_t ports_probe;
	/*
	 * <settings><esl user="" password="ClueCon" port="8021"
	 *                timeout-ms="3000" retry="0..5"
	 *                retry-interval-ms="100..5000"
	 *                ack-timeout-ms="100..3000"
	 *                ack-lists="true|false"/></settings> (spec v2 13.2).
	 * The ESL host is NOT configured here: it comes from
	 * recovery.source_local_ip of the source node.
	 */
	char esl_user[64];
	char esl_password[64];
	switch_port_t esl_port;
	int esl_timeout_ms;			/* connect only */
	int esl_retry;				/* connect retries, 0..HT_ESL_RETRY_MAX, default 0 */
	int esl_retry_interval_ms;	/* pause between connect retries, default 1000 */
	int esl_ack_timeout_ms;		/* ack deadline per attempt, default 1000 */
	switch_bool_t esl_ack_lists;	/* include uuids_cleaned/uuids_failed in the ack, default TRUE */
	int refs;					/* protected by the configuration mutex */
	int n_profiles;
	int n_renames;
	int n_vars;
	int n_adds;
	int n_removes;
	int n_skipped;
	ht_sql_query_t queries[HT_SQL_MAX_QUERIES];
	int n_queries;
	ht_sql_fragment_t fragments[HT_SQL_MAX_FRAGMENTS];
	int n_fragments;
	char sql_mode[HT_SQL_MODE_LEN];
	long mtime;
	long size;
	uint32_t generation;		/* bumped on every successful swap; 1 at load */
	switch_bool_t loaded;
	switch_bool_t xml_synced;
	char path[1024];
	char error[256];
} ht_config_t;

/* Allocate the mutex and load the initial configuration (best effort). */
switch_status_t ht_config_init(switch_memory_pool_t *pool);
void ht_config_destroy(void);

/*
 * Locked access to the live configuration. The returned pointer stays valid
 * until ht_config_unlock(); reload swaps the pointer under the same mutex.
 */
const ht_config_t *ht_config_lock(void);
void ht_config_unlock(void);

/*
 * Reference-counted access for long operations (spec v2 7.8.9): acquire a
 * snapshot of the live configuration, release it when done. A concurrent
 * `reload` swaps the pointer and frees the old configuration only after the
 * last reference is dropped, so a transfer never sees use-after-free.
 */
const ht_config_t *ht_config_acquire(void);
void ht_config_release(const ht_config_t *cfg);

/*
 * Re-read the file and swap the configuration in.
 * On failure the previous configuration is kept, err[] is filled and
 * SWITCH_STATUS_FALSE is returned. *changed reports mtime/size difference.
 */
switch_status_t ht_config_reload(char *err, switch_size_t errlen, switch_bool_t *changed);

/*
 * Render the effective restore-point tokens of a profile into buf
 * ("clone-of,re-bridge" | "clone-of" | "re-bridge" | "disable").
 * Returns buf (never NULL when buf/len are valid).
 */
const char *ht_config_restore_point_str(const ht_profile_rules_t *pr,
										char *buf, switch_size_t len);

/* Rule block lookup; both arguments are case-sensitive (spec v2 7.8.2). */
const ht_profile_rules_t *ht_config_find(const ht_config_t *cfg,
										 const char *profile, const char *direction);

/*
 * Parse a standalone <profile name="..." direction="...">...</profile>
 * element (the same shape as inside <profiles> of handoff_takeover.conf.xml)
 * into an independent rules block. Used by `handoff_takeover test` so the
 * operator can exercise the real parser without reloading the config.
 * On success the caller owns *out and releases it with
 * ht_profile_rules_free(); on failure err[] is filled.
 */
switch_status_t ht_config_parse_profile(switch_xml_t node, ht_profile_rules_t **out,
										char *err, switch_size_t errlen);
void ht_profile_rules_free(ht_profile_rules_t *pr);

/* <query id="..."> lookup (spec v2 13.5); NULL when not configured. */
const ht_sql_query_t *ht_config_query(const ht_config_t *cfg, const char *id);

/* "select-then-update" when the mode is absent or unknown. */
switch_bool_t ht_config_sql_single_statement(const ht_config_t *cfg);

/* Name policy (spec v2 7.8.7). */
switch_bool_t ht_config_name_forbidden(const char *name);
switch_bool_t ht_config_name_recovery_critical(const char *name);

#endif /* _HT_CONFIG_H_ */
