/*
 * FreeSWITCH Modular Media Switching Software Library / Soft-Switch Application
 * Copyright (C) 2005-2026, Anthony Minessale II <anthm@freeswitch.org>
 *
 * Version: MPL 2.0
 *
 * Contributor(s):
 * Filippov Anatoliy <error.email@mail.ru>
 *
 * ht_history.h -- in-memory takeover history (spec v2 8.5, 8.6)
 *
 * The history is per node and lives only in RAM: it is lost on unload or
 * restart and is never aggregated across the cluster. Entries are keyed by
 * (type, source switchs_uuid); every new run updates the entry, summing the
 * verified session count (spec v2 8.5).
 */

#ifndef _HT_HISTORY_H_
#define _HT_HISTORY_H_

#include "mod_handoff_takeover.h"

typedef enum {
	HT_HIST_FULL = 0,			/* takeover <src> (no quota) */
	HT_HIST_QUOTA,				/* takeover <src> <quota> */
	HT_HIST_MANUAL				/* <uuid> */
} ht_hist_type_t;

switch_status_t ht_history_init(switch_memory_pool_t *pool);
void ht_history_destroy(void);

/*
 * Record one finished run. `sessions` is the number of VERIFIED sessions
 * (spec v2 8.5), not claimed. `quota` is meaningful for HT_HIST_QUOTA only.
 */
void ht_history_record(ht_hist_type_t type, const char *source,
					   uint32_t quota, int sessions);

void ht_history_show_text(switch_stream_handle_t *stream);
void ht_history_show_json(switch_stream_handle_t *stream);

/* Returns the number of dropped entries. */
int ht_history_reset(void);

int ht_history_count(void);

const char *ht_history_type_name(ht_hist_type_t type);

#endif /* _HT_HISTORY_H_ */
