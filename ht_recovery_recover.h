/*
 * FreeSWITCH Modular Media Switching Software Library / Soft-Switch Application
 * Copyright (C) 2005-2026, Anthony Minessale II <anthm@freeswitch.org>
 *
 * Version: MPL 2.0
 *
 * Contributor(s):
 * Filippov Anatoliy <error.email@mail.ru>
 * 
 * ht_recovery_recover.h -- addressed recovery pass (port of the core)
 *
 * Spec v2 6: port of recover_callback() + switch_core_recovery_recover()
 * (src/switch_core_sqldb.c:3168-3348) with claim filters:
 *   technology='sofia' AND profile_name=<profile> AND takeover=1
 *   AND switchs_uuid=<this node> AND runtime_uuid != <local>
 */

#ifndef _HT_RECOVERY_RECOVER_H_
#define _HT_RECOVERY_RECOVER_H_

#include "mod_handoff_takeover.h"

/*
 * Resurrects the claimed recovery rows of one profile on this node.
 * Returns the number of resurrected sessions, or -1 on a database error.
 * Rows are deleted only for sessions that were actually resurrected
 * (spec v2 6.3).
 *
 * `filter` narrows the pass to the uuids of the command that requested it
 * (spec v2 8.2, 10); NULL keeps the full-profile behaviour.
 */
int ht_recovery_recover(const char *profile_name, const ht_uuid_filter_t *filter);

/*
 * Abort the batch (spec v2 7.4.7): give every row claimed by this node back to
 * its previous owner (takeover 1 and 2). runtime_uuid != <local> keeps rows of
 * live sessions of this process untouched, so a running call is never handed
 * to another node. Fires handoff_takeover::recovery_aborted (WARNING level).
 * Returns the number of affected rows, or -1 on a database error.
 */
int ht_recovery_rollback(switch_cache_db_handle_t *db, const char *reason);

#endif /* _HT_RECOVERY_RECOVER_H_ */
