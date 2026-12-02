/*
 * FreeSWITCH Modular Media Switching Software Library / Soft-Switch Application
 * Copyright (C) 2005-2026, Anthony Minessale II <anthm@freeswitch.org>
 *
 * Version: MPL 2.0
 *
 * ht_api.h -- API command bodies (help / status / version)
 *
 * Contributor(s):
 * Filippov Anatoliy <error.email@mail.ru>
 * 
 * The dispatcher (SWITCH_STANDARD_API) lives in mod_handoff_takeover.c,
 * as in mod_handoff_cluster (spec v2 8).
 */

#ifndef _HT_API_H_
#define _HT_API_H_

#include "mod_handoff_takeover.h"

switch_status_t ht_api_help(switch_stream_handle_t *stream);
switch_status_t ht_api_status(switch_stream_handle_t *stream);
switch_status_t ht_api_version(switch_stream_handle_t *stream);

/* list show [json] / list reset (spec v2 8.5, 8.6) */
switch_status_t ht_api_list_show(switch_stream_handle_t *stream, switch_bool_t json);
switch_status_t ht_api_list_reset(switch_stream_handle_t *stream);

/*
 * takeover retry [<uuid>] (spec v2 8.11): put deferred rows (takeover=2) of
 * this node back into the claim queue. Without a uuid every deferred row of
 * this node is re-queued; live sessions of this process are never touched.
 */
switch_status_t ht_api_takeover_retry(switch_stream_handle_t *stream, const char *uuid);

/*
 * list sessions (spec v2 8.10): a point-in-time text dump of
 * session_manager.session_table of THIS process -- uuid, local RTP/RTCP
 * ports, negotiated rtcp-mux and the bridged partner uuid. Text only: the
 * snapshot is capped, and a truncated JSON array would be misleading.
 */
switch_status_t ht_api_list_sessions(switch_stream_handle_t *stream);

/* reload handoff_takeover.conf.xml + in-process reloadxml (spec v2 8.7) */
switch_status_t ht_api_reload(switch_stream_handle_t *stream);

/*
 * test <variables>...</variables> <profile name="..." direction="...">...</profile>
 * (spec v2 8.12): parse a standalone profile block with the real config
 * parser, apply its <renames>/<variables>/<removes>/<adds> to the given
 * metadata <variables> fragment and print the resulting XML (or an error).
 * `args` is everything after the `test` token (may contain spaces).
 */
switch_status_t ht_api_test(switch_stream_handle_t *stream, const char *args);

#endif /* _HT_API_H_ */
