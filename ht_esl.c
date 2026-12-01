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
	/*
	 * ESL_SOCK_INVALID is -1, not 0. esl_connect_timeout() calls
	 * esl_disconnect() on its failure path, which closes handle->sock only
	 * when it differs from ESL_SOCK_INVALID. A zeroed handle would make it
	 * closesocket(0) and shut down the process stdin, so mark the socket
	 * invalid before any connect attempt.
	 */
	handle->sock = ESL_SOCK_INVALID;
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

/* Deadline for command/reply and for the ack; NOT the connect timeout. */
static int ht_esl_ack_ms(const ht_esl_cfg_t *cfg)
{
	return (cfg && cfg->ack_timeout_ms > 0) ? cfg->ack_timeout_ms : 1000;
}

void ht_esl_result_free(ht_esl_result_t *res)
{
	if (!res) {
		return;
	}

	switch_safe_free(res->uuids_cleaned);
	switch_safe_free(res->uuids_failed);
	res->purged = 0;
	res->failed = 0;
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

	/* Release any lists a previous call left in a reused result. */
	ht_esl_result_free(res);
	memset(res, 0, sizeof(*res));

	if (ht_esl_open(&handle, host, cfg, res) != SWITCH_STATUS_SUCCESS) {
		return SWITCH_STATUS_FALSE;
	}

	if (!(line = switch_mprintf("api %s", switch_str_nil(cmd)))) {
		ht_esl_fail(res, "%s", "out of memory");
		esl_disconnect(&handle);
		return SWITCH_STATUS_FALSE;
	}

	if (esl_send_recv_timed(&handle, line, (uint32_t) ht_esl_ack_ms(cfg)) == ESL_SUCCESS) {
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

/*
 * Send the event and wait for command/reply with a deadline.
 *
 * esl_sendevent() uses esl_send_recv(), which is esl_send_recv_timed(ms = 0):
 * a blocking read with NO timeout. A stalled source would hang the takeover
 * command forever, so the reply wait is bounded here.
 */
static esl_status_t ht_esl_send_event(esl_handle_t *handle, esl_event_t *event,
									  int timeout_ms)
{
	char *txt = NULL;
	char *cmd = NULL;
	size_t len;
	esl_status_t status;

	if (esl_event_serialize(event, &txt, ESL_FALSE) != ESL_SUCCESS) {
		return ESL_FAIL;
	}

	len = strlen(txt) + 32;

	if (!(cmd = malloc(len))) {
		free(txt);
		return ESL_FAIL;
	}

	switch_snprintf(cmd, len, "sendevent %s\n%s", esl_event_name(event->event_id), txt);
	free(txt);

	status = esl_send_recv_timed(handle, cmd, (uint32_t) timeout_ms);
	free(cmd);

	return status;
}

/*
 * Create a remote CUSTOM event with the mandatory schema-version header,
 * mirroring ht_event_create() on the local side (spec v2 11.2).
 */
static esl_status_t ht_esl_event_create(esl_event_t **event, const char *subclass)
{
	esl_status_t status;

	status = esl_event_create_subclass(event, ESL_EVENT_CUSTOM, subclass);
	if (status == ESL_SUCCESS) {
		esl_event_add_header_string(*event, ESL_STACK_BOTTOM,
									"schema-version", HT_EVENT_SCHEMA_VERSION);
	}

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

	/* Release any lists a previous call left in a reused result. */
	ht_esl_result_free(res);
	memset(res, 0, sizeof(*res));

	if (ht_esl_open(&handle, host, cfg, res) != SWITCH_STATUS_SUCCESS) {
		return SWITCH_STATUS_FALSE;
	}

	if (ht_esl_event_create(&event, subclass) != ESL_SUCCESS) {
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

	if (ht_esl_send_event(&handle, event,
						  cfg->timeout_ms > 0 ? cfg->timeout_ms : 3000) == ESL_SUCCESS) {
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

/*
 * Extract one header from a plain-format event body (the text after the outer
 * "Content-Type: text/event-plain"). Values there are URL-encoded, so the
 * result is decoded. Returns a malloc'ed string or NULL.
 *
 * Parsing the body directly does not depend on libesl internals
 * (handle->last_ievent) and also works when the event is served from
 * handle->race_event.
 */
static char *ht_esl_plain_header(const char *body, const char *name)
{
	size_t nlen;
	const char *p;

	if (zstr(body) || zstr(name)) {
		return NULL;
	}

	nlen = strlen(name);

	for (p = body; p && *p;) {
		const char *eol = strchr(p, '\n');
		size_t linelen = eol ? (size_t) (eol - p) : strlen(p);

		if (linelen > nlen && !strncasecmp(p, name, nlen) && p[nlen] == ':') {
			const char *v = p + nlen + 1;
			size_t vlen = linelen - nlen - 1;
			char *out;

			while (vlen && (*v == ' ' || *v == '\t')) {
				v++;
				vlen--;
			}

			while (vlen && (v[vlen - 1] == '\r' || v[vlen - 1] == '\n')) {
				vlen--;
			}

			if (!(out = malloc(vlen + 1))) {
				return NULL;
			}

			memcpy(out, v, vlen);
			out[vlen] = '\0';
			esl_url_decode(out);

			return out;
		}

		if (!eol) {
			break;
		}

		p = eol + 1;

		if (*p == '\n' || *p == '\r') {
			break;				/* end of the header block */
		}
	}

	return NULL;
}

/* Number of comma-separated items; 0 for an empty/NULL list. */
static int ht_esl_count_csv(const char *csv)
{
	int n = 0;

	if (zstr(csv)) {
		return 0;
	}

	for (; *csv; csv++) {
		if (*csv == ',') {
			n++;
		}
	}

	return n + 1;
}

/*
 * One attempt: connect, subscribe to the ack, send sessions_purge, wait for
 * sessions_purge_done on the same connection until the deadline.
 */
static switch_status_t ht_esl_purge_once(const char *host, const ht_esl_cfg_t *cfg,
										 const char *source, const char *target,
										 const char *uuids, ht_esl_result_t *res)
{
	esl_handle_t handle;
	esl_event_t *event = NULL;
	const char *headers[8];
	int n = 0;
	int ack_ms = ht_esl_ack_ms(cfg);
	switch_time_t started;
	switch_time_t deadline;
	switch_status_t status = SWITCH_STATUS_FALSE;
	int matched = 0;

	if (ht_esl_open(&handle, host, cfg, res) != SWITCH_STATUS_SUCCESS) {
		return SWITCH_STATUS_FALSE;
	}

	if (esl_send_recv_timed(&handle, "event plain CUSTOM " HT_EVENT_SESSIONS_PURGE_DONE,
							(uint32_t) ack_ms) != ESL_SUCCESS) {
		ht_esl_fail(res, "ack subscribe failed: %s", handle.err);
		esl_disconnect(&handle);
		return SWITCH_STATUS_FALSE;
	}

	/* Fail fast when the source's event_socket rejects the subscription
	 * (e.g. `esl-allowed-events` without this subclass): waiting for an ack
	 * that can never arrive would burn the whole timeout. */
	if (strncmp(switch_str_nil(handle.last_sr_reply), "+OK", 3)) {
		ht_esl_fail(res, "ack subscribe rejected: %s", handle.last_sr_reply);
		esl_disconnect(&handle);
		return SWITCH_STATUS_FALSE;
	}

	headers[n++] = "target";
	headers[n++] = switch_str_nil(target);
	headers[n++] = "source";
	headers[n++] = switch_str_nil(source);
	headers[n++] = "uuids";
	headers[n++] = uuids;

	if (ht_esl_event_create(&event, HT_EVENT_SESSIONS_PURGE) != ESL_SUCCESS) {
		ht_esl_fail(res, "%s", "cannot create event");
		esl_disconnect(&handle);
		return SWITCH_STATUS_FALSE;
	}

	for (n = 0; n < 3; n++) {
		const char *name = headers[2 * n];
		const char *value = headers[2 * n + 1];

		if (!zstr(name) && value) {
			esl_event_add_header_string(event, ESL_STACK_BOTTOM, name, value);
		}
	}

	if (ht_esl_send_event(&handle, event, ack_ms) != ESL_SUCCESS) {
		ht_esl_fail(res, "sendevent failed: %s", handle.err);
		esl_event_destroy(&event);
		esl_disconnect(&handle);
		return SWITCH_STATUS_FALSE;
	}

	if (strncmp(switch_str_nil(handle.last_sr_reply), "+OK", 3)) {
		ht_esl_fail(res, "sendevent rejected: %s", handle.last_sr_reply);
		esl_event_destroy(&event);
		esl_disconnect(&handle);
		return SWITCH_STATUS_FALSE;
	}

	esl_event_destroy(&event);

	started = switch_micro_time_now();
	deadline = started + (switch_time_t) ack_ms * 1000;

	for (;;) {
		switch_time_t now = switch_micro_time_now();
		int remain_ms;
		esl_event_t *ev = NULL;

		if (now >= deadline) {
			break;
		}

		remain_ms = (int) ((deadline - now) / 1000);
		if (remain_ms <= 0) {
			break;
		}

		/*
		 * check_q = 1: mod_event_socket fires the CUSTOM event BEFORE it
		 * writes "+OK" to sendevent, so the ack can be read by
		 * esl_send_recv() and queued in handle->race_event. With check_q = 0
		 * it would be invisible and the loop would burn the full timeout.
		 */
		if (esl_recv_event_timed(&handle, (uint32_t) remain_ms, 1, &ev) != ESL_SUCCESS || !ev) {
			break;
		}

		/*
		 * A plain-format event arrives WRAPPED: the outer packet is
		 * "Content-Type: text/event-plain" and the real headers sit in the
		 * body (URL-encoded). libesl parses that body into
		 * handle->last_ievent but returns the WRAPPER via save_event, so the
		 * wrapper has no Event-Subclass. Parse the body ourselves; fall back
		 * to last_ievent/the event itself.
		 */
		{
			const char *ctype = esl_event_get_header(ev, "Content-Type");
			esl_event_t *real = handle.last_ievent ? handle.last_ievent : ev;
			char *bsub = NULL, *btgt = NULL, *bsrc = NULL;
			char *bcln = NULL, *bfld = NULL, *bncln = NULL, *bnfld = NULL;
			const char *sub, *etarget, *esource, *cleaned, *failed, *ncleaned, *nfailed;

			if (!zstr(ctype) && !strcasecmp(ctype, "text/event-plain") && !zstr(ev->body)) {
				bsub = ht_esl_plain_header(ev->body, "Event-Subclass");
				btgt = ht_esl_plain_header(ev->body, "target");
				bsrc = ht_esl_plain_header(ev->body, "source");
				bcln = ht_esl_plain_header(ev->body, "uuids_cleaned");
				bfld = ht_esl_plain_header(ev->body, "uuids_failed");
				bncln = ht_esl_plain_header(ev->body, "cleaned");
				bnfld = ht_esl_plain_header(ev->body, "failed");
			}

			sub = bsub ? bsub : esl_event_get_header(real, "Event-Subclass");

			if (!zstr(sub) && !strcmp(sub, HT_EVENT_SESSIONS_PURGE_DONE)) {
				etarget = btgt ? btgt : esl_event_get_header(real, "target");
				esource = bsrc ? bsrc : esl_event_get_header(real, "source");
				cleaned = bcln ? bcln : esl_event_get_header(real, "uuids_cleaned");
				failed = bfld ? bfld : esl_event_get_header(real, "uuids_failed");
				ncleaned = bncln ? bncln : esl_event_get_header(real, "cleaned");
				nfailed = bnfld ? bnfld : esl_event_get_header(real, "failed");

				if ((zstr(etarget) || !strcmp(etarget, switch_str_nil(target))) &&
					(zstr(esource) || !strcmp(esource, switch_str_nil(source)))) {
					/*
					 * ack-lists=false: the source omits the big lists and
					 * sends only numeric cleaned=<n>/failed=<n>. Keep the
					 * lists NULL and take the counters from the headers.
					 */
					res->uuids_cleaned = zstr(cleaned) ? NULL : strdup(cleaned);
					res->uuids_failed = zstr(failed) ? NULL : strdup(failed);

					if ((!zstr(cleaned) && !res->uuids_cleaned) ||
						(!zstr(failed) && !res->uuids_failed)) {
						ht_esl_result_free(res);
						ht_esl_fail(res, "%s", "out of memory for ack lists");
					} else {
						res->replied = SWITCH_TRUE;
						res->purged = !zstr(ncleaned) ? atoi(ncleaned)
							: ht_esl_count_csv(res->uuids_cleaned);
						res->failed = !zstr(nfailed) ? atoi(nfailed)
							: ht_esl_count_csv(res->uuids_failed);
						status = SWITCH_STATUS_SUCCESS;
						matched = 1;
					}
				}
			}

			free(bsub);
			free(btgt);
			free(bsrc);
			free(bcln);
			free(bfld);
			free(bncln);
			free(bnfld);

			if (matched || !zstr(res->error)) {
				esl_event_destroy(&ev);
				break;
			}
		}

		esl_event_destroy(&ev);
	}

	HT_DEBUG("handoff_takeover: ack wait: matched=%s waited=%dms (ack-timeout-ms=%d)\n",
			 matched ? "yes" : "no",
			 (int) ((switch_micro_time_now() - started) / 1000), ack_ms);

	if (status != SWITCH_STATUS_SUCCESS && zstr(res->error)) {
		res->replied = SWITCH_FALSE;
		switch_snprintf(res->error, sizeof(res->error),
						"no sessions_purge_done ack within %d ms", ack_ms);
	}

	esl_disconnect(&handle);

	return status;
}

switch_status_t ht_esl_sessions_purge(const char *host, const ht_esl_cfg_t *cfg,
									  const char *source, const char *target,
									  const char *uuids, ht_esl_result_t *res)
{
	ht_esl_result_t tmp;
	int attempt;
	int retry;

	if (!res) {
		return SWITCH_STATUS_FALSE;
	}

	/* Release any lists a previous call left in a reused result. */
	ht_esl_result_free(res);
	memset(res, 0, sizeof(*res));

	if (zstr(host) || zstr(uuids)) {
		ht_esl_fail(res, "%s", "no host or uuids");
		return SWITCH_STATUS_FALSE;
	}

	retry = (cfg && cfg->retry > 0) ? cfg->retry : 0;

	for (attempt = 0; ; attempt++) {
		memset(&tmp, 0, sizeof(tmp));

		if (ht_esl_purge_once(host, cfg, source, target, uuids, &tmp) == SWITCH_STATUS_SUCCESS) {
			*res = tmp;			/* ownership of the ack lists moves to res */
			return SWITCH_STATUS_SUCCESS;
		}

		/*
		 * retry/retry-interval-ms are CONNECT retries: a transient network or
		 * host failure. Once connected, an ack timeout is not retried (the
		 * source module did not answer within ack-timeout-ms).
		 */
		if (attempt >= retry || tmp.connected) {
			*res = tmp;
			return SWITCH_STATUS_FALSE;
		}

		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
						  "sessions_purge to %s: connect attempt %d/%d failed (%s), "
						  "retrying in %d ms\n",
						  host, attempt + 1, retry + 1, tmp.error,
						  cfg ? cfg->retry_interval_ms : 0);

		ht_esl_result_free(&tmp);

		if (cfg && cfg->retry_interval_ms > 0) {
			switch_sleep((uint64_t) cfg->retry_interval_ms * 1000);
		}
	}
}
