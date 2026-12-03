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
static esl_status_t ht_esl_event_create(esl_event_t **event, const char *subclass,
										const char *schema_version)
{
	esl_status_t status;

	status = esl_event_create_subclass(event, ESL_EVENT_CUSTOM, subclass);
	if (status == ESL_SUCCESS) {
		esl_event_add_header_string(*event, ESL_STACK_BOTTOM, "schema-version",
									zstr(schema_version) ? HT_EVENT_SCHEMA_VERSION
									: schema_version);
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

	if (ht_esl_event_create(&event, subclass, HT_EVENT_SCHEMA_VERSION) != ESL_SUCCESS) {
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

/*
	* Extract one "name:value" line from an event body. libesl decodes the plain
	* event body into handle.last_ievent, so the value is already URL-decoded.
	* Used for the schema-2 CSV payloads (uuids, cleaned, failed).
	*/
static char *ht_esl_body_value(const char *body, const char *name)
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

			return out;
		}

		if (!eol) {
			break;
		}

		p = eol + 1;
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

/* ------------------------------------------------------------------ */
/* Chunked sessions_purge (schema 2)                                  */
/* ------------------------------------------------------------------ */

static switch_status_t ht_esl_subscribe_ack(esl_handle_t *handle, int ack_ms,
											ht_esl_result_t *res)
{
	if (esl_send_recv_timed(handle, "event plain CUSTOM " HT_EVENT_SESSIONS_PURGE_DONE,
							(uint32_t) ack_ms) != ESL_SUCCESS) {
		ht_esl_fail(res, "ack subscribe failed: %s", handle->err);
		return SWITCH_STATUS_FALSE;
	}

	if (strncmp(switch_str_nil(handle->last_sr_reply), "+OK", 3)) {
		ht_esl_fail(res, "ack subscribe rejected: %s", handle->last_sr_reply);
		return SWITCH_STATUS_FALSE;
	}

	return SWITCH_STATUS_SUCCESS;
}

/*
	* Wait for sessions_purge_done matching (batch-id, chunk-index). Lists come
	* from the schema-2 body ("cleaned:<csv>" / "failed:<csv>") with a fallback to
	* the schema-1 headers. target/source are still checked.
	*/
static switch_status_t ht_esl_wait_ack(esl_handle_t *handle, const char *target,
									   const char *source, const char *batch_id,
									   int chunk_index, int ack_ms, ht_esl_result_t *res)
{
	switch_time_t started = switch_micro_time_now();
	switch_time_t deadline = started + (switch_time_t) ack_ms * 1000;
	switch_status_t status = SWITCH_STATUS_FALSE;
	int matched = 0;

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

		if (esl_recv_event_timed(handle, (uint32_t) remain_ms, 1, &ev) != ESL_SUCCESS || !ev) {
			break;
		}

		{
			const char *ctype = esl_event_get_header(ev, "Content-Type");
			esl_event_t *real = handle->last_ievent ? handle->last_ievent : ev;
			char *bsub = NULL, *btgt = NULL, *bsrc = NULL, *bbatch = NULL, *bidx = NULL;
			char *bcln = NULL, *bfld = NULL, *bncln = NULL, *bnfld = NULL;
			char *bcleaned = NULL, *bfailed = NULL;
			const char *sub, *etarget, *esource, *ebatch, *eidx;
			const char *cleaned = NULL, *failed = NULL, *ncleaned, *nfailed;
			const char *body = NULL;

			if (!zstr(ctype) && !strcasecmp(ctype, "text/event-plain") && !zstr(ev->body)) {
				bsub = ht_esl_plain_header(ev->body, "Event-Subclass");
				btgt = ht_esl_plain_header(ev->body, "target");
				bsrc = ht_esl_plain_header(ev->body, "source");
				bbatch = ht_esl_plain_header(ev->body, "batch-id");
				bidx = ht_esl_plain_header(ev->body, "chunk-index");
				bncln = ht_esl_plain_header(ev->body, "cleaned");
				bnfld = ht_esl_plain_header(ev->body, "failed");
				bcln = ht_esl_plain_header(ev->body, "uuids_cleaned");
				bfld = ht_esl_plain_header(ev->body, "uuids_failed");
			}

			sub = bsub ? bsub : esl_event_get_header(real, "Event-Subclass");

			if (!zstr(sub) && !strcmp(sub, HT_EVENT_SESSIONS_PURGE_DONE)) {
				etarget = btgt ? btgt : esl_event_get_header(real, "target");
				esource = bsrc ? bsrc : esl_event_get_header(real, "source");
				ebatch = bbatch ? bbatch : esl_event_get_header(real, "batch-id");
				eidx = bidx ? bidx : esl_event_get_header(real, "chunk-index");
				ncleaned = bncln ? bncln : esl_event_get_header(real, "cleaned");
				nfailed = bnfld ? bnfld : esl_event_get_header(real, "failed");

				if ((zstr(etarget) || !strcmp(etarget, switch_str_nil(target))) &&
					(zstr(esource) || !strcmp(esource, switch_str_nil(source))) &&
					(zstr(batch_id) || zstr(ebatch) || !strcmp(ebatch, batch_id)) &&
					(zstr(eidx) || atoi(eidx) == chunk_index)) {
					body = esl_event_get_body(real);
					if (!zstr(body)) {
						bcleaned = ht_esl_body_value(body, "cleaned");
						bfailed = ht_esl_body_value(body, "failed");
					}
					cleaned = bcleaned ? bcleaned
						: (bcln ? bcln : esl_event_get_header(real, "uuids_cleaned"));
					failed = bfailed ? bfailed
						: (bfld ? bfld : esl_event_get_header(real, "uuids_failed"));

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
			free(bbatch);
			free(bidx);
			free(bcln);
			free(bfld);
			free(bncln);
			free(bnfld);
			free(bcleaned);
			free(bfailed);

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

	return status;
}

static int ht_esl_chunk_count(int n)
{
	return (n <= 0) ? 1 : (n + HT_CHUNK_MAX - 1) / HT_CHUNK_MAX;
}

static int ht_esl_chunk_size(int n, int index)
{
	int offset;

	if (n <= 0) {
		return 0;
	}

	offset = index * HT_CHUNK_MAX;

	if (offset >= n) {
		return 0;
	}

	return (n - offset > HT_CHUNK_MAX) ? HT_CHUNK_MAX : (n - offset);
}

static char *ht_esl_chunk_csv(const char *const *uuids, int n, int index)
{
	int offset = (n <= 0) ? 0 : index * HT_CHUNK_MAX;
	int count = ht_esl_chunk_size(n, index);
	size_t cap = (size_t) count * HT_UUID_LEN + 1;
	char *out;
	size_t len = 0;
	int i;

	if (!(out = malloc(cap))) {
		return NULL;
	}

	out[0] = '\0';

	for (i = 0; i < count; i++) {
		len += switch_snprintf(out + len, cap - len, "%s%s",
							   i ? "," : "", uuids[offset + i]);
	}

	return out;
}

static void ht_esl_complete_chunk(ht_esl_chunk_cb_t cb, void *cb_ctx,
								  const char *batch_id,
								  int index, int total, int requested,
								  int cleaned, int failed,
								  const char *uuids_cleaned, const char *uuids_failed,
								  const char *result)
{
	ht_esl_chunk_result_t chunk;

	if (!cb) {
		return;
	}

	memset(&chunk, 0, sizeof(chunk));
	chunk.batch_id = batch_id;
	chunk.chunk_index = index;
	chunk.chunk_total = total;
	chunk.requested = requested;
	chunk.cleaned = cleaned;
	chunk.failed = failed;
	chunk.uuids_cleaned = uuids_cleaned;
	chunk.uuids_failed = uuids_failed;
	chunk.result = result;

	cb(cb_ctx, &chunk);
}

/* Complete chunks [from, total) synthetically (never sent / not acked). */
static void ht_esl_complete_rest(ht_esl_chunk_cb_t cb, void *cb_ctx,
								 const char *batch_id,
								 int from, int total, int n, const char *result)
{
	int i;

	for (i = from; i < total; i++) {
		int count = ht_esl_chunk_size(n, i);

		ht_esl_complete_chunk(cb, cb_ctx, batch_id, i, total, count, 0, count,
							  NULL, NULL, result);
	}
}

static switch_status_t ht_esl_send_chunk(esl_handle_t *handle, int ack_ms,
										 const char *source, const char *target,
										 const char *batch_id, int index, int total,
										 const char *csv)
{
	esl_event_t *event = NULL;
	const char *headers[10];
	char idx[16], ttl[16];
	int n;
	esl_status_t st;

	if (ht_esl_event_create(&event, HT_EVENT_SESSIONS_PURGE,
							HT_EVENT_SCHEMA_VERSION_CHUNKED) != ESL_SUCCESS) {
		return SWITCH_STATUS_FALSE;
	}

	switch_snprintf(idx, sizeof(idx), "%d", index);
	switch_snprintf(ttl, sizeof(ttl), "%d", total);

	headers[0] = "target"; headers[1] = switch_str_nil(target);
	headers[2] = "source"; headers[3] = switch_str_nil(source);
	headers[4] = "batch-id"; headers[5] = batch_id;
	headers[6] = "chunk-index"; headers[7] = idx;
	headers[8] = "chunk-total"; headers[9] = ttl;

	for (n = 0; n < 5; n++) {
		esl_event_add_header_string(event, ESL_STACK_BOTTOM,
									headers[2 * n], headers[2 * n + 1]);
	}

	esl_event_add_body(event, "%s", switch_str_nil(csv));

	st = ht_esl_send_event(handle, event, ack_ms);
	esl_event_destroy(&event);

	if (st != ESL_SUCCESS) {
		return SWITCH_STATUS_FALSE;
	}

	return (strncmp(switch_str_nil(handle->last_sr_reply), "+OK", 3) == 0)
		? SWITCH_STATUS_SUCCESS : SWITCH_STATUS_FALSE;
}

/* Connect with the configured CONNECT retries (an ack timeout is never retried). */
static switch_status_t ht_esl_open_retry(esl_handle_t *handle, const char *host,
										 const ht_esl_cfg_t *cfg, ht_esl_result_t *res)
{
	int retry = (cfg && cfg->retry > 0) ? cfg->retry : 0;
	int attempt;

	for (attempt = 0; ; attempt++) {
		if (ht_esl_open(handle, host, cfg, res) == SWITCH_STATUS_SUCCESS) {
			return SWITCH_STATUS_SUCCESS;
		}

		if (attempt >= retry) {
			return SWITCH_STATUS_FALSE;
		}

		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
						  "sessions_purge to %s: connect attempt %d/%d failed (%s), "
						  "retrying in %d ms\n",
						  host, attempt + 1, retry + 1, res->error,
						  cfg ? cfg->retry_interval_ms : 0);

		if (cfg && cfg->retry_interval_ms > 0) {
			switch_sleep((uint64_t) cfg->retry_interval_ms * 1000);
		}
	}
}

switch_status_t ht_esl_sessions_purge_batch(const char *host, const ht_esl_cfg_t *cfg,
											const char *source, const char *target,
											const char *const *uuids, int n,
											ht_esl_chunk_cb_t cb, void *cb_ctx,
											int *out_cleaned, int *out_failed,
											int *out_chunks)
{
	esl_handle_t handle;
	ht_esl_result_t res;
	char batch_id[SWITCH_UUID_FORMATTED_LENGTH + 1];
	int chunk_total = ht_esl_chunk_count(n);
	int ack_ms = ht_esl_ack_ms(cfg);
	int total_cleaned = 0, total_failed = 0;
	int i;
	switch_status_t overall = SWITCH_STATUS_SUCCESS;

	if (out_cleaned) {
		*out_cleaned = 0;
	}
	if (out_failed) {
		*out_failed = 0;
	}
	if (out_chunks) {
		*out_chunks = chunk_total;
	}

	/* Generate the shared batch id first: even a failed connect reports it. */
	switch_uuid_str(batch_id, sizeof(batch_id));

	if (zstr(host)) {
		ht_esl_complete_rest(cb, cb_ctx, batch_id, 0, chunk_total, n, "fail connect");
		return SWITCH_STATUS_FALSE;
	}

	memset(&res, 0, sizeof(res));

	if (ht_esl_open_retry(&handle, host, cfg, &res) != SWITCH_STATUS_SUCCESS) {
		ht_esl_complete_rest(cb, cb_ctx, batch_id, 0, chunk_total, n, "fail connect");
		return SWITCH_STATUS_FALSE;
	}

	if (ht_esl_subscribe_ack(&handle, ack_ms, &res) != SWITCH_STATUS_SUCCESS) {
		ht_esl_complete_rest(cb, cb_ctx, batch_id, 0, chunk_total, n, "fail connect");
		esl_disconnect(&handle);
		return SWITCH_STATUS_FALSE;
	}

	for (i = 0; i < chunk_total; i++) {
		char *csv = ht_esl_chunk_csv(uuids, n, i);

		if (!csv) {
			ht_esl_complete_rest(cb, cb_ctx, batch_id, i, chunk_total, n, "fail connect");
			overall = SWITCH_STATUS_FALSE;
			break;
		}

		ht_esl_result_free(&res);
		memset(&res, 0, sizeof(res));

		if (ht_esl_send_chunk(&handle, ack_ms, source, target, batch_id,
							  i, chunk_total, csv) != SWITCH_STATUS_SUCCESS) {
			free(csv);
			ht_esl_complete_rest(cb, cb_ctx, batch_id, i, chunk_total, n, "no response");
			overall = SWITCH_STATUS_FALSE;
			break;
		}

		free(csv);

		if (ht_esl_wait_ack(&handle, target, source, batch_id, i, ack_ms, &res)
			!= SWITCH_STATUS_SUCCESS) {
			ht_esl_complete_rest(cb, cb_ctx, batch_id, i, chunk_total, n,
								 res.connected ? "no response" : "fail connect");
			overall = SWITCH_STATUS_FALSE;
			break;
		}

		ht_esl_complete_chunk(cb, cb_ctx, batch_id, i, chunk_total,
							  ht_esl_chunk_size(n, i),
							  res.purged, res.failed,
							  res.uuids_cleaned, res.uuids_failed, "ok");
		total_cleaned += res.purged;
		total_failed += res.failed;
	}

	ht_esl_result_free(&res);
	esl_disconnect(&handle);

	if (out_cleaned) {
		*out_cleaned = total_cleaned;
	}
	if (out_failed) {
		*out_failed = total_failed;
	}

	return overall;
}
