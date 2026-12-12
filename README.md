# mod_handoff_takeover

**🌐 [English](README.md) | [Русский](README_ru.md)**

Targeted migration of FreeSWITCH SIP sessions between HA nodes via the stock
sofia recovery mechanism. The module claims (`claim`) rows of the `recovery`
table, rewrites `recovery.metadata`, kills local "ghosts" and resurrects the
sessions on its own node.

- Version: `1.1.0`
- Sibling module: `mod_handoff_cluster` (cluster core, Stage 1)
- Origin of the ideas: [`borikinternet/mod_demo_ai`](https://github.com/borikinternet/mod_demo_ai)
  (Dmitriy Borisov master class, 2026) — see §1.3 on the v0 → v1 history

---

## 1. What the module does

| Operation | Command | Result |
|---|---|---|
| Full takeover from a node | `takeover <switchs_uuid>` | all claimed rows of the source profiles are resurrected here |
| Quota takeover | `takeover <switchs_uuid> <quota>` | deterministic set of calls (the quota is counted in sessions) |
| Single call | `<uuid> [profile]` | the requested leg and its peer |
| Silent teardown | `purge <uuid>\|all` | local sessions are terminated without a BYE |
| Retry deferred rows | `takeover retry [<uuid>]` | `takeover=2` rows (no free port) are queued again |
| Diagnostics | `status`, `list show [json]`, `list sessions`, `debug on\|off` | counters, history, live `session_table`, DEBUG rewrite log |

### 1.1. Takeover flow

```mermaid
flowchart LR
    A["claim<br/>recovery.switchs_uuid := me<br/>takeover := 1"] --> B["rewrite metadata<br/>variables / adds / removes"]
    B --> P["port policy<br/>check: keep / remap"]
    P --> C{"local duplicate<br/>locate(uuid)?"}
    C -->|yes| D["purge<br/>rename → suppress_bye → hangup → wait"]
    C -->|no| E["sofia recovery"]
    D --> E
    E --> F["verify<br/>locate(uuid)"]
    F --> G["DELETE recovery<br/>cleanup channels/calls"]
```

### 1.2. Why `purge` is needed

After a takeover, a live copy of the session remains in the source node's
`session_manager.session_table`. On a reverse takeover the core replies with
`[CRIT] Duplicate UUID!` ([`switch_core_session.c:2414`](https://github.com/signalwire/freeswitch/tree/v1.11.3/src/switch_core_session.c#L2414)).

`purge` releases the uuid **without signalling the subscriber**:

1. a temporary uuid is generated (exactly 36 characters, guaranteed free);
2. `suppress_bye=true` **and** `process_cdr=false` are set on the session
   **and on its bridged partner**;
3. local traces of the old uuid are deleted: `channels`, `calls`,
   `sip_dialogs` — strictly by `hostname=<switch_core_get_switchname()>`;
4. `switch_core_session_set_uuid(old → tmp)`;
5. `switch_channel_hangup(tmp)` + wait until the session disappears from
   `session_table`.

`process_cdr=false` is a stock core key
([`SWITCH_PROCESS_CDR_VARIABLE`](https://github.com/signalwire/freeswitch/tree/v1.11.3/src/include/switch_types.h#L179)): in
`switch_core_session_reporting_state()` it sets `do_extra_handlers=0`
([`switch_core_state_machine.c:876–908`](https://github.com/signalwire/freeswitch/tree/v1.11.3/src/switch_core_state_machine.c#L876-L908)),
so CDR modules are not invoked for the purged legs and no CDR for the "dead"
call copy reaches the platform. The `CHANNEL_HANGUP_COMPLETE` event is still
fired and carries `variable_process_cdr=false` — a platform that builds CDR
from ESL can filter the record by it.

`force_process_cdr` is not needed here and does not help: it is not a global
switch but an internal CDR-module key "write the b-leg even when `log-b=false`"
([`mod_json_cdr.c:455–460`](https://github.com/signalwire/freeswitch/tree/v1.11.3/src/mod/event_handlers/mod_json_cdr/mod_json_cdr.c#L455-L460)),
and it is read **inside** `my_on_reporting()`, which is not called at all when
`process_cdr=false`. For the same reason `process_cdr=false` does not disable
the `reporting` hook (`SWITCH_API_REPORTING_HOOK_VARIABLE`,
[`switch_core_state_machine.c:934`](https://github.com/signalwire/freeswitch/tree/v1.11.3/src/switch_core_state_machine.c#L934)) —
it runs outside `do_extra_handlers`.

The rename before hangup is mandatory: on hangup
`switch_core_recovery_untrack(force)` executes
`delete from recovery where uuid=<session uuid>`
([`switch_core_sqldb.c:3401`](https://github.com/signalwire/freeswitch/tree/v1.11.3/src/switch_core_sqldb.c#L3401)) **without**
`hostname`/`runtime_uuid`, i.e. on every node. Hanging up the original uuid
would destroy the receipt the takeover is driven by.

### 1.3. Version history: why v1

**Version 0.x** was based on the ideas from
[`borikinternet/mod_demo_ai`](https://github.com/borikinternet/mod_demo_ai)
(Dmitriy Borisov master class, 2026): per-session migration via sofia recovery
with call "holding" (hold-technology) and manual teardown of each leg. The
approach had these drawbacks:

- per-session logic does not scale to whole-node migration and quota;
- there is no row ownership model (claim/fencing) — after an executor crash
  its claims cannot be told apart from "foreign" ones, split-brain is not
  resolved;
- holding depends on the call scenario (an active call) and does not cover
  other topologies;
- local session "ghosts" on the source lead to `Duplicate UUID!` on a reverse
  takeover;
- the logic is scattered across call handlers instead of being concentrated in
  a single "claim → rewrite → resurrect → confirm" transaction.

**Version 1.x** is restructured around the **stock `sofia recover`**: the
migration receipt is a `recovery` table row (written by sofia itself when
`track_calls` is on), and the module layers flexible migration logic on top:

- a claim model inside `recovery` itself (`takeover`, `switchs_uuid`) — the
  row owner is visible in the DB, orphaned claims are re-claimed;
- full, quota and targeted `<uuid> [profile]` takeover modes (the set is
  computed by SQL from `<queries>`);
- rewriting `recovery.metadata` (media addresses and CDR fields) before
  resurrection;
- `purge` — silent teardown of local duplicates without a BYE, so that the
  `recovery` receipt survives;
- a single pipeline and reporting (`status`, `list show`, `list sessions`).

**1.1.0** adds the port policy (§2.5): `ip:port` validation against the live
`session_table` and replacement via the stock core allocator
(`switch_rtp_request_port()`), deferred `takeover=2` rows and the
`takeover retry` command. No core patches required.

Thus the "raw" demo-module idea became a universal mechanism running on the
stock FreeSWITCH recovery engine.

---

## 2. Requirements

### 2.1. Core patch: `suppress_bye` in `mod_sofia` + owner scoping in `switch_core_sqldb.c`

The module requires **one** core patch, attached at
[`src/mod/applications/mod_handoff_takeover/patch/0030-handoff_takeover.patch`](patch/0030-handoff_takeover.patch)
(installed as `debian/patches/0030-handoff_takeover.patch`). It carries two
independent changes:

1. **`suppress_bye` in `mod_sofia`** — a silent teardown of a ghost leg (below);
2. **owner scoping in `switch_core_sqldb.c`** — `switch_core_recovery_untrack()`
   must not delete a `recovery` row already claimed by another node (end of this
   section).

Apply it before building, from the FreeSWITCH tree root:

```bash
patch -p1 < src/mod/applications/mod_handoff_takeover/patch/0030-handoff_takeover.patch
# deb package: dpkg-buildpackage applies debian/patches/* automatically
```

The first change is in `sofia_on_hangup()`
([`mod_sofia.c:433`](https://github.com/signalwire/freeswitch/tree/v1.11.3/src/mod/endpoints/mod_sofia/mod_sofia.c#L433), reference —
[upstream v1.11.3, line 433](https://github.com/signalwire/freeswitch/blob/v1.11.3/src/mod/endpoints/mod_sofia/mod_sofia.c#L433)):
right after `switch_mutex_lock(tech_pvt->sofia_mutex)` and **before** the
`kick`/BYE/CANCEL/refuse branches:

```c
if (switch_true(switch_channel_get_variable(channel, "suppress_bye"))) {
    if (tech_pvt->nh) {
        nua_set_hparams(tech_pvt->nh,
            NUTAG_PROXY("sip:127.0.0.1:9;transport=udp"),
            NUTAG_SESSION_TIMER(0),
            TAG_END());
    }
}
```

The mechanism is a **redirect to a discard sink**, not BYE suppression:

- `NUTAG_PROXY("sip:127.0.0.1:9;transport=udp")` overrides the route of the
  outgoing in-dialog `BYE` to local UDP port 9 (discard). The Request-URI stays
  the client's, but the packet goes to the sink — the client never sees the BYE
  (in tcpdump: `send ... to udp/[127.0.0.1]:9`);
- `NUTAG_SESSION_TIMER(0)` disables RFC4028 on the "ghost" leg. Without it the
  profile `session-timeout` would make nua send a `BYE` with `Reason: 408`;
- the dialog terminates normally (after the BYE transaction expires, ~32 s),
  the handle is freed — no leak and no residual BYEs on restart/reload.

Why not the other options (verified on the test bench):

| Option | Result |
|---|---|
| `TFLAG_BYE` (v2 patch) | `nua_bye()` is skipped, but the handle stays in `ready`: after `session-timeout` nua itself sends `BYE 408` with retransmissions, and on `nua_destroy()` at shutdown/reload — a flood of BYEs, the client replies `481` |
| `nua_handle_destroy()` | on an active dialog destroy itself sends a BYE (`ready → terminating`) — the client gets the BYE immediately |
| `NUTAG_CALLSTATE(terminated)` | the tag is asynchronous/get-only and is not applied before destroy; the handle leaks |
| sink-redirect (current) | BYE only to `127.0.0.1:9`, no 408, the handle is freed |

This does not cancel the partner leg: `tech_pvt->kick`
([`mod_sofia.c:482`](https://github.com/signalwire/freeswitch/tree/v1.11.3/src/mod/endpoints/mod_sofia/mod_sofia.c#L482)) always runs and
tears the partner down via `switch_channel_hangup()`. It is silent only if
`suppress_bye` is set on the partner in advance (done by
`ht_purge_suppress_partner()`); then its own `sofia_on_hangup()` redirects the
BYE to the sink.

**Without the patch `purge` terminates the call with a BYE.**

The second change is in `switch_core_recovery_untrack()`
([`switch_core_sqldb.c:3377`](https://github.com/signalwire/freeswitch/tree/v1.11.3/src/switch_core_sqldb.c#L3377),
reference — [upstream v1.11.3](https://github.com/signalwire/freeswitch/blob/v1.11.3/src/switch_core_sqldb.c)).
The `force` branch deleted a recovery row by `uuid` alone:

```c
sql = switch_mprintf("delete from recovery where uuid='%q'",
                     switch_core_session_get_uuid(session));
```

The `recovery` table is shared cluster-wide (Tarantool multi-master) and
`mod_tarantool` injects the owner node into every `INSERT`
(`$${switchs_uuid}`, `tarantool.conf.xml` `<addField>`). Deleting by `uuid`
alone let a node's session teardown drop a row already claimed by another node
(`switchs_uuid != this node`), so an addressed takeover lost it — in the
node08→node04 run the b-leg of a bridged call was never resurrected on the
target because its row was gone before the recover `SELECT`. The patch scopes
the delete by the owner:

```c
switchs_uuid = switch_core_get_variable("switchs_uuid");

if (zstr(switchs_uuid)) {
    sql = switch_mprintf("delete from recovery where uuid='%q'",
                         switch_core_session_get_uuid(session));
} else {
    sql = switch_mprintf("delete from recovery where uuid='%q' and switchs_uuid='%q'",
                         switch_core_session_get_uuid(session), switchs_uuid);
}
```

When the node identity is unset, the legacy uuid-only form is kept (the worst
case is then a leftover row, never a foreign row removed). With both hunks
applied, recovery and purge no longer collide across nodes; the residual
shared-DB notes are in §8.

### 2.2. Global variable `$${switchs_uuid}`

The node identifier; set in `vars.xml`. Without it `load` logs a CRIT and all
takeover commands return `-ERR no switchs_uuid on this node`.

### 2.3. `mod_tarantool`: claim and ESL columns

The `recovery` table must have four columns — they are added declaratively by
the `<addField>` section in `tarantool.conf.xml`. **The first three are
mandatory for claiming:** without any of them the module cannot claim a row,
select it by owner, or build a report. `source_local_ip` is required for
cross-node source `purge` (§6.3): without it migration still works, but the
source never receives the command to kill its sessions.

| Column | Mandatory | Meaning |
|---|---|---|
| `takeover` | yes | claim flag: `1` — claimed and participating in migration; `2` — claimed but not resurrected (no free port), waiting for `takeover retry`; `0`/NULL — not claimed |
| `switchs_uuid` | yes | **current owner** of the row — the executor node; used for selection (`takeover <switchs_uuid>`) and re-claim protection (`runtime_uuid != ${runtime_uuid}`) |
| `source_switchs_uuid` | yes | **previous owner**: the claim copies it from `switchs_uuid` before changing the owner. The return address on batch rollback; in templates `{recovery.source_switchs_uuid}` means "the node it was taken from" |
| `source_local_ip` | for cross-node purge | ESL address of the source node (`$${esl_ip}`, `varchar(64)`): the host the target sends `sessions_purge` to (§5.5.5, §6.3). Populated on the source via `<addField ... in-line="true"/>` |

`switchs_uuid` changes on every claim; `source_switchs_uuid` keeps the previous
owner (the historical origin is lost after the first takeover).

### 2.4. (mandatory) `rtp-port-usage-robustness=true`

In `switch.conf`. Without this flag the port allocator hands out ports without
a real `bind()` check, so `switch_rtp_request_port()` may return a port taken
by an external process and the `keep` policy becomes meaningless.

### 2.5. Port policy

The `local_media_port` from metadata is applied by the core literally
([`switch_core_media.c:14126`](https://github.com/signalwire/freeswitch/tree/v1.11.3/src/switch_core_media.c#L14126)), and
the bind uses `SO_REUSEADDR` — a conflict is not diagnosed. The module checks
and, if needed, replaces the port **in the `local_media_ip` rewrite step**,
before recovery:

- the occupancy hash is built from the live `session_table` of this process
  (`ht_sessions_snapshot()`), key `ip:port` + `ip:port+1` when `rtcp-mux` is
  absent;
- a conflict or `port=0` → a new port via `switch_rtp_request_port()` (the same
  call the core uses in `choose_port`), the port is marked in the allocator;
- free → the port is kept (`keep`, best-effort; see §8);
- no port available → the row is marked `takeover=2` and waits for
  `takeover retry`.

Configuration in `handoff_takeover.conf.xml`:

```xml
<settings>
  <ports policy="check" probe="true"/>  <!-- check | remap | skip -->
</settings>
```

`check` is the default; `remap` — always a new port; `skip` — do not touch.
`probe="true"` adds a bind without `SO_REUSEADDR` before `keep`.
No core patches required.

### 2.6. Tarantool service (multi-master)

The test bench uses Tarantool as the FreeSWITCH system database (via
`mod_tarantool`) in **multi-master** mode: each of the 8 nodes
(`tnt01…tnt08`) is writable, replication conflicts are skipped
(`replication_skip_conflict=true`), and MVCC is enabled
(`memtx_use_mvcc_engine=true`). This is what allows any executor node to claim
(`UPDATE recovery …`) while reading rows written by other nodes. The service
configuration consists of three files.

#### 2.6.1. `/etc/tarantool/socket.lua` — instance configuration

`box.cfg`: unix socket `…control` + external `0.0.0.0:3301`, `memtx`/`wal`
directories and the log, a full-mesh `replication` list of 8 nodes,
`bootstrap_strategy='auto'` and replication timeouts, the multi-master flags
(`replication_skip_conflict=true`, `memtx_use_mvcc_engine=true`,
`read_only=false`), and checkpoint settings (256 MB / 1 hour). It then creates
the `freeswitch` user (full rights on `universe`) and `replicator`
(`replication`), and auto-loads every `*.lua` from the `app.socket/` directory
next to the script — strictly in alphabetical order (`0001_…`, `0002_…`).

```lua
box.cfg({
    -- Listening to a Unix socket and external network interface (port 3301)
    listen = '/run/tarantool/socket/tarantool-socket.control,0.0.0.0:3301',
    memtx_dir = '/var/lib/tarantool/socket',
    wal_dir = '/var/lib/tarantool/socket',
    log = '/var/log/tarantool/socket.log',

    -- Full list of all 8 cluster nodes (full mesh)
    replication = {
        'replicator:replsecret@tnt01:3301',
        'replicator:replsecret@tnt02:3301',
        'replicator:replsecret@tnt03:3301',
        'replicator:replsecret@tnt04:3301',
        'replicator:replsecret@tnt05:3301',
        'replicator:replsecret@tnt06:3301',
        'replicator:replsecret@tnt07:3301',
        'replicator:replsecret@tnt08:3301',
    },

    -- Initialization strategy and replication timeouts
    bootstrap_strategy = 'auto',
    replication_connect_timeout = 30,
    replication_sync_timeout = 30,

    -- All nodes are writable (multi-master)
    replication_skip_conflict = true,
    memtx_use_mvcc_engine = true,
    read_only = false,

    -- Snapshot settings (256 MB or 1 hour)
    checkpoint_wal_threshold = 268435456,
    checkpoint_interval = 3600,
    checkpoint_count = 2,
})

-- Creating users and granting rights
local ok, err = pcall(function()
    box.schema.user.create('freeswitch', {password = 'P@ssw0rd', if_not_exists = true})
    box.schema.user.grant('freeswitch', 'read,write,execute,create,alter,drop', 'universe', nil, {if_not_exists = true})
    box.schema.user.create('replicator', {password = 'replsecret', if_not_exists = true})
    box.schema.user.grant('replicator', 'replication', nil, nil, {if_not_exists = true})
end)
if not ok then error(err, 2) end

-- The name of the directory with application scripts (for another service, change only this line)
local APP_DIR_NAME = 'app.socket'

-- Automatically loads all .lua files from the specified directory next to the current script.
local fio = require('fio')
local log = require('log')

local script_path = debug.getinfo(1, 'S').source:sub(2)
local base_dir = fio.dirname(fio.abspath(script_path))
local app_dir = fio.pathjoin(base_dir, APP_DIR_NAME)

if fio.path.is_dir(app_dir) then
    local files = fio.glob(fio.pathjoin(app_dir, '*.lua'))
    table.sort(files) -- We load strictly in alphabetical order (01_..., 02_...)

    for _, file in ipairs(files) do
        log.info('Loading app script: %s', file)
        local chunk, load_err = loadfile(file)
        if not chunk then
            log.error('Failed to compile %s: %s', file, load_err)
            error(load_err)
        end
        local run_ok, run_err = pcall(chunk)
        if not run_ok then
            log.error('Failed to execute %s: %s', file, run_err)
            error(run_err)
        end
    end
else
    log.warn('App directory not found or is not a directory: %s', app_dir)
end
```

#### 2.6.2. `/etc/tarantool/app.socket/0001_recovery.lua` — SQL functions

`box.ctl.wait_rw()` waits until the node is read-write, then two SQL functions
are registered (`exports={'SQL'}`, `is_deterministic=true`):

- `get_aleg_bond(metadata)` — returns the b-Leg uuid (from the current
  `signal_bond`, otherwise from `originator`/`originating_leg_uuid` taking
  `transfer_history` into account), or `NULL` if the row is a callee b-Leg.
  This is exactly what the `pairs_*` templates in `<queries>` (§6.2) use to
  link the legs;
- `GET_VAR_TAG(metadata, tag)` — extracts the value of variable `tag` from
  `<variables>` in the metadata (direction, numbers, etc.).

```lua
box.ctl.wait_rw()

-- Registering SQL functions (if needed for direct SQL queries)
box.schema.func.drop('get_aleg_bond', {if_exists = true})
box.schema.func.create('get_aleg_bond', {
    language = 'LUA',
    returns = 'STRING',
    if_not_exists = true,
    body = [[function(xml)
        if type(xml) ~= 'string' then return nil end
        local vars = string.match(xml, '<variables>(.-)</variables>')
        if not vars then return nil end

        -- We check only the current signal_bond (bridge_uuid retains the old value during the transfer)
        local bond = string.match(vars, '<signal_bond>([0-9a-fA-F%-]+)</signal_bond>')
        if bond and #bond ~= 36 then bond = nil end

        local orig = string.match(vars, '<originator>([0-9a-fA-F%-]+)</originator>') or
                     string.match(vars, '<originating_leg_uuid>([0-9a-fA-F%-]+)</originating_leg_uuid>')

        if orig then
            -- If this is a classic b-Leg (originator matches the current interlocutor) -> we filter it out
            if bond and orig == bond then
                return nil
            end
            -- If the call was not transferred (no transfer_history) and there is no active signal_bond -> this is the called b-Leg -> we filter it out
            if not bond and not string.find(vars, '<transfer_history>', 1, true) then
                return nil
            end
        end

        return bond or ''
    end]],
    param_list = {'STRING'},
    exports = {'SQL'},
    is_deterministic = true
})

box.schema.func.drop('GET_VAR_TAG', {if_exists = true})
box.schema.func.create('GET_VAR_TAG', {
    language = 'LUA',
    returns = 'STRING',
    if_not_exists = true,
    body = [[function(xml, tag)
        if type(xml) ~= 'string' or type(tag) ~= 'string' then return nil end
        local vars = string.match(xml, '<variables>(.-)</variables>')
        if not vars then return nil end
        return string.match(vars, '<' .. tag .. '>%s*([^<]-)%s*</' .. tag .. '>')
    end]],
    param_list = {'STRING', 'STRING'},
    exports = {'SQL'},
    is_deterministic = true
})
```

#### 2.6.3. `/etc/tarantool/app.socket/0001_recovery.sql` — test SQL

A verification query: a-Leg/b-Leg pairs from `recovery` where
`get_aleg_bond()` returned a uuid, with direction and numbers decoded via
`GET_VAR_TAG()`. It is used to validate the functions and classify the legs
before a `takeover` run.

```sql
SELECT
    a.uuid AS aleg_uuid,
    GET_VAR_TAG(a.metadata, 'direction') AS aleg_direction,
    GET_VAR_TAG(a.metadata, 'sip_from_user') AS aleg_from,
    GET_VAR_TAG(a.metadata, 'dialed_user') AS aleg_to,
    b.uuid AS bleg_uuid,
    GET_VAR_TAG(b.metadata, 'direction') AS bleg_direction,
    GET_VAR_TAG(b.metadata, 'sip_to_user') AS bleg_to
FROM recovery AS a
LEFT JOIN recovery AS b
    ON get_aleg_bond(a.metadata) = b.uuid
WHERE get_aleg_bond(a.metadata) IS NOT NULL;
```

The passwords in the listings are test-bench ones
(`P@ssw0rd`, `replsecret`); replace them in production.

#### 2.6.4. Alternative: PostgreSQL instead of Tarantool

Everything `mod_tarantool` does (injecting `takeover`/`switchs_uuid`/
`source_switchs_uuid`/`source_local_ip` on `INSERT`, and the
`get_aleg_bond`/`GET_VAR_TAG` SQL functions) can be reproduced on PostgreSQL:

- extra columns — `ALTER TABLE recovery ...`;
- auto-fill on `INSERT` — a `BEFORE INSERT` trigger;
- SQL functions — PL/pgSQL equivalents.

Important: `recovery.metadata` is `text` that holds an XML CDR
([`recovery_sql`](https://github.com/signalwire/freeswitch/blob/v1.11.3/src/switch_core_sqldb.c#L3068-L3076)). The functions therefore
parse the **text** with regular expressions rather than using the `xml` type:
`metadata::xml` is not always safe (unclosed entities, `&` escaping). The
regexp path mirrors the Tarantool version exactly.

**1. Columns.** Base table (created by the core without a PRIMARY KEY):
`runtime_uuid, technology, profile_name, hostname, uuid, metadata`.
Add the fields with the types from
[`tarantool.conf.xml`](https://github.com/omnipbx/mod_tarantool/blob/main/conf/tarantool.conf.xml#L290-L293):

```sql
ALTER TABLE recovery ADD COLUMN IF NOT EXISTS takeover            integer     NOT NULL DEFAULT 0;
ALTER TABLE recovery ADD COLUMN IF NOT EXISTS switchs_uuid        varchar(36) NOT NULL;
ALTER TABLE recovery ADD COLUMN IF NOT EXISTS source_switchs_uuid varchar(36) NOT NULL;
ALTER TABLE recovery ADD COLUMN IF NOT EXISTS source_local_ip     varchar(64) NOT NULL;
```

> Per spec §4.2 `takeover` is `0` normal / `1` claimed / `2` deferred.
> `DEFAULT 1` marks every new row as claimed; if the core auto-re-seed must
> create normal rows, use `DEFAULT 0` (like `<addField value="0">` in
> Tarantool) or reset the value in the trigger/module.

Optionally replace the `mod_tarantool` `<primaryKey>` with a unique index
(spec v2 §4.3 item 1):

```sql
CREATE UNIQUE INDEX IF NOT EXISTS recovery_uuid_hostname_uq ON recovery (uuid, hostname);
```

**2. `BEFORE INSERT` trigger.** The values come from `NEW.metadata` — the same
`text` with the XML CDR; the channel variables `recovery_switchs_uuid` /
`recovery_source_local_ip` live inside its `<variables>` block (the module on
the source puts them there). The trigger parses the metadata with regular
expressions (like the SQL functions below) and fills the columns. `BEFORE
INSERT` runs before the `NOT NULL` checks, so the columns may be `NOT NULL`
without a `DEFAULT`.

A `recovery.metadata` fragment from the test bench:

```xml
<variables>
  ...
  <recovery_switchs_uuid>01a06698-e948-7cae-a40c-7889ba000101</recovery_switchs_uuid>
  <recovery_source_local_ip>192.168.92.102</recovery_source_local_ip>
</variables>
```

```sql
CREATE OR REPLACE FUNCTION recovery_defaults() RETURNS trigger
LANGUAGE plpgsql AS $$
DECLARE
    vars text;
BEGIN
    vars := substring(NEW.metadata from '<variables>([\s\S]*?)</variables>');

    IF vars IS NOT NULL THEN
        NEW.switchs_uuid := COALESCE(
            substring(vars from
                '<recovery_switchs_uuid>\s*([^<]*?)\s*</recovery_switchs_uuid>'),
            NEW.switchs_uuid);

        NEW.source_switchs_uuid := COALESCE(
            substring(vars from
                '<recovery_switchs_uuid>\s*([^<]*?)\s*</recovery_switchs_uuid>'),
            NEW.source_switchs_uuid);

        NEW.source_local_ip := COALESCE(
            substring(vars from
                '<recovery_source_local_ip>\s*([^<]*?)\s*</recovery_source_local_ip>'),
            NEW.source_local_ip);
    END IF;

    RETURN NEW;
END;
$$;

DROP TRIGGER IF EXISTS recovery_defaults_bi ON recovery;
CREATE TRIGGER recovery_defaults_bi
BEFORE INSERT ON recovery
FOR EACH ROW EXECUTE FUNCTION recovery_defaults();
```

Notes:

- GUCs / `set_config` are not needed: both variables are already in `metadata`;
- `switchs_uuid` and `source_switchs_uuid` are filled with the same
  `recovery_switchs_uuid` (standard write: both equal the source node, §4.2);
  a later claim rewrites `switchs_uuid` to the executor node;
- the values are a UUID/IP with no special characters, so URL-encoding in the
  metadata does not affect them;
- if the metadata is empty/broken the columns stay `NULL`, and with `NOT NULL`
  the INSERT fails (deliberate: a row without an owner is useless).

**3. SQL functions (PL/pgSQL).** Lower-case names (PostgreSQL folds unquoted
identifiers to lower case); the `<queries>` templates call `get_aleg_bond(...)`.

```sql
-- b-Leg uuid, or NULL when the row is the callee b-Leg.
CREATE OR REPLACE FUNCTION get_aleg_bond(metadata text)
RETURNS text LANGUAGE plpgsql IMMUTABLE AS $$
DECLARE
    vars text;
    bond text;
    orig text;
BEGIN
    IF metadata IS NULL THEN RETURN NULL; END IF;

    vars := substring(metadata from '<variables>([\s\S]*?)</variables>');
    IF vars IS NULL THEN RETURN NULL; END IF;

    -- only the current signal_bond
    bond := substring(vars from '<signal_bond>([0-9a-fA-F-]+)</signal_bond>');
    IF bond IS NOT NULL AND length(bond) <> 36 THEN bond := NULL; END IF;

    orig := substring(vars from '<originator>([0-9a-fA-F-]+)</originator>');
    IF orig IS NULL THEN
        orig := substring(vars
            from '<originating_leg_uuid>([0-9a-fA-F-]+)</originating_leg_uuid>');
    END IF;

    IF orig IS NOT NULL THEN
        IF bond IS NOT NULL AND orig = bond THEN RETURN NULL; END IF;
        IF bond IS NULL
           AND position('<transfer_history>' in vars) = 0 THEN
            RETURN NULL;
        END IF;
    END IF;

    RETURN COALESCE(bond, '');
END;
$$;

-- Value of variable tag from <variables>.
CREATE OR REPLACE FUNCTION get_var_tag(metadata text, tag text)
RETURNS text LANGUAGE plpgsql IMMUTABLE AS $$
DECLARE
    vars text;
BEGIN
    IF metadata IS NULL OR tag IS NULL THEN RETURN NULL; END IF;

    vars := substring(metadata from '<variables>([\s\S]*?)</variables>');
    IF vars IS NULL THEN RETURN NULL; END IF;

    RETURN substring(vars from ('<' || tag || '>\s*([^<]*?)\s*</' || tag || '>'));
END;
$$;
```

**4. `<queries>` templates.** The templates in
[`handoff_takeover.conf.xml`](https://github.com/omnipbx/mod_handoff_takeover/blob/main/conf/handoff_takeover.conf.xml#L214) are plain
SQL: `${target}`, `${source}`, `${list}`, etc. are substituted by the module,
`get_aleg_bond()` now exists in PostgreSQL too, and `SUM(...) OVER (...)`
(window function) is supported. The only Tarantool-specific bit is `SEQSCAN`,
which `mod_tarantool` injects — it is not in the template text, so no change
is needed for PostgreSQL.

**5. Test query** (analogue of §2.6.3, without `SEQSCAN`):

```sql
SELECT
    a.uuid AS aleg_uuid,
    get_var_tag(a.metadata, 'direction')    AS aleg_direction,
    get_var_tag(a.metadata, 'sip_from_user') AS aleg_from,
    get_var_tag(a.metadata, 'dialed_user')  AS aleg_to,
    b.uuid AS bleg_uuid,
    get_var_tag(b.metadata, 'direction')    AS bleg_direction,
    get_var_tag(b.metadata, 'sip_to_user')  AS bleg_to
FROM recovery AS a
LEFT JOIN recovery AS b
    ON get_aleg_bond(a.metadata) = b.uuid
WHERE get_aleg_bond(a.metadata) IS NOT NULL;
```

Verified against test-bench data
[`handoff_takeover__node02__table_recovery.log`]:
`metadata` is a multi-kilobyte XML CDR, the `takeover/switchs_uuid/
source_switchs_uuid` fields are present, `takeover=0`, and
`switchs_uuid = source_switchs_uuid = <node>`.

**6. Dialplan FreeSWITCH**

```xml
<extension name="recovery">
   <condition>
     <action application="set" data="recovery_switchs_uuid=$${switchs_uuid}"/>
     <action application="set" data="recovery_source_local_ip=$${source_local_ip}"/>
     <action application="export" data="recovery_switchs_uuid=$${switchs_uuid}"/>
     <action application="export" data="recovery_source_local_ip=$${source_local_ip}"/>
   </condition>
</extension>
```

---

## 3. Module layout

| File | Purpose |
|---|---|
| `mod_handoff_takeover.c/.h` | load, API dispatcher, counters, global variables |
| `ht_claim.c/.h` | claim model: `takeover_run/all/quota/selected/one` |
| `ht_sql.c/.h` | external SQL templates: `${param}` substitution, `IN (...)` |
| `ht_config.c/.h` | `handoff_takeover.conf.xml` parser, `<queries>`, limits |
| `ht_template.c/.h` | value templates (`{variables.NAME[REGEX]}`), regexp |
| `ht_recover.c/.h` | metadata rewrite, profile recover pass, cleanup |
| `ht_recovery_recover.c/.h` | targeted recovery pass (core port) |
| `ht_sessions.c/.h` | `session_table` snapshot: `{uuid, media_port, video_port, rtcp_mux, partner}` |
| `ht_ports.c/.h` | port policy: occupancy hash, `ht_ports_choose()`, reserve/release |
| `ht_purge.c/.h` | `ht_uuid_kill()` / `ht_uuid_kill_list()` / `ht_uuid_kill_csv()` / `ht_uuid_kill_all()` + `sessions_purge` subscription |
| `ht_esl.c/.h` | ESL transport to the source node: `esl_connect_timeout`, `api`, CUSTOM event |
| `ht_history.c/.h` | in-memory `list show` history |
| `ht_api.c/.h` | bodies of `help`/`status`/`version`/`list`/`reload` |
| `conf/handoff_takeover.conf.xml` | metadata rewrite policy + `<queries>` |
| `build.sh` | pre-make helper (LOCAL_OBJS) + `--syntax-only` |

---

## 4. Build and install

```bash
# from the FreeSWITCH tree root
./src/mod/omnipbx/mod_handoff_takeover/build.sh
make mod_handoff_takeover
make mod_handoff_takeover-install

# quick syntax check without configure
./src/mod/omnipbx/mod_handoff_takeover/build.sh --syntax-only
```

`build.sh` is mandatory: `modmake.rules` links only `mod_handoff_takeover.c`,
while the helper files (`ht_*.c`) get into the `.so` only via the generated
`LOCAL_OBJS`. Without it you get `undefined symbol` on `dlopen`.

The module is registered in `build/modules.conf.in` and `configure.ac` by the
`0030-handoff_takeover.patch`.

---

## 5. API

```
handoff_takeover takeover <switchs_uuid> [quota]
handoff_takeover takeover retry [<uuid>]
handoff_takeover <uuid> [profile]
handoff_takeover purge <uuid>|<uuid,uuid,...>|all
handoff_takeover status
handoff_takeover list show [json]
handoff_takeover list sessions
handoff_takeover list reset
handoff_takeover reload
handoff_takeover debug on|off
handoff_takeover test <variables>...</variables> <profile ...>...</profile>
handoff_takeover version
handoff_takeover help
```

### 5.1. Examples

```
freeswitch@node02> handoff_takeover takeover 01a06698-...-0101
+OK claimed 12 recovery row(s) from 01a06698-...-0101
  profile internal: claimed=12 rewritten=12 skipped=0 recovered=12 verified=12 cleaned=12
+OK takeover from 01a06698-...-0101: claimed=12 recovered=12 verified=12 cleaned=12 profiles=1 duration=842ms

freeswitch@node02> handoff_takeover <uuid>
+OK uuid <uuid>: owner 01a06698-...-0101
+OK claimed 2 recovery row(s) from 01a06698-...-0101
+OK takeover from ...: claimed=2 recovered=2 verified=2 cleaned=2 profiles=1 duration=120ms

freeswitch@node02> handoff_takeover purge <uuid>
+OK requested=1 found=1 renamed=1 purged=1 timeouts=0 failed=0 cleaned=1 partners=1 marked=0 wait=120ms

freeswitch@node02> handoff_takeover list sessions
+OK 2 local session(s) in session_table (this process only)
uuid                                  local_media_ip:port                       local_video_ip:port                       rtcp-mux  uuid (partner)
8f3c1e40-...-a1b2                    192.168.92.102:16384                      -                                         no        c7d2a901-...-4f10
c7d2a901-...-4f10                    192.168.92.102:16388                      -                                         no        8f3c1e40-...-a1b2

freeswitch@node02> handoff_takeover list sessions
+OK 2 local session(s) in session_table (this process only)
uuid                                  local_media_ip:port                       local_video_ip:port                       rtcp-mux  uuid (partner)
1aae4a8d-...-650f                    (192.168.92.102:21472)                    -                                         -         dc7b4bfb-...-79c3
dc7b4bfb-...-79c3                    (192.168.92.102:22132)                    -                                         -         1aae4a8d-...-650f

freeswitch@node02> handoff_takeover test '<variables><sip_cseq>855</sip_cseq></variables>' '<profile name="internal" direction="outbound" allow-record-route="false"><renames><rename name="sip_cseq" new-name="sip_invite_cseq" increment="+1" url-encode="true"/></renames></profile>'
+OK profile=internal direction=outbound allow-record-route=false rules={renames:1 variables:0 removes:0 adds:0}
<variables>
  <sip_invite_cseq>856</sip_invite_cseq>
</variables>
```

`test` applies a real combination of `<renames>/<variables>/<removes>/<adds>`
to a metadata fragment without touching the config or the database (spec §8.12).

### 5.2. `purge` report

| Field | Meaning |
|---|---|
| `requested` | requested uuid (1 or snapshot size) |
| `found` | how many were actually local |
| `renamed` | `set_uuid` executed |
| `purged` | destroy confirmed |
| `timeouts` | did not wait for the session to leave `session_table` |
| `failed` | `set_uuid`/snapshot errors |
| `cleaned` | how many sessions got the local SQL cleanup |
| `partners` | partner legs marked `suppress_bye` |
| `marked` | marked in phase 1 of `purge all` |
| `wait` | maximum wait, ms |

`purge all` also destroys legitimate local calls — use it only in the
node-return-after-partition scenario. An empty argument is deliberately
forbidden.

### 5.3. `list sessions`

A dump of the **current process's** `session_manager.session_table`: which
sessions the node holds right now, which local ports are occupied and who each
leg is bridged to. Read-only — it claims or kills nothing.

| Column | Meaning |
|---|---|
| `uuid` | session uuid in `session_table` |
| `local_media_ip:port` | bind address (`local_media_ip`) and the reserved port |
| `local_video_ip:port` | the same for video |
| `rtcp-mux` | whether `a=rtcp-mux` is negotiated (`yes`/`no`) |
| `uuid (partner)` | uuid of the bridged partner |

Media column format:

| Output | Meaning |
|---|---|
| `10.0.0.5:16400` | normal mode: bind address, `advertised_media_ip` equals the local one |
| `10.0.0.5:16400->203.0.113.7` | bind on `10.0.0.5`, `203.0.113.7` is published in SDP (NAT / Ext-RTP-IP) |
| `(10.0.0.5:16400)` | `CF_PROXY_MODE`: the port is **reserved**, but media flows directly between the phones (e.g. after `uuid_media off`) |
| `-` | no port allocated at all |

`CF_PROXY_MEDIA` (relay through the node) is printed as a plain `ip:port`,
without parentheses: media really does pass through FreeSWITCH. With
`CF_PROXY_MODE` the `rtcp-mux` column is `-`: RTCP does not go through the node.

Ports are read **always**, including bypass sessions: `uuid_media off` sets
`CF_PROXY_MODE` and regenerates SDP, but does not destroy the RTP socket and
does not release the port — release happens only in `choose_port()` on a
re-selection or in `switch_rtp_destroy`. Therefore `(port)` is a genuinely
occupied port, important for the migration policy.

Partner ports and `rtcp-mux` are not duplicated: the partner leg has its own
row in the same dump (if it lives in this process). If the partner lives in
another process or on another node, only its uuid is known.

`rtcp-mux` is best-effort: there is no public API to `engine->rtcp_mux`, so the
channel variable `rtcp_mux` is used (set by `rtcp-mux-auto-detect`), otherwise
the presence of `a=rtcp-mux` in both `switch_m_sdp` and `switch_r_sdp`.

The snapshot is limited to `HT_SESSION_PORTS_MAX` (4096) sessions; on overflow
the header contains `TRUNCATED`. The `[json]` form is **deliberately absent**:
a truncated JSON array would look valid but be incomplete — the consumer would
have to trust a marker field. Fixed-column text is visibly cut and parsed
line by line.

### 5.4. Calling from another module

```c
switch_stream_handle_t stream = { 0 };
SWITCH_STANDARD_STREAM(stream);
switch_api_execute("handoff_takeover", "purge <uuid>", NULL, &stream);
/* parse stream.data: "+OK requested=1 ..." */
switch_safe_free(stream.data);
```

`switch_api_execute()` requires a non-empty `stream`.

### 5.5. ESL events

The module fires `CUSTOM` events with `handoff_takeover::*` subclasses. The
events are **informational only** — they claim or kill nothing; subscribing to
them does not affect migration. The events relate to takeover, not to `purge`:
`purge` only writes to the log and the command report.

The `schema-version` header is added automatically when any event is created
(`ht_event_create()` locally, `ht_esl_event_create()` for remote ESL events),
so it is present even in events that did not exist when a consumer was written.
Local events use `1`; the chunked network events `sessions_purge` /
`sessions_purge_done` use `2` (batch-id/chunk-index/chunk-total, CSV in body).

Subscription (ESL):

```
event plain CUSTOM handoff_takeover::takeover_done
event plain CUSTOM handoff_takeover::takeover_failed
event plain CUSTOM handoff_takeover::recovery_aborted
event plain CUSTOM handoff_takeover::sessions_purge_done
```

#### 5.5.1. `handoff_takeover::takeover_done`

One event per run — full (`takeover <uuid>`), quota
(`takeover <uuid> <N>`) or single call (`<uuid>`). It is fired **always**, even
if nothing could be migrated (`result=fail`).

| Header | Type | Meaning |
|---|---|---|
| `result` | `ok`/`fail` | `ok` — at least one verified session |
| `target` | node uuid | **who migrates** (`$${switchs_uuid}` of this node) |
| `source` | node uuid | **from whom** (the command argument) |
| `source-switchs-uuid` | node uuid | duplicate of `source`, kept for compatibility |
| `claimed` | number | how many rows were claimed (UPDATE `takeover=1`) |
| `recovered` | number | how many the recovery pass resurrected |
| `verified` | number | how many sessions were actually found alive after the pass |
| `failed` | number | how many claimed rows did not resurrect |
| `uuids` | csv | uuid of **migrated** sessions, comma-separated (empty — none) |
| `failed-uuids` | csv | uuid of **non-migrated** rows, comma-separated (empty — none) |
| `duration-ms` | number | run duration, ms |

`failed-uuids` merges all reasons: deferred (`takeover=2`, no free port),
skipped (`skipped`: broken metadata, no port, `sip_invite_record_route`) and
not resurrected after recovery. The reason is detailed in the WARNING log for
that uuid and in `list show` (the `deferred` counter).

#### 5.5.2. `handoff_takeover::takeover_failed`

An additional event, fired **only** when `failed > 0`. Handy when you need
just the failures without parsing `takeover_done`.

| Header | Meaning |
|---|---|
| `target` | executor node |
| `source` | source node |
| `failed` | number of non-migrated rows |
| `verified` | number of migrated rows |
| `failed-uuids` | uuid of non-migrated rows (csv) |
| `uuids` | uuid of migrated rows (csv) |

#### 5.5.3. `handoff_takeover::recovery_aborted`

Emergency termination of a batch with claim rollback (spec §7.4.7). Fired on a
`session_table` snapshot failure or a recovery-pass SQL error; the rows are
returned to the previous owner (`switchs_uuid = source_switchs_uuid`,
`takeover=0`).

| Header | Meaning |
|---|---|
| `result` | `ok`/`fail` — whether the rollback succeeded |
| `reason` | `snapshot_failed` / `session_table_unavailable` |
| `switchs-uuid` | the node whose claims were returned |

#### 5.5.4. What the installer should listen to

- takeover monitoring: `takeover_done` (`result`, `claimed`, `verified`,
  `failed`, `duration-ms`);
- loss alerts: `takeover_failed` — if `failed > 0`, inspect `failed-uuids`
  (a common cause is an exhausted port pool, fixed by `takeover retry` after
  the ports are released);
- infrastructure alerts: `recovery_aborted` (`reason=snapshot_failed` —
  `session_table` unavailable; `session_table_unavailable` — SQL error);
- "who → to whom" correlation: the `source`/`target` pair.

All three events carry `target`/`source` (except `recovery_aborted`, where
there is a single node — `switchs-uuid`), so they can be joined by time and
node.

#### 5.5.5. `handoff_takeover::sessions_purge` (incoming event)

The source receives it from the target over ESL. The module subscribes to this
event **permanently** — from load to unload: a node does not know in advance
when it will be chosen as a source, so it cannot "subscribe on demand".

The purpose is to kill the live copies of migrated sessions on the source.
Without this the source keeps sending RTP and, on termination, deletes the
recovery row for all nodes.

| Header | Meaning |
|---|---|
| `schema-version` | event schema version (`2` for network events) |
| `target` | `switchs_uuid` of the executor node |
| `source` | `switchs_uuid` of the source node; must match `$${switchs_uuid}` |
| `batch-id` | uuid shared by all chunks of one operation |
| `chunk-index` | 0-based index of this chunk |
| `chunk-total` | number of chunks in the batch |
| body | csv of uuids to kill (≤ `HT_CHUNK_MAX` = 1024, ≤ ~37 KiB) |

A large list is sent in chunks over **one** ESL connection; the schema-1
`uuids` header is still accepted as a fallback. An empty chunk (no uuids but
with batch headers) is valid and gets a `0/0` ack.

Processing:

- `source != $${switchs_uuid}` or `target == self` — the event is ignored
  (DEBUG), `session_table` is not touched;
- otherwise — a two-phase purge over the list (first mark all targets and
  their partners `suppress_bye`/`process_cdr=false`, then kill) in a separate
  thread, so that event delivery is not blocked;
- the result goes to the log: NOTICE on success, WARNING on timeout/error;
- every uuid is classified (`found`/`purged`/`timeout`/`failed`) and the
  outcome is reported in the `sessions_purge_done` reply (§5.5.6).

The event is sent from `takeover` after a successful metadata rewrite and
**before** the recovery pass; if the source is unreachable, migration
continues.

#### 5.5.6. `handoff_takeover::sessions_purge_done`

The source's logical reply to `sessions_purge`. It is sent over the **same**
ESL connection the request arrived on (the target subscribes to this subclass
up front) and is also fired locally on the source; the target re-fires it
locally on receipt. The outcome: an observer sees one uniform ack regardless of
which node reports.

| Header | Meaning |
|---|---|
| `schema-version` | event schema version (`2` for network events) |
| `target` | echo of the request `target` (executor node) |
| `source` | echo of the request `source` (source node) |
| `batch-id` | echo of the request `batch-id` |
| `chunk-index` | echo of the request `chunk-index` |
| `chunk-total` | echo of the request `chunk-total` |
| `result` | `ok` — a real ack from the source; `fail connect` — connect failed; `no response` — connected but no ack within `ack-timeout-ms` |
| `cleaned` | number purged in this chunk (always) |
| `failed` | number not purged in this chunk: absent, rename error or timeout (always) |
| body | with `ack-lists="true"`: `cleaned:<csv>\nfailed:<csv>`; omitted with `false` |

One ack reports one chunk (≤1024 request uuids), so the body lists stay under
~37 KiB, which fits the ESL client packet limit (64 KiB); the lists are
heap-allocated and released after use. With `ack-lists="false"` (§6.3) the
lists are omitted — only the numeric `cleaned`/`failed` counters remain, so the
ack stays small; the target takes the counters from these headers.

The target waits for the ack up to `ack-timeout-ms` (a deadline, not a sleep:
the wait ends as soon as the ack arrives, happy path is one RTT ≈20 ms).
`timeout-ms` bounds only connect, and `retry`/`retry-interval-ms` retry **connect
only**; once connected, a missing ack is not retried — the purge is treated as
not performed (§6.3).

**Real vs synthetic ack.** The normal `sessions_purge_done` is produced by the
source per chunk (`result=ok`); the target re-fires one local ack per chunk with
the same `batch-id`, and a consumer sums the counters by `batch-id`. If the ack
for chunk `i` is missing, chunks `i..N-1` get a **synthetic** ack
(`cleaned=0`, `failed=<chunk size>`) and the connection is closed; a connect
failure makes every chunk `fail connect`:

| `result` | When |
|---|---|
| `ok` | the source answered this chunk with its own `sessions_purge_done` |
| `fail connect` | connect failed after `retry` attempts (or `source_local_ip` is empty) |
| `no response` | connected, but no ack for the chunk within `ack-timeout-ms` |

In both failure cases the target also fires one
`handoff_takeover::source_unreachable` per batch (§5.5.8).

---

#### 5.5.7. Events vs headers matrix

A map for installers and ESL consumers: which header each
`handoff_takeover::*` event carries. `✓` — present, `—` — not used.
`schema-version` is present on every event: it is added centrally
(`ht_event_create()` locally, `ht_esl_event_create()` for the remote event).

| Header | takeover_start | takeover_done | takeover_failed | recovery_aborted | sessions_purge (request) | sessions_purge_done (ack) | source_unreachable | config_reload |
|---|:---:|:---:|:---:|:---:|:---:|:---:|:---:|:---:|
| `schema-version` (string) | `1` | `1` | `1` | `1` | `2` / `1` (failback) | `2` / `1` (failback) | `1` | `1` |
| `result` (string) | `all`/`quota` | `ok`/`fail` | — | `ok`/`fail` | — | `ok`/`fail connect`/`no response` | `fail connect`/`no response` | `ok`/`failed` |
| `reason` (string) | — | — | — | ✓ | — | — | ✓ | — |
| `target` (uuid ²) | ✓ | ✓ | ✓ | — | ✓ | ✓ | ✓ | — |
| `source` (uuid ²) | ✓ | ✓ | ✓ | — | ✓ | ✓ | ✓ | — |
| `source-switchs-uuid` (uuid ²) | ✓ | ✓ | — | — | — | — | — | — |
| `switchs-uuid` (uuid ²) | — | — | — | ✓ | — | — | — | — |
| `claimed` (number) | — | ✓ | — | — | — | — | — | — |
| `recovered` (number) | — | ✓ | — | — | — | — | — | — |
| `verified` (number) | — | ✓ | ✓ | — | — | — | — | — |
| `failed` (number) | — | ✓ | ✓ | — | — | ✓ | — | — |
| `cleaned` (number) | — | — | — | — | — | ✓ | — | — |
| `uuids` (uuids ³) | — | ✓ | ✓ | — | — ⁴ | — | — | — |
| `failed-uuids` (uuids ³) | — | ✓ | ✓ | — | — | — | — | — |
| `duration-ms` (number) | — | ✓ | — | — | — | — | — | — |
| `uuids_cleaned` (uuids ³) | — | — | — | — | — | ✓ ¹ ⁴ | — | — |
| `uuids_failed` (uuids ³) | — | — | — | — | — | ✓ ¹ ⁴ | — | — |
| `batch-id` (uuid ²) | — | — | — | — | ✓ | ✓ | ✓ | — |
| `chunk-index` (number) | — | — | — | — | ✓ | ✓ | — | — |
| `chunk-total` (number) | — | — | — | — | ✓ | ✓ | — | — |
| `host` (string) | — | — | — | — | — | — | ✓ | — |
| `requested` (number) | — | — | — | — | — | — | ✓ | — |
| `event` (string) | — | — | — | — | — | — | ✓ (`handoff_takeover::sessions_purge`) | — |
| `generation` (number) | — | — | — | — | — | — | — | ✓ |
| `profiles` (number) | — | — | — | — | — | — | — | ✓ |
| `changed` (string) | — | — | — | — | — | — | — | ✓ (`true`/`false`) |

¹ only with `ack-lists="true"` (default, §6.3). With `false` the lists are
omitted and only the numeric `cleaned`/`failed` counters remain.

⁴ in schema 2 the `uuids` (request) and `uuids_cleaned`/`uuids_failed` (ack)
lists travel in the event **body** (`switch_event_add_body` / `esl_event_add_body`);
the header form is kept as a schema-1 fallback.

Types:
- ² `uuid` — a single uuid (node/session);
- ³ `uuids` — a comma-separated uuid list;
- `number` — integer;
- `string` — text.

Notes:

- `failed` is a numeric counter in `takeover_done`, `takeover_failed` and
  `sessions_purge_done`; the lists differ: `failed-uuids` (takeover) vs
  `uuids_failed` (ack).
- `uuids` in `sessions_purge` is the **input** purge list; in
  `takeover_done`/`takeover_failed` it lists verified sessions.
- `source-switchs-uuid` in `takeover_done` duplicates `source` (compatibility).
- `switchs-uuid` (hyphenated) exists only in `recovery_aborted` — the local node
  id; do not confuse it with `source-switchs-uuid`.

List size limits:

| Event | Lists | Limit |
|---|---|---|
| `takeover_done` / `takeover_failed` | `uuids`, `failed-uuids` | no explicit cap; bounded by `HT_MAX_ROWS`=4096 per profile × `HT_MAX_PROFILES`=64 |
| `sessions_purge` (one chunk) | `uuids` (body) | `HT_CHUNK_MAX` = `HT_PURGE_MAX_UUIDS` = 1024 |
| `sessions_purge_done` (one chunk) | `uuids_cleaned`, `uuids_failed` (body) | ≤ `HT_UUID_CSV_MAX_UUIDS` = 1024 (both lists combined) |
| whole batch | `batch-id` / `chunk-total` | ≤ `HT_MAX_CHUNKS` = ceil(4096/1024) = 4 |
| local `purge all` (list form) | — | `HT_SESSION_PORTS_MAX` = 4096 |

Where they are produced: `takeover_done`/`takeover_failed` —
[`ht_fire_event()`](ht_claim.c:87); `recovery_aborted` —
[`ht_recovery_recover.c`](ht_recovery_recover.c:111); `sessions_purge` (chunks) —
[`ht_esl_sessions_purge_batch()`](ht_esl.c:691); `sessions_purge_done` —
[`ht_fire_purge_done()`](ht_recover.c:1171) and [`ht_purge_fire_done()`](ht_purge.c:528);
`source_unreachable` — [`ht_fire_source_unreachable()`](ht_recover.c:1221);
`config_reload` — [`ht_api_fire_config_reload()`](ht_api.c:411);
`takeover_start` — [`ht_fire_takeover_start()`](ht_claim.c:164).

#### 5.5.8. `handoff_takeover::source_unreachable`

Fired by the target when `sessions_purge` was not confirmed: connect failed
(`fail connect`) or the connection was up but no ack arrived within
`ack-timeout-ms` (`no response`). It is published together with the synthetic
`sessions_purge_done` (§5.5.6), so the failure is never silent.

| Header | Meaning |
|---|---|
| `schema-version` | event schema version (`1`) |
| `target` | `switchs_uuid` of the executor |
| `source` | `source_switchs_uuid` of the source (may be empty when `no source_local_ip`) |
| `host` | source `host:port` (`:0` when `no source_local_ip`) |
| `reason` | error text (`Connection timed out`, `no source_local_ip`, `no sessions_purge_done ack within N ms`, etc.) |
| `requested` | how many uuids were asked to purge |
| `batch-id` | batch whose ack was not received |
| `event` | `handoff_takeover::sessions_purge` — which request was not confirmed |
| `result` | `fail connect` or `no response` |

It is fired **once per batch** (not per chunk): a timeout on chunk `i` still
completes the remaining chunks synthetically, but the "source unreachable"
signal stays single.

Subscription: `event plain CUSTOM handoff_takeover::source_unreachable`.

#### 5.5.9. `handoff_takeover::config_reload`

Fired after every `handoff_takeover reload` attempt, so an installer can observe
whether the module configuration was applied and which generation is now live.
It is independent of `reloadxml`.

| Header | Meaning |
|---|---|
| `schema-version` | event schema version (`1`) |
| `result` | `ok` — config swapped; `failed` — parse/validation error, previous config kept |
| `generation` | monotonically increasing config generation (`0` on failure) |
| `profiles` | number of `<profile>` blocks in the newly applied config (`0` on failure) |
| `changed` | `true`/`false` — the module file's mtime/size differed from the previous load |

The command output mirrors this: `+OK configuration reloaded (generation=N, ...)`,
then one `profile <name>/<direction> restore-point=<...> allow-record-route=<true|false>`
line per profile (the effective `clone-of`/`re-bridge`/`disable` and the
record-route policy), and it always ends with `xml_reload: ok|warning` — the core
`switch_xml_reload()` now runs on **every** reload so the whole `freeswitch.xml`
hierarchy stays consistent.

Subscription: `event plain CUSTOM handoff_takeover::config_reload`.

#### 5.5.10. `handoff_takeover::takeover_start`

Fired at the very start of a takeover run, so a subscriber (e.g.
`mod_handoff_cluster`) knows the recovery process has begun. It carries no
counters — only the identity of the run.

| Header | Meaning |
|---|---|
| `schema-version` | event schema version (`1`) |
| `result` | `all` — `takeover <src>`; `quota` — `<src> <quota>` |
| `target` | `switchs_uuid` of the executor (this node) |
| `source` | `switchs_uuid` of the source being taken over |
| `source-switchs-uuid` | duplicates `source` (compatibility) |

Emitted from [`ht_fire_takeover_start()`](ht_claim.c:164) at the start of
[`ht_takeover_run()`](ht_claim.c:185) (`result=all`) and
[`ht_takeover_selected()`](ht_claim.c:467) (`result=quota`). An empty quota
selection (`nothing to move`) returns before the start event, so no
`takeover_start` is emitted when there is nothing to recover.

Subscription: `event plain CUSTOM handoff_takeover::takeover_start`.

---

## 6. Configuration

File: `conf/autoload_configs/handoff_takeover.conf.xml` (read directly via
`switch_xml_parse_file`, not via `switch_xml_open_cfg`).

### 6.1. Metadata rewrite policy

```xml
<profiles>
  <profile name="internal" direction="outbound">
    <renames>
      <!-- bump CSeq so the recovery INVITE does not reuse the value the peer saw -->
      <rename name="sip_cseq" new-name="sip_invite_cseq" increment="+1" url-encode="true"/>
    </renames>
    <variables>
      <variable name="sofia_profile_url"
                regexp="^sip:mod_sofia@[^:]+:(\d+)$"
                value="sip:mod_sofia@192.168.92.102:$1"
                url-encode="true"/>
    </variables>
    <removes>
      <remove name="sip_recover_via"/>
      <!-- "rewrite from scratch": removes runs before adds -->
      <remove name="sip_full_route"
              regexp="^<sip:([0-9.]+);lr>$"
              value="<sip:$1;lr>"/>
    </removes>
    <adds>
      <add name="handoff_source" value="{recovery.hostname}"/>
      <add name="sip_full_route" value="<sip:192.168.92.102;lr>"/>
    </adds>
  </profile>
  <profile name="internal" direction="inbound"/>
</profiles>
```

- the block is selected by `(profile_name, direction)`; `direction` is `inbound`/`outbound`;
- application order: `<renames>` → `<variables>` → `<removes>` → `<adds>` (spec §7.8.9);
- `<renames>`: `name` → `new-name`, optionally transforming the value
  (`regexp` + `value`, or a plain `value`); `value` is the NEW value (not a
  comparison), and the source is removed only on a successful write. A
  `sip_invite_record_route` rename requires `allow-record-route="true"`
  (spec §7.6/§7.8.5a);
- `<variables>`: replaces an existing value,
  `target = regexp ? substitute(old, regexp, value) : value`;
- `increment="+N"/"-N"` (optional, in `<variables>`/`<adds>`/`<renames>`):
  added to the computed plain value before `url-encode`; best-effort - a
  non-numeric value or a result outside `[0, 4294967295]` leaves the value
  unchanged (DEBUG `action=increment reason=not-a-number`); on `<remove>` it is
  ignored with a WARNING (spec §7.8.4);
- `<removes>`: ALWAYS, CMP (`value`) and REGEXP (`regexp` + `value`);
- `<adds>`: creates a field from a template `{variables.NAME}`,
  `{variables.NAME[REGEX]}`, `{recovery.FIELD}`; never overwrites an existing one;
- `remove X` + `add X` in one block means "rewrite X from scratch" (delete and
  recreate), unlike `<variables>` which replaces the value in place;
- `url-encode` defaults to **`true`**: the value is stored in metadata
  URL-encoded (`encode()` on write, `decode()` when reading `old`);
  `url-encode="false"` writes/reads it as is and is only safe for values
  without `%` (spec §7.8.6).

Profile attribute `allow-record-route="true|false"` (default `false`) allows
migrating rows with a non-empty `sip_invite_record_route` (a proxy in the
signalling path); when `true`, a NOTICE is logged once per profile. Enable it
only if the proxy is reachable from the new owner (spec §7.6).

Name rules (spec §7.8.7):

- rules are executed in document order; a name may carry several rules
  (dispatch by regexp / fallback) — they are NOT skipped;
- on `load`/`reload` an INFO `additional rule for 'X' (section=…)` is logged;
  `skipped` grows only for protected names;
- `remove X` + `add X` still means "rewrite from scratch" (`<removes>` runs
  before `<adds>`);
- syntax errors (bad `regexp`, `<add>` without `value`, `<rename>` without
  `new-name`, etc.) still disable all rules.

`recovery.metadata` is the CDR carrier: `<adds>` is the only way to carry a CDR
field that is not in metadata; `<removes>` is a destructive operation.

### 6.1.1. Restore point (`restore-point` on `<profile>`)

For a migrated row whose FIRST `<callflow>` was not bridged
(`bridged_time == 0`), the module can resume the dialplan at a later
application instead of replaying the whole `<extension>` (greetings, `answer`,
`set`, `hash`, ...). This is the restore-point step
([`mod_handoff_takeover__restore_point.md`](../../promts/HANDOFF/mod_handoff_takeover__restore_point.md)).

The essence: recovery always starts executing the first `<callflow>` from the
very top of its `<extension>`, so a call that was already past `answer` and the
greetings would replay them after the handover. The restore-point marks an
application inside the extension; the module trims the extension down to that
marker so the resumed session continues from there. `clone-of` performs this by
cloning the first `<callflow>` into a trimmed copy placed first, while
`re-bridge` is the fallback used when a restore-point marker cannot be applied —
it leaves the extension intact but drops the bridge bond so the call is
re-bridged instead of resumed.

Enable it per profile (the attribute is mandatory):

```xml
<profile name="internal" direction="inbound"
         restore-point="disable|clone-of|re-bridge|clone-of,re-bridge">
```

| Value | clone_of | re_bridge | Effect |
|---|:---:|:---:|---|
| `disable` (or absent) | — | — | step off |
| `clone-of` | ✓ | — | resume from the restore point: clone the first `<callflow>` into a trimmed copy (up to and including the marker) placed first; the clone always drops `origination`/`originatee` (i.e. is re-bridged) |
| `re-bridge` | — | ✓ | drop `origination`/`originatee` in the first `<callflow>` when the restore-point validation does not pass (no marker / invalid marker) |
| `clone-of,re-bridge` | ✓ | ✓ | both |

Anchor: the LAST `<application app_name="set" app_data="HT-RESTORE-POINT=true">`
that lies ABOVE the `last_executed="true"` boundary in the first callflow's
`<extension>`; the value MUST be exactly `true` (case-insensitive). The core
marks its current execution cursor with `last_executed="true"`, so a marker at
or below that boundary is ignored (its time has not come); if no boundary is
present at all, the anchor is invalid and the step is not applied. Everything
before the anchor is removed; the anchor itself is kept. Unknown tokens produce
a WARNING and are ignored; `disable` has priority.

When the step runs it also drops `signal_bond`/`originate_signal_bond` (and
`bridge_to`/`last_bridge_to`) from `<variables>` — otherwise the core sets
`CF_RECOVERING_BRIDGE` and the extension is not executed. With `clone-of` the
clone is placed FIRST among `<callflow>`, carries `clone-of` = the original
`unique-id` and `profile_index = original.profile_index + 1`. A row with
`bridged_time > 0` is left untouched (normal re-bridge).

Independently of this step, the stock `sofia recover` dialplan usually contains
`<action application="set" data="recovery_skip_announcement_type_applications=true"/>`.
That core variable makes recovery skip announcement-type applications in the
resumed extension — `<action application="speak" .../>`,
`<action application="playback" .../>`, `<action application="gentones" .../>`
and `<action application="say" .../>`. It complements the restore-point: it
suppresses re-played prompts even without a marker.

### 6.2. `<queries>` section (external SQL)

Only `SELECT`s returning `uuid` + `profile_name`; the `UPDATE` is generated in
C. Mandatory substitutions: `${technology}`, `${runtime_uuid}`, `${list}`.
Queries: `source_by_uuid`, `pairs_uuid`, `pairs_uuid_profile`, `pairs_limit`,
`update_base`, `update_tail`.

Tarantool restrictions taken into account in the config:

- `WITH` — only at the start of a statement; CTEs are replaced with derived
  tables;
- `OUT` — a reserved word (the external alias is `sel`);
- `SEQSCAN` is injected by mod_tarantool for 3.2+ (stock behaviour).

Limits (`mod_handoff_takeover.h`): `HT_SQL_MAX_IN_UUIDS 1000`,
`HT_MAX_ROWS 4096`, `HT_SQL_MAX_LEN 64 KiB`.

### 6.3. ESL transport (migration from a live source)

The connector's purpose is to hand the source node a command to **purge the
live copies of migrated sessions from memory**. The target does this after a
successful metadata rewrite and before the recovery pass: **otherwise the source
keeps sending RTP** and, when its copy terminates, deletes the `recovery` row on
every node. The request is not an `api` command but an ESL CUSTOM event: the
module on the source subscribes to it permanently (from `load` to `unload`), so
the target can send the event at any moment without knowing in advance which
node will be chosen as the source.

```xml
<settings>
  <esl user="" password="ClueCon" port="8021" timeout-ms="3000"
       retry="0" retry-interval-ms="1000" ack-timeout-ms="1000"
       ack-lists="true"/>
</settings>
```

| Attribute | Default | Meaning |
|---|---|---|
| `user` | `""` | empty → `NULL` (stock `mod_event_socket` — password only) |
| `password` | `ClueCon` | ESL password |
| `port` | `8021` | source ESL port |
| `timeout-ms` | `3000` | **connect** deadline only (not the ack wait) |
| `retry` | `0` | extra **connect** attempts, `0..5` |
| `retry-interval-ms` | `1000` | pause between connect attempts, ms, `100..5000` |
| `ack-timeout-ms` | `1000` | `sessions_purge_done` ack deadline, ms, `100..3000` |
| `ack-lists` | `true` | `true` — include `uuids_cleaned`/`uuids_failed` in the ack; `false` — numeric `cleaned`/`failed` only (small event) |

The three timeouts are independent:

- `timeout-ms` bounds only ESL connection establishment;
- `retry`/`retry-interval-ms` retry **connect only**; once connected, a missing ack
  is not retried — the source did not answer within the deadline, so the purge
  is treated as not performed;
- `ack-timeout-ms` is an ack deadline, **not** a sleep: the wait ends as soon as
  the ack arrives (happy path is one RTT, ≈20 ms); without a reply it waits
  exactly `ack-timeout-ms`, after which the purge is treated as not performed
  and the takeover continues.

The host is not configured: it is taken from `recovery.source_local_ip`. The
field is populated on the source node by `mod_tarantool`:

```xml
<addField>
  <param table="recovery" field="source_local_ip" type="varchar(64)"
         isNull="false" value="$${esl_ip}" in-line="true"/>
</addField>
```

`$${esl_ip}` is a global variable with the node address reachable over ESL
(`vars.xml`). It must be global: `in-line` resolves it via
`switch_core_get_variable`, so the channel variable `local_media_ip` will not
work. If `source_local_ip` is empty (old rows or the table migration was not
performed), the source purge is skipped with a WARNING.

#### 6.3.1. `handoff_takeover::sessions_purge` event

The event is produced by the target's ESL connector
(`ht_esl_sessions_purge_batch()` in `ht_esl.c`):
`esl_event_create_subclass(ESL_EVENT_CUSTOM, "handoff_takeover::sessions_purge")`
+ `esl_sendevent()`. A large list is sent in `HT_CHUNK_MAX` (1024) sized chunks
over one connection; the schema-1 `uuids` header is still accepted as a
fallback. The source receives it via `switch_event_bind_removable()`
(class `SWITCH_EVENT_CUSTOM`, subclass `handoff_takeover::sessions_purge`); the
handler is `ht_on_sessions_purge()` in `ht_purge.c`; the subscription lives
from `load` to `unload`. Before sending, the target subscribes to
`sessions_purge_done` and waits for the ack of each chunk on the same
connection (§5.5.6).

| Header | Mandatory | Meaning |
|---|---|---|
| `schema-version` | yes | `2` for network events |
| `target` | yes | `$${switchs_uuid}` of the executor node; `target == self` → the event is ignored |
| `source` | yes | `$${switchs_uuid}` of the source node; must match the local one, otherwise the event is ignored (DEBUG) |
| `batch-id` | yes | uuid shared by all chunks of one operation |
| `chunk-index` | yes | 0-based chunk index |
| `chunk-total` | yes | number of chunks in the batch |
| body | yes | csv of session uuids to purge (≤1024); empty body with batch headers is a valid empty chunk |

Processing: a two-phase purge over the list in a separate detached thread
(first mark all targets and their partners `suppress_bye`/`process_cdr=false`,
then kill), so that event delivery is not blocked. The result is logged:
NOTICE `sessions_purge from <target>: batch=<id> chunk=<i>/<N> requested=… purged=… result=Ok`,
or WARNING on timeout/error. The source then fires `sessions_purge_done`
(body `cleaned:<csv>\nfailed:<csv>`) — over the same connection and locally.

Subscription for an external observer (ESL):

```
event plain CUSTOM handoff_takeover::sessions_purge
event plain CUSTOM handoff_takeover::sessions_purge_done
```

Requirements: `event_socket` listens on a management address reachable from the
target; ACL/password are mandatory (otherwise unauthorized session teardown is
possible). The ESL client is compiled into the module (as in `mod_hash`), so
there is no dependency on `mod_esl`.

---

## 7. Diagnostics

| What | How |
|---|---|
| Counters | `handoff_takeover status` |
| History | `handoff_takeover list show [json]` |
| ESL events | `handoff_takeover::takeover_done` / `::takeover_failed` / `::recovery_aborted` / `::sessions_purge` / `::sessions_purge_done` — fields and subscription in §5.5 |
| ESL transport | `sessions_purge to <host>: purged=… failed=…` / `… failed (<err>)` / `sessions_purge from … result=Ok\|Failed` |
| DEBUG rewrite log | `handoff_takeover debug on` |
| Core logs | `[CRIT] Duplicate UUID!` — a local duplicate was not purged |
| Module logs | `purge-all requested`, `cannot purge local ghost`, `row … was not resurrected` |

### 7.1. Log levels

| Event | Level |
|---|---|
| `purge-all requested, N local session(s)` | NOTICE |
| partner marked `suppress_bye` | DEBUG (`HT_DEBUG`) |
| session purged / timeout | DEBUG + report fields |
| ghost could not be purged before recover | ERROR |
| row not resurrected | WARNING |
| `profile <p> ports: checked=… kept=… remapped=… conflicts=… batch_hits=… failed=… db_dups=…` (per-profile summary) | NOTICE |
| `uuid=<u> port=<ip>:<port> busy (<hash\|rtcp\|probe>), remapping` (duplicate `ip:port`) | NOTICE |
| `uuid=<u> port=<ip>:<old> -> <ip>:<new> remapped` (port replaced) | NOTICE |
| `uuid=<u> port=<ip>:0 (no port in metadata) -> <ip>:<new> assigned` | NOTICE |
| `port … action=keep` | DEBUG (`HT_DEBUG`, noisy) |
| `profile <p>: N port(s) kept without an allocator reservation (risk R14)` | WARNING |
| `profile <p>: N row(s) deferred (takeover=2), M port request(s) failed` | WARNING |
| `session snapshot failed, aborting the batch` | ERROR + `recovery_aborted` |
| `no RTP ports available on <ip>` | ERROR (row → `takeover=2`) |
| `subscribed to handoff_takeover::sessions_purge` | NOTICE (at load) |
| `sessions_purge sent to <ip>:<port>: <csv>` | NOTICE |
| `sessions_purge to <ip>:<port> failed (<err>); the source keeps its sessions, continuing` | WARNING |
| `sessions_purge ignored: source=… self=…` / `target==self` | DEBUG (`HT_DEBUG`) |
| `sessions_purge from <target>: requested=… purged=… result=Ok\|Failed` | NOTICE / WARNING |
| `profile <p>: no source_local_ip, cannot ask the source to purge N session(s)` | WARNING |

A note on the WARNING `N port(s) kept without an allocator reservation (risk R14)`:
with `policy="check"` the ports from metadata that are deemed free by the
snapshot and probe are **kept as is**, but are not reserved in the core per-IP
allocator (`switch_rtp_request_port()` is not called). On a subsequent
`choose_port()` for a new session the core may hand out the same number,
because the allocator considers it free; recovery applies `local_media_port`
literally and does not touch the allocator. This is best-effort: there is no
conflict right now (`conflicts=0`), but there is no guarantee for the future.
It is eliminated by `policy="remap"` (every port is taken via the allocator);
`rtp-port-usage-robustness=true` reduces the probability; the full solution is
an API to reserve a specific port (backlog).

### 7.2. Typical problems

| Symptom | Cause | Fix |
|---|---|---|
| `[CRIT] Duplicate UUID!` | a local copy was not purged | update the module (it has `purge`) or run `purge <uuid>` manually |
| CDR for a purged leg is still emitted | the platform builds CDR from the ESL event `CHANNEL_HANGUP_COMPLETE` or via the `reporting` hook, not a CDR module | filter by `variable_process_cdr=false` in the event; CDR modules invoked in REPORTING are not run when `process_cdr=false`. `force_process_cdr=false` will not help — it is read inside the module and only enables the b-leg |
| the call ends with a BYE during `purge` | no `mod_sofia` patch (`suppress_bye`) | apply `0030-handoff_takeover.patch`, rebuild |
| media "disappeared" after takeover, `PROXY AUDIO RTP` with a busy port in the log | `policy="skip"` or `keep`, and the port is taken by an external process | `policy="check"` + `probe="true"`; on recurrence — `policy="remap"` |
| WARNING `N port(s) kept without an allocator reservation (risk R14)` | `policy="check"` kept the ports but did not reserve them in the core allocator | stock `check` behaviour; to eliminate — `policy="remap"` (the port changes) or `rtp-port-usage-robustness=true` |
| `deferred (takeover=2)` keeps growing in `list show` | the port pool is exhausted or the session snapshot is unavailable | release ports (`uuid_kill` dead sessions), then `takeover retry` |
| `-ERR uuid list: statement is too long` | quota > `HT_SQL_MAX_IN_UUIDS` (1000) | reduce the quota (batching is backlog) |
| `-ERR single-call takeover needs <queries>` | the config has no `<queries>` section | add the section |
| `-ERR uuid … not found in recovery` | no row, or `technology != sofia` | check `select * from recovery` |
| `-ERR uuid … is already owned by this node` | takeover onto itself | stock refusal |
| `-ERR no switchs_uuid on this node` | `$${switchs_uuid}` is not set | set it in `vars.xml` |

---

## 8. Limitations

| Limitation | Value | Workaround |
|---|---|---|
| `HT_SQL_MAX_IN_UUIDS` | 1000 uuids in one `IN (...)` | reduce the quota; batching is backlog |
| `HT_MAX_ROWS` | 4096 rows per pass | a repeated `takeover` picks up the rest |
| Port policy | `keep` does not mark the port in the allocator (best-effort): a delayed collision is possible | `policy="remap"`; `rtp-port-usage-robustness=true`; an API to "reserve a specific port" is backlog |
| Mode B (cross-wire) | not implemented | backlog |
| Orphan scheduler | not implemented | manual `purge all` / Stage 4 |
| `purge all` | also destroys legitimate calls | use only when a node returns after a partition |
| Shared DB + split-brain | the core `CHANNEL_UUID`/`CHANNEL_DESTROY` update `channels`/`calls` **without** `hostname`: a rename/delete on one node affects the other node's row. The only core change is the owner-scoped `recovery` untrack delete (§2.1, `0030-handoff_takeover.patch`); `channels`/`calls` stay stock | `purge` cleans its own rows by `hostname`, but stock core events are global; in split-brain do not rely on `channels`/`calls`, the source of truth is `recovery` + `list sessions` |

### 8.1. Out of scope

- cluster arbitration (who migrates) — `mod_handoff_cluster`;
- RE-INVITE rejection — `mod_sofia` terminates such a session itself;
- CDR writing — built from the surviving session on hangup; for legs purged by
  `purge` the CDR is suppressed (`process_cdr=false`);
- terminal TLS pinning, Record-Route through the source — operational test-bench
  checks.

---

## 9. Verified on the test bench

Test bench: FreeSWITCH **v1.11.3**; the system database (Core DB) is
[`mod_tarantool`](https://github.com/omnipbx/mod_tarantool) on top of Tarantool.

| Scenario | Result |
|---|---|
| `takeover <src>` / `<uuid>` | migration works |
| `purge <a-Leg>` / `<b-Leg>` | both legs without a BYE; no CDR for them (`process_cdr=false`) |
| `purge all` | all sessions without a BYE, NOTICE in the log, CDR modules not invoked |
| reverse takeover node01 → node02 → node01 | no `Duplicate UUID`, the `recovery` row survives |
| `takeover <src>` and `<uuid>` without manual `suppress_bye` | `session_table` is cleaned, migration works both ways |

The full regression is in spec §15.2 (scenarios 1–51).

---

## 10. License and author

**License**: Mozilla Public License 2.0.

**Author**: Filippov Anatoliy <error.email@mail.ru>

The module is derived from FreeSWITCH
(FreeSWITCH Modular Media Switching Software Library / Soft-Switch Application)
and uses its API (`switch_core_recovery_*` from
[`switch_core_sqldb.c`](https://github.com/signalwire/freeswitch/tree/v1.11.3/src/switch_core_sqldb.c), the `mod_sofia` recovery
mechanism, `switch_rtp_request_port()` from
[`switch_core_port_allocator.c`](https://github.com/signalwire/freeswitch/tree/v1.11.3/src/switch_core_port_allocator.c), the ESL
library from `libs/esl`), but contains no code of other modules.
