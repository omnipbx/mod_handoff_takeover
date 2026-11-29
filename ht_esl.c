/*
 * FreeSWITCH Modular Media Switching Software Library / Soft-Switch Application
 * Copyright (C) 2005-2026, Anthony Minessale II <anthm@freeswitch.org>
 *
 * Version: MPL 2.0
 *
 * Contributor(s):
 * Filippov Anatoliy <error.email@mail.ru>
 *
 * ht_esl.c -- minimal ESL transport for cross-node session purge
 *
 * See ht_esl.h for the contract. A short-lived connection per call keeps the
 * non-thread-safe esl_handle_t out of shared state; takeover/purge is a rare
 * operation, so the extra connect is acceptable.
 */

#include <stdlib.h>
#include <string.h>

#include <esl.h>

#include "mod_handoff_takeover.h"
#include "ht_esl.h"

/* Stock mod_event_socket authenticates by password only: "" means no user. */
static const char *ht_esl_user(const ht_esl_cfg_t *cfg)
{
	if (!cfg || zstr(cfg->user)) {
		return NULL;
	}

	return cfg->user;
}

static void ht_esl_fail(ht_esl_result_t *res, const char *fmt, const char *detail)
{
	if (!res) {
		return;
	}

	res->replied = SWITCH_FALSE;
	switch_snprintf(res->error, sizeof(res->error), fmt, switch_str_nil(detail));
}

static switch_status_t ht_esl_open(esl_handle_t *handle, const char *host,
								   const ht_esl_cfg_t *cfg, ht_esl_result_t *res)
{
	if (zstr(host) || !cfg || cfg->port == 0) {
		ht_esl_fail(res, "%s", "no ESL host/port");
		return SWITCH_STATUS_FALSE;
	}

	memset(handle, 0, sizeof(*handle));
	res->connected = SWITCH_FALSE;
	res->replied = SWITCH_FALSE;
	res->reply[0] = '\0';
	res->error[0] = '\0';

	if (esl_connect_timeout(handle, host, (esl_port_t) cfg->port,
							ht_esl_user(cfg), cfg->password,
							(uint32_t) (cfg->timeout_ms > 0 ? cfg->timeout_ms : 3000)) != ESL_SUCCESS) {
		ht_esl_fail(res, "connect %s", handle->err);
		return SWITCH_STATUS_FALSE;
	}

	res->connected = SWITCH_TRUE;

	return SWITCH_STATUS_SUCCESS;
}

switch_status_t ht_esl_api(const char *host, const ht_esl_cfg_t *cfg,
						   const char *cmd, ht_esl_result_t *res)
{
	esl_handle_t handle;
	char *line = NULL;
	switch_status_t status = SWITCH_STATUS_FALSE;

	if (!res) {
		return SWITCH_STATUS_FALSE;
	}

	memset(res, 0, sizeof(*res));

	if (ht_esl_open(&handle, host, cfg, res) != SWITCH_STATUS_SUCCESS) {
		return SWITCH_STATUS_FALSE;
	}

	if (!(line = switch_mprintf("api %s", switch_str_nil(cmd)))) {
		ht_esl_fail(res, "%s", "out of memory");
		esl_disconnect(&handle);
		return SWITCH_STATUS_FALSE;
	}

	if (esl_send_recv_timed(&handle, line, (uint32_t) (cfg->timeout_ms > 0 ? cfg->timeout_ms : 3000)) == ESL_SUCCESS) {
		res->replied = SWITCH_TRUE;
		switch_copy_string(res->reply, switch_str_nil(handle.last_sr_reply), sizeof(res->reply));
		status = SWITCH_STATUS_SUCCESS;
	} else {
		ht_esl_fail(res, "api timeout/error: %s", handle.err);
	}

	switch_safe_free(line);
	esl_disconnect(&handle);

	return status;
}

switch_status_t ht_esl_event(const char *host, const ht_esl_cfg_t *cfg,
							 const char *subclass,
							 const char *const *headers, int n_headers,
							 const char *body, ht_esl_result_t *res)
{
	esl_handle_t handle;
	esl_event_t *event = NULL;
	switch_status_t status = SWITCH_STATUS_FALSE;
	int i;

	if (!res) {
		return SWITCH_STATUS_FALSE;
	}

	memset(res, 0, sizeof(*res));

	if (ht_esl_open(&handle, host, cfg, res) != SWITCH_STATUS_SUCCESS) {
		return SWITCH_STATUS_FALSE;
	}

	if (esl_event_create_subclass(&event, ESL_EVENT_CUSTOM, subclass) != ESL_SUCCESS) {
		ht_esl_fail(res, "%s", "cannot create event");
		esl_disconnect(&handle);
		return SWITCH_STATUS_FALSE;
	}

	for (i = 0; i < n_headers; i++) {
		const char *name = headers[2 * i];
		const char *value = headers[2 * i + 1];

		if (!zstr(name) && value) {
			esl_event_add_header_string(event, ESL_STACK_BOTTOM, name, value);
		}
	}

	if (!zstr(body)) {
		esl_event_add_body(event, "%s", body);
	}

	if (esl_sendevent(&handle, event) == ESL_SUCCESS) {
		res->replied = SWITCH_TRUE;
		switch_copy_string(res->reply, switch_str_nil(handle.last_sr_reply), sizeof(res->reply));
		status = SWITCH_STATUS_SUCCESS;
	} else {
		ht_esl_fail(res, "sendevent failed: %s", handle.err);
	}

	esl_event_destroy(&event);
	esl_disconnect(&handle);

	return status;
}

switch_status_t ht_esl_sessions_purge(const char *host, const ht_esl_cfg_t *cfg,
									  const char *source, const char *target,
									  const char *uuids, ht_esl_result_t *res)
{
	const char *headers[8];
	int n = 0;

	if (zstr(host) || zstr(uuids)) {
		if (res) {
			memset(res, 0, sizeof(*res));
			ht_esl_fail(res, "%s", "no host or uuids");
		}
		return SWITCH_STATUS_FALSE;
	}

	headers[n++] = "target";
	headers[n++] = switch_str_nil(target);
	headers[n++] = "source";
	headers[n++] = switch_str_nil(source);
	headers[n++] = "uuids";
	headers[n++] = uuids;

	return ht_esl_event(host, cfg, "handoff_takeover::sessions_purge",
						headers, n / 2, NULL, res);
}
