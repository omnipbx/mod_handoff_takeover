# mod_handoff_takeover

**🌐 [English](README.md) | [Русский](README_ru.md)**

Адресный перенос SIP-сессий FreeSWITCH между узлами HA через штатный механизм
sofia recovery. Модуль заявляет (`claim`) строки таблицы `recovery`, переписывает
`recovery.metadata`, гасит локальные «призраки» и поднимает сессии на своём узле.

- Версия: `1.1.0`
- Родственный модуль: `mod_handoff_cluster` (кластерное ядро, Этап 1)
- Происхождение идей: [`borikinternet/mod_demo_ai`](https://github.com/borikinternet/mod_demo_ai)
  (мастер-класс Dmitriy Borisov, 2026) — см. §1.3 об истории v0 → v1

---

## 1. Что делает модуль

| Операция | Команда | Результат |
|---|---|---|
| Полный перенос с узла | `takeover <switchs_uuid>` | все заявленные строки профилей источника поднимаются здесь |
| Перенос по квоте | `takeover <switchs_uuid> <quota>` | детерминированный набор звонков (квота считается по сессиям) |
| Один звонок | `<uuid> [profile]` | запрошенная нога и её peer |
| Тихое гашение | `purge <uuid>\|all` | локальные сессии завершаются без BYE |
| Возврат отложенных | `takeover retry [<uuid>]` | строки `takeover=2` (не хватило порта) снова в очереди |
| Диагностика | `status`, `list show [json]`, `list sessions`, `debug on\|off` | счётчики, история, живой `session_table`, DEBUG-лог переписи |

### 1.1. Схема переноса

```mermaid
flowchart LR
    A["claim<br/>recovery.switchs_uuid := me<br/>takeover := 1"] --> B["rewrite metadata<br/>variables / adds / removes"]
    B --> P["port policy<br/>check: keep / remap"]
    P --> C{"локальный дубль<br/>locate(uuid)?"}
    C -->|есть| D["purge<br/>rename → suppress_bye → hangup → wait"]
    C -->|нет| E["sofia recovery"]
    D --> E
    E --> F["verify<br/>locate(uuid)"]
    F --> G["DELETE recovery<br/>cleanup channels/calls"]
```

### 1.2. Почему нужен `purge`

После переноса на узле-источнике остаётся живая копия сессии в
`session_manager.session_table`. При обратном переносе ядро отвечает
`[CRIT] Duplicate UUID!` ([`switch_core_session.c:2414`](https://github.com/signalwire/freeswitch/tree/v1.11.3/src/switch_core_session.c#L2414)).

`purge` освобождает uuid **без сигнализации абоненту**:

1. генерируется временный uuid (36 символов, гарантированно свободный);
2. `suppress_bye=true` **и** `process_cdr=false` ставятся на сессию
   **и на её bridged-партнёра**;
3. локальные следы старого uuid удаляются: `channels`, `calls`, `sip_dialogs`
   — строго по `hostname=<switch_core_get_switchname()>`;
4. `switch_core_session_set_uuid(old → tmp)`;
5. `switch_channel_hangup(tmp)` + ожидание исчезновения из `session_table`.

`process_cdr=false` — это штатный ключ ядра
([`SWITCH_PROCESS_CDR_VARIABLE`](https://github.com/signalwire/freeswitch/tree/v1.11.3/src/include/switch_types.h#L179)):
в `switch_core_session_reporting_state()` он выставляет `do_extra_handlers=0`
([`switch_core_state_machine.c:876–908`](https://github.com/signalwire/freeswitch/tree/v1.11.3/src/switch_core_state_machine.c#L876-L908)),
поэтому CDR-модули для погашенных ног не вызываются и на платформу не уходит
CDR по «мёртвой» копии звонка. Событие `CHANNEL_HANGUP_COMPLETE` при этом
всё равно фаерится и несёт `variable_process_cdr=false` — по нему платформа
может отфильтровать запись, если строит CDR из ESL.

`force_process_cdr` для этого не нужен и не помогает: это не глобальный
выключатель, а внутренний ключ CDR-модуля «писать ли b-leg при `log-b=false`»
([`mod_json_cdr.c:455–460`](https://github.com/signalwire/freeswitch/tree/v1.11.3/src/mod/event_handlers/mod_json_cdr/mod_json_cdr.c#L455-L460)),
и читается он **внутри** `my_on_reporting()`, который при `process_cdr=false`
вообще не вызывается. По той же причине `process_cdr=false` не отключает
`reporting`-хук (`SWITCH_API_REPORTING_HOOK_VARIABLE`,
[`switch_core_state_machine.c:934`](https://github.com/signalwire/freeswitch/tree/v1.11.3/src/switch_core_state_machine.c#L934)) —
он выполняется вне `do_extra_handlers`.

Переименование перед hangup обязательно: `switch_core_recovery_untrack(force)`
на hangup выполняет `delete from recovery where uuid=<uuid сессии>`
([`switch_core_sqldb.c:3401`](https://github.com/signalwire/freeswitch/tree/v1.11.3/src/switch_core_sqldb.c#L3401)) **без**
`hostname`/`runtime_uuid`, то есть на всех узлах. Погасив исходный uuid, мы
уничтожили бы квитанцию, по которой выполняется перенос.

### 1.3. История версий: почему v1

**Версия 0.x** основывалась на идеях из
[`borikinternet/mod_demo_ai`](https://github.com/borikinternet/mod_demo_ai)
(мастер-класс Dmitriy Borisov, 2026): пер-сессионный перенос через sofia
recovery с «удержанием» вызова (hold-technology) и ручной развязкой каждой
ноги. Подход:

- пер-сессионная логика не масштабируется на массовый перенос узла и квоту;
- нет модели владения строкой (claim/fencing) — после падения исполнителя
  заявки не отличить от «чужих», split-brain не разрешается;
- удержание зависит от сценария вызова (активный звонок) и не покрывает
  остальные топологии;
- локальные «призраки» сессий на источнике приводят к `Duplicate UUID!`
  при обратном переносе;
- логика рассеяна по обработчикам вызова, а не сосредоточена в одной
  транзакции «заявить → переписать → поднять → подтвердить».

**Версия 1.x** реструктурирована вокруг **штатного `sofia recover`**:
квитанция переноса — строка таблицы `recovery` (её пишет сам sofia при
`track_calls`), а модуль добавляет поверх неё гибкую логику переноса:

- claim-модель в самой `recovery` (`takeover`, `switchs_uuid`) — владелец
  строки виден в БД, осиротевшие заявки пере-заявляются;
- режимы полного переноса, по квоте и адресный `<uuid> [profile]`
  (набор считает SQL из `<queries>`);
- перепись `recovery.metadata` (медиа-адреса и CDR-поля) до восстановления;
- `purge` — тихое гашение локальных дублей без BYE, чтобы квитанция
  `recovery` выжила;
- единый конвейер и отчётность (`status`, `list show`, `list sessions`).

**1.1.0** добавляет политику портов (§2.5): проверка `ip:port` по живому
`session_table` и замена через штатный аллокатор ядра
(`switch_rtp_request_port()`), отложенные строки `takeover=2` и команда
`takeover retry`. Правок ядра не требует.

Так «сырая» идея демо-модуля превратилась в универсальный механизм,
работающий на штатном recovery-движке FreeSWITCH.

---

## 2. Требования

### 2.1. Патч ядра: `suppress_bye` в `mod_sofia` + owner scoping в `switch_core_sqldb.c`

Модулю нужен **один** патч ядра, приложенный в
[`src/mod/applications/mod_handoff_takeover/patch/0030-handoff_takeover.patch`](patch/0030-handoff_takeover.patch)
(ставится как `debian/patches/0030-handoff_takeover.patch`). В нём две
независимые правки:

1. **`suppress_bye` в `mod_sofia`** — тихое гашение призрачной ноги (ниже);
2. **owner scoping в `switch_core_sqldb.c`** — `switch_core_recovery_untrack()`
   не должен удалять строку `recovery`, уже заклеймленную другой нодой (конец
   раздела).

Применить перед сборкой, из корня дерева FreeSWITCH:

```bash
patch -p1 < src/mod/applications/mod_handoff_takeover/patch/0030-handoff_takeover.patch
# deb-пакет: dpkg-buildpackage применяет debian/patches/* автоматически
```

Первая правка — в `sofia_on_hangup()`
([`mod_sofia.c:433`](https://github.com/signalwire/freeswitch/tree/v1.11.3/src/mod/endpoints/mod_sofia/mod_sofia.c#L433), ориентир —
[upstream v1.11.3, строка 433](https://github.com/signalwire/freeswitch/blob/v1.11.3/src/mod/endpoints/mod_sofia/mod_sofia.c#L433)):
сразу после `switch_mutex_lock(tech_pvt->sofia_mutex)` и **до** веток
`kick`/BYE/CANCEL/refuse добавлено:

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

Механика — **redirect в discard-sink**, а не подавление BYE:

- `NUTAG_PROXY("sip:127.0.0.1:9;transport=udp")` переопределяет маршрут
  исходящего in-dialog `BYE` на локальный UDP-порт 9 (discard). Request-URI
  остаётся клиентским, но пакет уходит в sink — клиент BYE не видит
  (в tcpdump: `send ... to udp/[127.0.0.1]:9`);
- `NUTAG_SESSION_TIMER(0)` отключает RFC4028 на «призрачной» ноге. Без него по
  `session-timeout` профиля nua отправил бы `BYE` с `Reason: 408`;
- диалог завершается штатно (после истечения BYE-транзакции, ~32 с), handle
  освобождается — утечки и остаточных BYE при рестарте/reload нет.

Почему не другие варианты (проверено на стенде):

| Вариант | Результат |
|---|---|
| `TFLAG_BYE` (патч v2) | `nua_bye()` пропущен, но handle остаётся в `ready`: через `session-timeout` nua сам шлёт `BYE 408` с ретрансмиссиями, а при `nua_destroy()` на shutdown/reload — массовый BYE, клиент отвечает `481` |
| `nua_handle_destroy()` | на активном диалоге destroy сам отправляет BYE (`ready → terminating`) — клиент получает BYE сразу |
| `NUTAG_CALLSTATE(terminated)` | тег асинхронный/get-only, до destroy не применяется; handle утекает |
| sink-redirect (текущий) | BYE только на `127.0.0.1:9`, 408 нет, handle освобождается |

Партнёрскую ногу это не отменяет: `tech_pvt->kick`
([`mod_sofia.c:482`](https://github.com/signalwire/freeswitch/tree/v1.11.3/src/mod/endpoints/mod_sofia/mod_sofia.c#L482)) выполняется
всегда и гасит партнёра через `switch_channel_hangup()`. Тихо — только если на
партнёре заранее выставлен `suppress_bye` (это делает
`ht_purge_suppress_partner()`); тогда его собственный `sofia_on_hangup()`
перенаправит BYE в sink.

**Без патча `purge` завершает звонок с BYE.**

Вторая правка — в `switch_core_recovery_untrack()`
([`switch_core_sqldb.c:3377`](https://github.com/signalwire/freeswitch/tree/v1.11.3/src/switch_core_sqldb.c#L3377),
ориентир — [upstream v1.11.3](https://github.com/signalwire/freeswitch/blob/v1.11.3/src/switch_core_sqldb.c)).
Ветка `force` удаляла строку `recovery` только по `uuid`:

```c
sql = switch_mprintf("delete from recovery where uuid='%q'",
                     switch_core_session_get_uuid(session));
```

Таблица `recovery` — общая на весь кластер (Tarantool multi-master), и
`mod_tarantool` инжектит ноду-владельца в каждый `INSERT`
(`$${switchs_uuid}`, `tarantool.conf.xml` `<addField>`). Удаление только по
`uuid` позволяло teardown сессии на ноде снести строку, уже заклеймленную
другой нодой (`switchs_uuid != эта нода`), из-за чего адресный перенос терял
её — в прогоне node08→node04 b-leg сбриджованного звонка не возродился на
цели, т.к. его строка исчезла до recover-`SELECT`. Патч ограничивает удаление
владельцем:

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

Если идентификатор узла не задан, сохраняется прежняя форма только по `uuid`
(худший исход — строка останется, но чужая строка не удалится). С обеими
правками recovery и purge больше не конфликтуют между нодами; остаточные
замечания по общей БД — в §8.

### 2.2. Глобальная переменная `$${switchs_uuid}`

Идентификатор узла; задаётся в `vars.xml`. Без него `load` пишет CRIT, а все
команды переноса возвращают `-ERR no switchs_uuid on this node`.

### 2.3. `mod_tarantool`: колонки claim и ESL

В `recovery` должны существовать четыре колонки — они добавляются декларативно
секцией `<addField>` в `tarantool.conf.xml`. **Первые три обязательны для
claim:** без любой из них модуль не сможет ни заявить строку, ни отобрать её по
владельцу, ни построить отчёт. `source_local_ip` нужна для cross-node `purge`
источника (§6.3): без неё перенос работает, но источник не получает команду
погасить свои сессии.

| Колонка | Обязательность | Смысл |
|---|---|---|
| `takeover` | обязательна | флаг заявки: `1` — заявлено и участвует в переносе; `2` — заявлено, но не восстановлено (нет свободного порта), ждёт `takeover retry`; `0`/NULL — не заявлено |
| `switchs_uuid` | обязательна | **текущий владелец** строки — узел-исполнитель; по этому полю идёт отбор (`takeover <switchs_uuid>`) и защита от повторного захвата (`runtime_uuid != ${runtime_uuid}`) |
| `source_switchs_uuid` | обязательна | **предыдущий владелец**: claim переписывает его из `switchs_uuid` перед сменой владельца. Адрес возврата при откате батча; в шаблонах `{recovery.source_switchs_uuid}` — «узел, у которого забрали» |
| `source_local_ip` | для cross-node purge | ESL-адрес узла-источника (`$${esl_ip}`, `varchar(64)`): host, по которому target отправляет `sessions_purge` (§5.5.5, §6.3). Заполняется на источнике через `<addField ... in-line="true"/>` |

`switchs_uuid` меняется при каждом claim; `source_switchs_uuid` хранит
предыдущего владельца (историческое происхождение после первого переноса
теряется).

### 2.4. (обязательно) `rtp-port-usage-robustness=true`

В `switch.conf`. Без этого флага порт-аллокатор выдаёт порты без реальной
проверки `bind()`, поэтому `switch_rtp_request_port()` может вернуть порт,
занятый внешним процессом, и `keep`-политика теряет смысл.

### 2.5. Политика портов

`local_media_port` из metadata применяется ядром буквально
([`switch_core_media.c:14126`](https://github.com/signalwire/freeswitch/tree/v1.11.3/src/switch_core_media.c#L14126)), а bind
идёт с `SO_REUSEADDR` — конфликт не диагностируется. Модуль проверяет и при
необходимости заменяет порт **в шаге переписи `local_media_ip`**, до recovery:

- хеш занятости строится из живого `session_table` этого процесса
  (`ht_sessions_snapshot()`), ключ `ip:port` + `ip:port+1` при отсутствии
  `rtcp-mux`;
- конфликт или `port=0` → новый порт через `switch_rtp_request_port()`
  (тот же вызов, что у ядра в `choose_port`), порт помечается в аллокаторе;
- свободен → порт сохраняется (`keep`, best-effort; см. §8);
- порт не выдан → строка помечается `takeover=2` и ждёт `takeover retry`.

Настройка в `handoff_takeover.conf.xml`:

```xml
<settings>
  <ports policy="check" probe="true"/>  <!-- check | remap | skip -->
</settings>
```

`check` — по умолчанию; `remap` — всегда новый порт; `skip` — не трогать.
`probe="true"` добавляет bind без `SO_REUSEADDR` перед `keep`.
Правок ядра не требуется.

### 2.6. Сервис Tarantool (multi-master)

Стенд использует Tarantool как системную БД FreeSWITCH (через `mod_tarantool`)
в режиме **multi-master**: каждый из 8 узлов (`tnt01…tnt08`) доступен на
запись, конфликты репликации пропускаются (`replication_skip_conflict=true`),
включён MVCC (`memtx_use_mvcc_engine=true`). Это то, что позволяет любому
узлу-исполнителю делать claim (`UPDATE recovery …`) и одновременно читать
чужие строки. Конфигурация сервиса состоит из трёх файлов.

#### 2.6.1. `/etc/tarantool/socket.lua` — конфигурация инстанса

`box.cfg`: unix-сокет `…control` + внешний `0.0.0.0:3301`, каталоги `memtx`/`wal`
и лог, full-mesh `replication` из 8 узлов, `bootstrap_strategy='auto'` и
таймауты репликации, флаги multi-master (`replication_skip_conflict=true`,
`memtx_use_mvcc_engine=true`, `read_only=false`), параметры checkpoint'ов
(256 МБ / 1 час). Затем создаются пользователи `freeswitch` (полные права на
`universe`) и `replicator` (`replication`) и автоматически загружаются все
`*.lua` из каталога `app.socket/` рядом со скриптом — строго в алфавитном
порядке (`0001_…`, `0002_…`).

```lua
box.cfg({
    -- Слушаем unix-сокет и внешний сетевой интерфейс (порт 3301)
    listen = '/run/tarantool/socket/tarantool-socket.control,0.0.0.0:3301',
    memtx_dir = '/var/lib/tarantool/socket',
    wal_dir = '/var/lib/tarantool/socket',
    log = '/var/log/tarantool/socket.log',

    -- Полный список всех 8 узлов кластера (full mesh)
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

    -- Стратегия инициализации и таймауты репликации
    bootstrap_strategy = 'auto',
    replication_connect_timeout = 30,
    replication_sync_timeout = 30,

    -- Все узлы доступны на запись (мульти-мастер)
    replication_skip_conflict = true,
    memtx_use_mvcc_engine = true,
    read_only = false,

    -- Настройки снэпшотов (256 МБ или 1 час)
    checkpoint_wal_threshold = 268435456,
    checkpoint_interval = 3600,
    checkpoint_count = 2,
})

-- Создание пользователей и выдача прав
local ok, err = pcall(function()
    box.schema.user.create('freeswitch', {password = 'P@ssw0rd', if_not_exists = true})
    box.schema.user.grant('freeswitch', 'read,write,execute,create,alter,drop', 'universe', nil, {if_not_exists = true})
    box.schema.user.create('replicator', {password = 'replsecret', if_not_exists = true})
    box.schema.user.grant('replicator', 'replication', nil, nil, {if_not_exists = true})
end)
if not ok then error(err, 2) end

-- Имя каталога со скриптами приложения (для другого сервиса поменяйте только эту строку)
local APP_DIR_NAME = 'app.socket'

-- Автоматическая загрузка всех .lua файлов из указанной директории рядом с текущим скриптом
local fio = require('fio')
local log = require('log')

local script_path = debug.getinfo(1, 'S').source:sub(2)
local base_dir = fio.dirname(fio.abspath(script_path))
local app_dir = fio.pathjoin(base_dir, APP_DIR_NAME)

if fio.path.is_dir(app_dir) then
    local files = fio.glob(fio.pathjoin(app_dir, '*.lua'))
    table.sort(files) -- загружаем строго в алфавитном порядке (01_..., 02_...)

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

#### 2.6.2. `/etc/tarantool/app.socket/0001_recovery.lua` — SQL-функции

`box.ctl.wait_rw()` дожидается RW-режима узла, после чего регистрируются две
SQL-функции (`exports={'SQL'}`, `is_deterministic=true`):

- `get_aleg_bond(metadata)` — возвращает uuid b-Leg (по актуальному
  `signal_bond`, иначе по `originator`/`originating_leg_uuid` с учётом
  `transfer_history`) или `NULL`, если строка — вызываемый b-Leg. Именно её
  использует шаблон `pairs_*` в `<queries>` (§6.2) для связи ног;
- `GET_VAR_TAG(metadata, tag)` — извлекает значение переменной `tag` из
  `<variables>` в metadata (направление, номера и т.п.).

```lua
box.ctl.wait_rw()

-- Регистрация SQL-функций (если нужны для прямых SQL-запросов)
box.schema.func.drop('get_aleg_bond', {if_exists = true})
box.schema.func.create('get_aleg_bond', {
    language = 'LUA',
    returns = 'STRING',
    if_not_exists = true,
    body = [[function(xml)
        if type(xml) ~= 'string' then return nil end
        local vars = string.match(xml, '<variables>(.-)</variables>')
        if not vars then return nil end

        -- Проверяем только актуальный signal_bond (bridge_uuid сохраняет старое значение при трансфере)
        local bond = string.match(vars, '<signal_bond>([0-9a-fA-F%-]+)</signal_bond>')
        if bond and #bond ~= 36 then bond = nil end

        local orig = string.match(vars, '<originator>([0-9a-fA-F%-]+)</originator>') or
                     string.match(vars, '<originating_leg_uuid>([0-9a-fA-F%-]+)</originating_leg_uuid>')

        if orig then
            -- Если это классический b-Leg (originator совпадает с текущим собеседником) -> отсеиваем
            if bond and orig == bond then
                return nil
            end
            -- Если звонок не переводился (нет transfer_history) и нет active signal_bond -> это вызываемый b-Leg -> отсеиваем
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

#### 2.6.3. `/etc/tarantool/app.socket/0001_recovery.sql` — тестовый SQL

Проверочный запрос: пары a-Leg/b-Leg из `recovery`, где `get_aleg_bond()`
вернул uuid, с расшифровкой направления и номеров через `GET_VAR_TAG()`.
Используется для проверки функций и классификации ног перед прогоном
`takeover`.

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

Пароли в листингах — стендовые
(`P@ssw0rd`, `replsecret`); в production заменить.

#### 2.6.4. Альтернатива: PostgreSQL вместо Tarantool

Всё, что делает `mod_tarantool` (инъекция `takeover`/`switchs_uuid`/
`source_switchs_uuid`/`source_local_ip` в `INSERT` и SQL-функции
`get_aleg_bond`/`GET_VAR_TAG`), можно повторить на PostgreSQL:

- дополнительные колонки — `ALTER TABLE recovery ...`;
- автозаполнение при `INSERT` — `BEFORE INSERT`-триггер;
- SQL-функции — PL/pgSQL-аналоги.

Важно: `recovery.metadata` — это `text`, внутри которого лежит XML-CDR
([`recovery_sql`](https://github.com/signalwire/freeswitch/blob/v1.11.3/src/switch_core_sqldb.c#L3068-L3076)). Поэтому функции
разбирают **текст** регулярными выражениями, а не через `xml`-тип:
приведение `metadata::xml` сработает не всегда (невалидные/незакрытые
сущности, экранирование `&`). Регэксп по `text` повторяет логику
Tarantool-версии один-в-один.

**1. Колонки.** Базовая таблица (ядро создаёт без PRIMARY KEY):
`runtime_uuid, technology, profile_name, hostname, uuid, metadata`.
Добавляем поля по типам из
[`tarantool.conf.xml`](https://github.com/omnipbx/mod_tarantool/blob/main/conf/tarantool.conf.xml#L290-L293):

```sql
ALTER TABLE recovery ADD COLUMN IF NOT EXISTS takeover            integer     NOT NULL DEFAULT 0;
ALTER TABLE recovery ADD COLUMN IF NOT EXISTS switchs_uuid        varchar(36) NOT NULL;
ALTER TABLE recovery ADD COLUMN IF NOT EXISTS source_switchs_uuid varchar(36) NOT NULL;
ALTER TABLE recovery ADD COLUMN IF NOT EXISTS source_local_ip     varchar(64) NOT NULL;
```

> `takeover` в спеке §4.2 — это `0` обычная строка / `1` заявка / `2`
> отложенная. `DEFAULT 1` ставит новые строки сразу «заявленными»; если
> авто-re-seed ядра должен давать обычные строки, используйте `DEFAULT 0`
> (как `<addField value="0">` в Tarantool) либо сбрасывайте значение
> в триггере/модуле.

Опционально вместо `mod_tarantool` `<primaryKey>` (спек v2 §4.3 п.1):

```sql
CREATE UNIQUE INDEX IF NOT EXISTS recovery_uuid_hostname_uq ON recovery (uuid, hostname);
```

**2. Триггер `BEFORE INSERT`.** Значения берутся из `NEW.metadata` — это тот
же `text` с XML-CDR, а канальные переменные `recovery_switchs_uuid` /
`recovery_source_local_ip` лежат внутри его блока `<variables>` (их кладёт
в метадату сессии модуль на источнике). Триггер разбирает метадату
регулярками (как и SQL-функции ниже) и заполняет колонки. `BEFORE INSERT`
выполняется до проверки `NOT NULL`, поэтому колонки могут быть `NOT NULL`
без `DEFAULT`.

Фрагмент `recovery.metadata` со стенда:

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

Замечания:

- GUC/`set_config` не нужны: обе переменные уже есть в `metadata`;
- `switchs_uuid` и `source_switchs_uuid` заполняются одним и тем же
  `recovery_switchs_uuid` (стандартная запись: оба равны узлу-источнику,
  §4.2); claim позже перезапишет `switchs_uuid` на узел-исполнителя;
- значения — UUID/IP без спецсимволов, поэтому url-encoding в metadata им
  не мешает;
- если метадата пустая/битая, колонки останутся `NULL` и при `NOT NULL`
  вставка упадёт (осознанно: строка без владельца бесполезна).

**3. SQL-функции (PL/pgSQL).** Имена — в нижнем регистре (PostgreSQL
складывает неквотированные идентификаторы в нижний регистр), шаблоны
`<queries>` вызывают `get_aleg_bond(...)`.

```sql
-- b-Leg uuid или NULL, если строка — вызываемый b-Leg.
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

    -- только актуальный signal_bond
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

-- Значение переменной tag из <variables>.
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

**4. SQL-шаблоны `<queries>`.** Шаблоны из
[`handoff_takeover.conf.xml`](https://github.com/omnipbx/mod_handoff_takeover/blob/main/conf/handoff_takeover.conf.xml#L214) —
обычный SQL: `${target}`, `${source}`, `${list}` и т.п. подставляет сам
модуль, `get_aleg_bond()` теперь существует и в PostgreSQL, оконная
функция `SUM(...) OVER (...)` поддерживается. Специфика Tarantool — это
только `SEQSCAN`, который вставляет `mod_tarantool`; в тексте шаблонов его
нет, поэтому менять их не нужно.

**5. Тестовый запрос** (аналог §2.6.3, без `SEQSCAN`):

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

Проверено на данных стенда
[`handoff_takeover__node02__table_recovery.log`]:
`metadata` — многокилобайтный XML-CDR, поля `takeover/switchs_uuid/
source_switchs_uuid` присутствуют, `takeover=0`, `switchs_uuid =
source_switchs_uuid = <узел>`.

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

## 3. Состав модуля

| Файл | Назначение |
|---|---|
| `mod_handoff_takeover.c/.h` | загрузка, диспетчер API, счётчики, глобальные переменные |
| `ht_claim.c/.h` | claim-модель: `takeover_run/all/quota/selected/one` |
| `ht_sql.c/.h` | внешние SQL-шаблоны: подстановка `${param}`, `IN (...)` |
| `ht_config.c/.h` | парсер `handoff_takeover.conf.xml`, `<queries>`, лимиты |
| `ht_template.c/.h` | шаблоны значений (`{variables.NAME[REGEX]}`), regexp |
| `ht_recover.c/.h` | перепись metadata, recover-пасс профиля, cleanup |
| `ht_recovery_recover.c/.h` | адресный recovery-пасс (порт ядра) |
| `ht_sessions.c/.h` | снапшот `session_table`: `{uuid, media_port, video_port, rtcp_mux, partner}` |
| `ht_ports.c/.h` | политика портов: хеш занятости, `ht_ports_choose()`, резерв/освобождение |
| `ht_purge.c/.h` | `ht_uuid_kill()` / `ht_uuid_kill_list()` / `ht_uuid_kill_csv()` / `ht_uuid_kill_all()` + подписка `sessions_purge` |
| `ht_esl.c/.h` | ESL-транспорт к узлу-источнику: `esl_connect_timeout`, `api`, CUSTOM-событие |
| `ht_history.c/.h` | in-memory история `list show` |
| `ht_api.c/.h` | тела `help`/`status`/`version`/`list`/`reload` |
| `conf/handoff_takeover.conf.xml` | политика переписи metadata + `<queries>` |
| `build.sh` | pre-make helper (LOCAL_OBJS) + `--syntax-only` |

---

## 4. Сборка и установка

```bash
# из корня дерева FreeSWITCH
./src/mod/omnipbx/mod_handoff_takeover/build.sh
make mod_handoff_takeover
make mod_handoff_takeover-install

# быстрая проверка синтаксиса без configure
./src/mod/omnipbx/mod_handoff_takeover/build.sh --syntax-only
```

`build.sh` обязателен: `modmake.rules` линкует только `mod_handoff_takeover.c`,
а helper-файлы (`ht_*.c`) попадают в `.so` только через сгенерированный
`LOCAL_OBJS`. Без него — `undefined symbol` при `dlopen`.

Модуль регистрируется в `build/modules.conf.in` и `configure.ac` патчем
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

### 5.1. Примеры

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

Команда `test` прогоняет реальную комбинацию секций `<renames>`/`<variables>`/
`<removes>`/`<adds>` на фрагменте metadata, не трогая конфиг и БД (спека §8.12).

### 5.2. Отчёт `purge`

| Поле | Смысл |
|---|---|
| `requested` | запрошено uuid (1 или размер снапшота) |
| `found` | сколько реально было локально |
| `renamed` | `set_uuid` выполнен |
| `purged` | destroy подтверждён |
| `timeouts` | не дождались исчезновения из `session_table` |
| `failed` | ошибки `set_uuid`/снапшота |
| `cleaned` | сколько сессий получило локальную SQL-чистку |
| `partners` | партнёрских ног помечено `suppress_bye` |
| `marked` | помечено в фазе 1 `purge all` |
| `wait` | максимальное ожидание, мс |

`purge all` уничтожает и легитимные локальные вызовы — применять только в
сценарии возврата узла после раздела. Пустой аргумент запрещён намеренно.

### 5.3. `list sessions`

Дамп `session_manager.session_table` **текущего процесса**: какие сессии узел
держит прямо сейчас, какие локальные порты заняты и с кем нога сбриджена.
Только чтение — ничего не захватывает и не гасит.

| Колонка | Смысл |
|---|---|
| `uuid` | uuid сессии в `session_table` |
| `local_media_ip:port` | bind-адрес (`local_media_ip`) и зарезервированный порт |
| `local_video_ip:port` | то же для видео |
| `rtcp-mux` | согласован ли `a=rtcp-mux` (`yes`/`no`) |
| `uuid (partner)` | uuid bridged-партнёра |

Формат медиа-колонки:

| Вывод | Смысл |
|---|---|
| `10.0.0.5:16400` | обычный режим: bind-адрес, `advertised_media_ip` совпадает с локальным |
| `10.0.0.5:16400->203.0.113.7` | bind на `10.0.0.5`, в SDP публикуется `203.0.113.7` (NAT / Ext-RTP-IP) |
| `(10.0.0.5:16400)` | `CF_PROXY_MODE`: порт **зарезервирован**, но медиа идёт напрямую между телефонами (например, после `uuid_media off`) |
| `-` | порт не выделен вовсе |

`CF_PROXY_MEDIA` (relay через узел) печатается обычным `ip:port`, без скобок:
медиа действительно проходит через FreeSWITCH. При `CF_PROXY_MODE` колонка
`rtcp-mux` = `-`: RTCP через узел не идёт.

Порты читаются **всегда**, включая bypass-сессии: `uuid_media off` ставит
`CF_PROXY_MODE` и перегенерирует SDP, но не уничтожает RTP-сокет и не
освобождает порт — освобождение происходит только в `choose_port()` при
перевыборе или при `switch_rtp_destroy`. Поэтому `(port)` — это реально
занятый порт, важный для политики переноса.

Порты и `rtcp-mux` партнёра не дублируются: у партнёрской ноги есть своя
строка в этом же дампе (если она в этом процессе). Если партнёр живёт в другом
процессе или на другом узле, известен только его uuid.

`rtcp-mux` — best-effort: публичного API к `engine->rtcp_mux` нет, поэтому
берётся переменная канала `rtcp_mux` (её ставит `rtcp-mux-auto-detect`), иначе
наличие `a=rtcp-mux` одновременно в `switch_m_sdp` и `switch_r_sdp`.

Снапшот ограничен `HT_SESSION_PORTS_MAX` (4096) сессиями; при переполнении
заголовок содержит `TRUNCATED`. Формы `[json]` у команды **нет намеренно**:
усечённый JSON-массив выглядел бы валидным, но был бы неполным — потребителю
пришлось бы доверять полю-маркеру. Текст с фиксированными колонками режется
нагляднее и парсится построчно.

### 5.4. Вызов из другого модуля

```c
switch_stream_handle_t stream = { 0 };
SWITCH_STANDARD_STREAM(stream);
switch_api_execute("handoff_takeover", "purge <uuid>", NULL, &stream);
/* разобрать stream.data: "+OK requested=1 ..." */
switch_safe_free(stream.data);
```

`switch_api_execute()` требует непустой `stream`.

### 5.5. ESL-события

Модуль отстреливает события класса `CUSTOM` с подклассами
`handoff_takeover::*`. События **только информируют** — они ничего не
захватывают и не гасят; подписка на них не влияет на перенос. События
относятся к переносу (`takeover`), а не к `purge`: `purge` пишет только в
лог и в отчёт команды.

Заголовок `schema-version` добавляется автоматически при создании любого
события (`ht_event_create()` локально, `ht_esl_event_create()` для удалённых
ESL-событий), поэтому присутствует и в событиях, которых ещё не было на
момент написания подписчика. Локальные события — `1`; чанкуемые сетевые
`sessions_purge` / `sessions_purge_done` — `2` (batch-id/chunk-index/chunk-total,
CSV в body).

Подписка (ESL):

```
event plain CUSTOM handoff_takeover::takeover_done
event plain CUSTOM handoff_takeover::takeover_failed
event plain CUSTOM handoff_takeover::recovery_aborted
event plain CUSTOM handoff_takeover::sessions_purge_done
```

#### 5.5.1. `handoff_takeover::takeover_done`

Одно событие на прогон — full (`takeover <uuid>`), quota
(`takeover <uuid> <N>`) или одиночный вызов (`<uuid>`). Отстреливается
**всегда**, даже если перенести не удалось (`result=fail`).

| Заголовок | Тип | Смысл |
|---|---|---|
| `result` | `ok`/`fail` | `ok` — есть хотя бы одна verified-сессия |
| `target` | uuid узла | **кто переносит** (`$${switchs_uuid}` этого узла) |
| `source` | uuid узла | **от кого переносят** (аргумент команды) |
| `source-switchs-uuid` | uuid узла | дубль `source`, оставлен для совместимости |
| `claimed` | число | сколько строк заявлено (UPDATE `takeover=1`) |
| `recovered` | число | сколько resurrect-нул recovery-pass |
| `verified` | число | сколько сессий реально найдено живыми после прохода |
| `failed` | число | сколько заявленных строк не восстановилось |
| `uuids` | csv | uuid **перенесённых** сессий через запятую (пусто — нет) |
| `failed-uuids` | csv | uuid **неперенесённых** строк через запятую (пусто — нет) |
| `duration-ms` | число | длительность прогона, мс |

`failed-uuids` объединяет все причины: отложенные (`takeover=2`, нет
свободного порта), пропущенные (`skipped`: битый metadata, нет порта,
`sip_invite_record_route`) и не поднявшиеся после recovery. Разбор причины
— в логе WARNING по этому uuid и в `list show` (счётчик `deferred`).

#### 5.5.2. `handoff_takeover::takeover_failed`

Дополнительное событие, отстреливается **только** если `failed > 0`.
Удобно, когда нужны одни отказы без разбора `takeover_done`.

| Заголовок | Смысл |
|---|---|
| `target` | узел-исполнитель |
| `source` | узел-источник |
| `failed` | число неперенесённых строк |
| `verified` | число перенесённых |
| `failed-uuids` | uuid неперенесённых строк (csv) |
| `uuids` | uuid перенесённых строк (csv) |

#### 5.5.3. `handoff_takeover::recovery_aborted`

Аварийное завершение батча с откатом заявок (§7.4.7 спецификации).
Отстреливается при сбое снимка `session_table` или SQL-ошибке
recovery-pass; строки возвращаются предыдущему владельцу
(`switchs_uuid = source_switchs_uuid`, `takeover=0`).

| Заголовок | Смысл |
|---|---|
| `result` | `ok`/`fail` — удался ли rollback |
| `reason` | `snapshot_failed` / `session_table_unavailable` |
| `switchs-uuid` | узел, чьи заявки возвращены |

#### 5.5.4. Что слушать инсталлятору

- мониторинг переносов: `takeover_done` (`result`, `claimed`, `verified`,
  `failed`, `duration-ms`);
- алерты по потерям: `takeover_failed` — если `failed > 0`, разобрать
  `failed-uuids` (частая причина — исчерпан пул портов, лечится
  `takeover retry` после освобождения);
- алерты по инфраструктуре: `recovery_aborted` (`reason=snapshot_failed` —
  недоступна `session_table`; `session_table_unavailable` — ошибка SQL);
- корреляция «кто → кому»: пара `source`/`target`.

Все три события несут `target`/`source` (кроме `recovery_aborted`, где узел
один — `switchs-uuid`), поэтому их можно склеивать по времени и узлам.

#### 5.5.5. `handoff_takeover::sessions_purge` (входящее событие)

Источник получает его от target по ESL. Модуль подписан на это событие
**постоянно** — с момента загрузки до выгрузки: узел не знает, когда его
выберут источником, поэтому не может «подписаться заранее».

Назначение — погасить на источнике живые копии перенесённых сессий. Без
этого source продолжает гнать RTP и при завершении удаляет recovery-строку
для всех узлов.

| Заголовок | Смысл |
|---|---|
| `schema-version` | версия схемы события (`2` для сетевых событий) |
| `target` | `switchs_uuid` узла-исполнителя |
| `source` | `switchs_uuid` узла-источника; должен совпасть с `$${switchs_uuid}` |
| `batch-id` | uuid, общий для всех чанков одной операции |
| `chunk-index` | номер чанка (с 0) |
| `chunk-total` | число чанков в батче |
| body | csv uuid, которые надо погасить (≤ `HT_CHUNK_MAX` = 1024, ≤ ~37 КБ) |

Большой список отправляется чанками через **одно** ESL-соединение; заголовок
`uuids` (schema 1) по-прежнему принимается как fallback. Пустой чанк (нет uuid,
но есть batch-заголовки) валиден и получает ack `0/0`.

Обработка:

- `source != $${switchs_uuid}` или `target == self` — событие игнорируется
  (DEBUG), `session_table` не трогается;
- иначе — двухфазный purge по списку (сначала пометить все цели и их
  партнёров `suppress_bye`/`process_cdr=false`, потом гасить) в отдельном
  потоке, чтобы не блокировать доставку событий;
- итог в лог: NOTICE при успехе, WARNING при таймауте/ошибке;
- по каждому uuid собирается исход (`found`/`purged`/`timeout`/`failed`), из
  них формируется ответ `sessions_purge_done` (§5.5.6).

Событие отправляется из `takeover` после успешной переписи metadata и **до**
recovery-pass; при недоступности источника перенос продолжается.

#### 5.5.6. `handoff_takeover::sessions_purge_done`

Логический ответ источника на `sessions_purge`. Отправляется по **тому же**
ESL-соединению, на котором пришёл запрос (target заранее подписывается на
этот подкласс), и дополнительно публикуется локально на источнике; target
после получения фаерит его локально. Итог: наблюдатель видит один ack
независимо от того, кто отчитывается.

| Заголовок | Смысл |
|---|---|
| `schema-version` | версия схемы события (`2` для сетевых событий) |
| `target` | эхо `target` запроса (узел-исполнитель) |
| `source` | эхо `source` запроса (узел-источник) |
| `batch-id` | эхо `batch-id` запроса |
| `chunk-index` | эхо `chunk-index` запроса |
| `chunk-total` | эхо `chunk-total` запроса |
| `result` | `ok` — реальный ack от source; `fail connect` — connect не удался; `no response` — соединение было, ack не пришёл за `ack-timeout-ms` |
| `cleaned` | число погашенных в этом чанке (всегда) |
| `failed` | число не погашенных в этом чанке: не найдены, ошибка rename или таймаут (всегда) |
| body | при `ack-lists="true"`: `cleaned:<csv>\nfailed:<csv>`; при `false` body отсутствует |

Один ack отчитывается за один чанк (≤1024 uuid запроса), поэтому списки в body
суммарно ≤37 КБ, это укладывается в лимит пакета ESL-клиента (64 КБ); списки
хранятся в куче и освобождаются после обработки. При `ack-lists="false"`
(§6.3) списки не передаются — остаются только числовые `cleaned`/`failed`, и
ack остаётся маленьким; target берёт счётчики из этих заголовков.

Target ждёт ack до `ack-timeout-ms` (дедлайн, а не пауза: при приходе ack
ожидание завершается сразу, happy path — один RTT ≈20 мс). `timeout-ms`
относится только к connect, а `retry`/`retry-interval-ms` повторяют **только
connect**; при установленном соединении отсутствие ack не повторяется — purge
считается невыполненным (§6.3).

**Реальный и синтетический ack.** Штатный `sessions_purge_done` формирует
source по каждому чанку (`result=ok`); target ретранслирует один локальный ack
на каждый чанк с тем же `batch-id`, а потребитель суммирует счётчики по
`batch-id`. Если ack на чанк `i` не пришёл, чанки `i..N-1` получают
**синтетический** ack (`cleaned=0`, `failed=<размер чанка>`), соединение
закрывается; при провале connect — `fail connect` для всех чанков:

| `result` | Когда |
|---|---|
| `ok` | source ответил своим `sessions_purge_done` на этот чанк |
| `fail connect` | connect не удался после `retry` попыток (или пуст `source_local_ip`) |
| `no response` | соединение установлено, но ack на чанк не пришёл за `ack-timeout-ms` |

Дополнительно в обоих неуспешных случаях фаерится один
`handoff_takeover::source_unreachable` на батч (§5.5.8).

---

#### 5.5.7. Матрица событий и заголовков

Карта для инсталлятора и потребителей ESL: какой заголовок несёт каждое
событие `handoff_takeover::*`. `✓` — присутствует, `—` — не используется.
`schema-version` есть у всех событий: он добавляется централизованно
(`ht_event_create()` локально, `ht_esl_event_create()` для удалённого события).

| Заголовок | takeover_start | takeover_done | takeover_failed | recovery_aborted | sessions_purge (запрос) | sessions_purge_done (ack) | source_unreachable | config_reload |
|---|:---:|:---:|:---:|:---:|:---:|:---:|:---:|:---:|
| `schema-version` (строка) | `1` | `1` | `1` | `1` | `2` / `1` (failback) | `2` / `1` (failback) | `1` | `1` |
| `result` (строка) | `all`/`quota` | `ok`/`fail` | — | `ok`/`fail` | — | `ok`/`fail connect`/`no response` | `fail connect`/`no response` | `ok`/`failed` |
| `reason` (строка) | — | — | — | ✓ | — | — | ✓ | — |
| `target` (uuid ²) | ✓ | ✓ | ✓ | — | ✓ | ✓ | ✓ | — |
| `source` (uuid ²) | ✓ | ✓ | ✓ | — | ✓ | ✓ | ✓ | — |
| `source-switchs-uuid` (uuid ²) | ✓ | ✓ | — | — | — | — | — | — |
| `switchs-uuid` (uuid ²) | — | — | — | ✓ | — | — | — | — |
| `claimed` (число) | — | ✓ | — | — | — | — | — | — |
| `recovered` (число) | — | ✓ | — | — | — | — | — | — |
| `verified` (число) | — | ✓ | ✓ | — | — | — | — | — |
| `failed` (число) | — | ✓ | ✓ | — | — | ✓ | — | — |
| `cleaned` (число) | — | — | — | — | — | ✓ | — | — |
| `uuids` (uuids ³) | — | ✓ | ✓ | — | — ⁴ | — | — | — |
| `failed-uuids` (uuids ³) | — | ✓ | ✓ | — | — | — | — | — |
| `duration-ms` (число) | — | ✓ | — | — | — | — | — | — |
| `uuids_cleaned` (uuids ³) | — | — | — | — | — | ✓ ¹ ⁴ | — | — |
| `uuids_failed` (uuids ³) | — | — | — | — | — | ✓ ¹ ⁴ | — | — |
| `batch-id` (uuid ²) | — | — | — | — | ✓ | ✓ | ✓ | — |
| `chunk-index` (число) | — | — | — | — | ✓ | ✓ | — | — |
| `chunk-total` (число) | — | — | — | — | ✓ | ✓ | — | — |
| `host` (строка) | — | — | — | — | — | — | ✓ | — |
| `requested` (число) | — | — | — | — | — | — | ✓ | — |
| `event` (строка) | — | — | — | — | — | — | ✓ (`handoff_takeover::sessions_purge`) | — |
| `generation` (число) | — | — | — | — | — | — | — | ✓ |
| `profiles` (число) | — | — | — | — | — | — | — | ✓ |
| `changed` (строка) | — | — | — | — | — | — | — | ✓ (`true`/`false`) |

¹ только при `ack-lists="true"` (по умолчанию, §6.3). При `false` списки не
передаются, остаются числовые `cleaned`/`failed`.

⁴ в schema 2 списки `uuids` (запрос) и `uuids_cleaned`/`uuids_failed` (ack)
передаются в **body** события (`switch_event_add_body` / `esl_event_add_body`);
заголовочная форма остаётся как fallback для schema 1.

Типы:
- ² `uuid` — один uuid (узла/сессии);
- ³ `uuids` — список uuid через запятую;
- `число` — целое;
-  `строка` — текст.

Примечания:

- `failed` — числовой счётчик в `takeover_done`, `takeover_failed` и
  `sessions_purge_done`; списки разные: `failed-uuids` (takeover) против
  `uuids_failed` (ack).
- `uuids` в `sessions_purge` — **входной** список на гашение; в
  `takeover_done`/`takeover_failed` — verified-сессии.
- `source-switchs-uuid` в `takeover_done` дублирует `source` (совместимость).
- `switchs-uuid` (через дефис) есть только в `recovery_aborted` — локальный
  идентификатор узла; не путать с `source-switchs-uuid`.

Лимиты размеров списков:

| Событие | Списки | Лимит |
|---|---|---|
| `takeover_done` / `takeover_failed` | `uuids`, `failed-uuids` | нет явного cap; ограничено `HT_MAX_ROWS`=4096 на профиль × `HT_MAX_PROFILES`=64 |
| `sessions_purge` (один чанк) | `uuids` (body) | `HT_CHUNK_MAX` = `HT_PURGE_MAX_UUIDS` = 1024 |
| `sessions_purge_done` (один чанк) | `uuids_cleaned`, `uuids_failed` (body) | ≤ `HT_UUID_CSV_MAX_UUIDS` = 1024 (суммарно по обоим) |
| весь батч | `batch-id` / `chunk-total` | ≤ `HT_MAX_CHUNKS` = ceil(4096/1024) = 4 |
| локальный `purge all` (list-форма) | — | `HT_SESSION_PORTS_MAX` = 4096 |

Где формируются: `takeover_done`/`takeover_failed` —
[`ht_fire_event()`](ht_claim.c:87); `recovery_aborted` —
[`ht_recovery_recover.c`](ht_recovery_recover.c:111); `sessions_purge` (чанки) —
[`ht_esl_sessions_purge_batch()`](ht_esl.c:691); `sessions_purge_done` —
[`ht_fire_purge_done()`](ht_recover.c:1171) и [`ht_purge_fire_done()`](ht_purge.c:528);
`source_unreachable` — [`ht_fire_source_unreachable()`](ht_recover.c:1221);
`config_reload` — [`ht_api_fire_config_reload()`](ht_api.c:411);
`takeover_start` — [`ht_fire_takeover_start()`](ht_claim.c:164).

#### 5.5.8. `handoff_takeover::source_unreachable`

Фаерится target'ом, когда `sessions_purge` не подтверждён: connect не удался
(`fail connect`) или соединение было, но ack не пришёл за `ack-timeout-ms`
(`no response`). Публикуется вместе с синтетическим `sessions_purge_done`
(§5.5.6), чтобы сигнал о неудаче не терялся.

| Заголовок | Смысл |
|---|---|
| `schema-version` | версия схемы события (`1`) |
| `target` | `switchs_uuid` исполнителя |
| `source` | `source_switchs_uuid` источника (может быть пустым при `no source_local_ip`) |
| `host` | `host:port` источника (`:0` при `no source_local_ip`) |
| `reason` | текст ошибки (`Connection timed out`, `no source_local_ip`, `no sessions_purge_done ack within N ms` и т.п.) |
| `requested` | сколько uuid просили погасить |
| `batch-id` | батч, по которому не пришёл ack |
| `event` | `handoff_takeover::sessions_purge` — какой запрос не подтверждён |
| `result` | `fail connect` или `no response` |

Фаерится **один раз на батч** (не на чанк): таймаут на чанке `i` всё равно
завершает остальные чанки синтетически, но сигнал «источник недоступен»
остаётся один.

Подписка: `event plain CUSTOM handoff_takeover::source_unreachable`.

#### 5.5.9. `handoff_takeover::config_reload`

Фаерится после каждой попытки `handoff_takeover reload`, чтобы инсталлятор мог
видеть, применился ли конфиг модуля и какое поколение сейчас активно. Не зависит
от `reloadxml`.

| Заголовок | Смысл |
|---|---|
| `schema-version` | версия схемы события (`1`) |
| `result` | `ok` — конфиг применён; `failed` — ошибка парсинга/валидации, прежний конфиг сохранён |
| `generation` | монотонно растущее поколение конфига (`0` при ошибке) |
| `profiles` | число блоков `<profile>` в применённом конфиге (`0` при ошибке) |
| `changed` | `true`/`false` — mtime/size файла модуля отличались от прошлой загрузки |

Вывод команды это дублирует: `+OK configuration reloaded (generation=N, ...)`,
затем по строке `profile <name>/<direction> restore-point=<...> allow-record-route=<true|false>`
на каждый профиль (эффективные `clone-of`/`re-bridge`/`disable` и политика
record-route), и в конце всегда `xml_reload: ok|warning` — ядровый
`switch_xml_reload()` теперь вызывается на **каждом** reload, чтобы вся иерархия
`freeswitch.xml` оставалась согласованной.

Подписка: `event plain CUSTOM handoff_takeover::config_reload`.

#### 5.5.10. `handoff_takeover::takeover_start`

Фаерится в самом начале takeover-прогона, чтобы подписчик (например,
`mod_handoff_cluster`) знал, что процесс recovery стартовал. Счётчиков не несёт —
только идентичность прогона.

| Заголовок | Смысл |
|---|---|
| `schema-version` | версия схемы события (`1`) |
| `result` | `all` — `takeover <src>`; `quota` — `<src> <quota>` |
| `target` | `switchs_uuid` исполнителя (этот узел) |
| `source` | `switchs_uuid` источника, с которого забирают |
| `source-switchs-uuid` | дублирует `source` (совместимость) |

Фаерится из [`ht_fire_takeover_start()`](ht_claim.c:164) в начале
[`ht_takeover_run()`](ht_claim.c:185) (`result=all`) и
[`ht_takeover_selected()`](ht_claim.c:467) (`result=quota`). Пустая выборка quota
(`nothing to move`) возвращается до старта, поэтому `takeover_start` не
фаерится, когда забирать нечего.

Подписка: `event plain CUSTOM handoff_takeover::takeover_start`.

---

## 6. Конфигурация

Файл: `conf/autoload_configs/handoff_takeover.conf.xml` (читается напрямую
через `switch_xml_parse_file`, не через `switch_xml_open_cfg`).

### 6.1. Политика переписи metadata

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
      <!-- «переписать целиком»: remove выполняется раньше add -->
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

- блок выбирается по `(profile_name, direction)`; `direction` — `inbound`/`outbound`;
- порядок применения: `<renames>` → `<variables>` → `<removes>` → `<adds>` (спека §7.8.9);
- `<renames>`: `name` → `new-name`, при необходимости с преобразованием
  значения (`regexp` + `value` или просто `value`); `value` — это НОВОЕ
  значение (не сравнение), источник удаляется только при успешной записи.
  Переименование `sip_invite_record_route` требует `allow-record-route="true"`
  (спека §7.6/§7.8.5a);
- `<variables>`: замена существующего значения,
  `target = regexp ? substitute(old, regexp, value) : value`;
- `increment="+N"/"-N"` (необязательный, в `<variables>`/`<adds>`/`<renames>`):
  прибавляется к вычисленному plain-значению до `url-encode`; best-effort —
  нечисловое значение или результат вне `[0, 4294967295]` оставляют значение
  без изменений (в DEBUG `action=increment reason=not-a-number`); на
  `<remove>` игнорируется с WARNING (спека §7.8.4);
- `<removes>`: ALWAYS, CMP (`value`) и REGEXP (`regexp` + `value`);
- `<adds>`: создание поля по шаблону `{variables.NAME}`,
  `{variables.NAME[REGEX]}`, `{recovery.FIELD}`; существующее не перезаписывает;
- `remove X` + `add X` в одном блоке — «переписать X целиком» (удалить и
  создать заново), в отличие от `<variables>`, который меняет значение на месте;
- `url-encode` по умолчанию **`true`**: значение хранится в metadata
  URL-кодированным (`encode()` при записи, `decode()` при чтении `old`);
  `url-encode="false"` — писать/читать как есть, допустимо только для
  значений без `%` (спека §7.8.6).

Атрибут профиля `allow-record-route="true|false"` (по умолчанию `false`)
разрешает перенос строк с непустым `sip_invite_record_route` (прокси в
сигнальном пути); при `true` один раз на профиль пишется NOTICE. Включать
только если прокси доступен с нового владельца (спека §7.6).

Ограничения на имена (спека §7.8.7):

- правила выполняются в порядке документа; на одно имя может быть несколько
  правил (dispatch по regexp / fallback) — они **не пропускаются**;
- при `load`/`reload` пишется INFO `additional rule for 'X' (section=…)`;
  `skipped` растёт только для защищённых имён;
- `remove X` + `add X` по-прежнему означает «переписать целиком» (`<removes>`
  выполняется до `<adds>`);
- синтаксические ошибки (битый `regexp`, `<add>` без `value`, `<rename>` без
  `new-name` и т.п.) по-прежнему отключают все правила.

`recovery.metadata` — CDR-носитель: `<adds>` — единственный способ пронести
CDR-поле, которого нет в metadata; `<removes>` — разрушающая операция.

### 6.1.1. Точка восстановления (`restore-point` на `<profile>`)

Для переносимой строки, у которой ПЕРВЫЙ `<callflow>` не был смостован
(`bridged_time == 0`), модуль может продолжить dialplan с более позднего
приложения, а не проигрывать весь `<extension>` (приветствия, `answer`, `set`,
`hash`, ...). Это шаг точки восстановления
([`mod_handoff_takeover__restore_point.md`](../../promts/HANDOFF/mod_handoff_takeover__restore_point.md)).

Суть: recovery всегда начинает исполнять первый `<callflow>` с самой головы его
`<extension>`, поэтому звонок, уже прошедший `answer` и приветствия, после
переноса проиграет их заново. Точка восстановления помечает приложение внутри
extension; модуль урезает extension до этого маркера, и восстановленная сессия
продолжается с него. `clone-of` делает это, клонируя первый `<callflow>` в
урезанную копию, которая ставится первой; `re-bridge` — резервный режим на
случай, когда маркер точки восстановления применить не удалось: extension
остаётся нетронутым, но снимается связь моста, и звонок пересбрасывается
(re-bridge), а не продолжается.

Включается на профиле (атрибут обязательный):

```xml
<profile name="internal" direction="inbound"
         restore-point="disable|clone-of|re-bridge|clone-of,re-bridge">
```

| Значение | clone_of | re_bridge | Действие |
|---|:---:|:---:|---|
| `disable` (или нет атрибута) | — | — | шаг выключен |
| `clone-of` | ✓ | — | продолжение с точки восстановления: клонировать первый `<callflow>` в урезанную копию (до маркера включительно), поставить её первой; клон всегда без `origination`/`originatee` (т.е. пересброшен) |
| `re-bridge` | — | ✓ | удалить `origination`/`originatee` в первом `<callflow>`, когда валидация точки восстановления не проходит (нет маркера / маркер невалиден) |
| `clone-of,re-bridge` | ✓ | ✓ | оба |

Якорь — ПОСЛЕДНЕЕ
`<application app_name="set" app_data="HT-RESTORE-POINT=true">`, находящееся
ВЫШЕ границы `last_executed="true"`, в `<extension>` первого callflow; значение
обязано быть ровно `true` (регистронезависимо). Ядро помечает курсор исполнения
атрибутом `last_executed="true"`, поэтому маркер на границе или ниже неё
игнорируется (его время ещё не пришло); если границы нет вовсе — якорь невалиден
и шаг не применяется. Всё до якоря удаляется, сам якорь остаётся. Неизвестные
токены → WARNING и игнор; `disable` имеет приоритет.

При срабатывании шаг также удаляет `signal_bond`/`originate_signal_bond`
(и `bridge_to`/`last_bridge_to`) из `<variables>` — иначе ядро выставит
`CF_RECOVERING_BRIDGE` и extension не исполнится. При `clone-of` клон ставится
ПЕРВЫМ среди `<callflow>`, несёт `clone-of` = `unique-id` оригинала и
`profile_index = оригинал.profile_index + 1`. Строка с `bridged_time > 0` не
меняется (штатный re-bridge).

Независимо от этого шага, штатный dialplan `sofia recover` обычно содержит
`<action application="set" data="recovery_skip_announcement_type_applications=true"/>`.
Эта переменная ядра заставляет recovery пропускать приложения-объявления в
восстанавливаемом extension — `<action application="speak" .../>`,
`<action application="playback" .../>`, `<action application="gentones" .../>`
и `<action application="say" .../>`. Она дополняет точку восстановления:
подавляет повторный проигрыш подсказок даже без маркера.

### 6.2. Секция `<queries>` (внешний SQL)

Только `SELECT`, возвращающие `uuid` + `profile_name`; `UPDATE` генерируется
в C. Обязательные подстановки: `${technology}`, `${runtime_uuid}`, `${list}`.
Запросы: `source_by_uuid`, `pairs_uuid`, `pairs_uuid_profile`, `pairs_limit`,
`update_base`, `update_tail`.

Ограничения Tarantool, учтённые в конфиге:

- `WITH` — только в начале statement; CTE заменены производными таблицами;
- `OUT` — зарезервированное слово (внешний алиас — `sel`);
- `SEQSCAN` инъектируется mod_tarantool для 3.2+ (штатное поведение).

Лимиты (`mod_handoff_takeover.h`): `HT_SQL_MAX_IN_UUIDS 1000`,
`HT_MAX_ROWS 4096`, `HT_SQL_MAX_LEN 64 KiB`.

### 6.3. Транспорт ESL (перенос с живого источника)

Назначение коннектора — передать узлу-источнику команду **погасить из памяти
живые копии перенесённых сессий**. Target делает это после успешной переписи
metadata и до recovery-pass: **иначе источник продолжает гнать RTP**, а при
завершении своей копии удаляет `recovery`-строку на всех узлах. Запрос идёт не
командой `api`, а ESL CUSTOM-событием: модуль на источнике подписан на него
постоянно (от `load` до `unload`), поэтому target может отправить событие в
любой момент, не зная заранее, кого выберут источником.

```xml
<settings>
  <esl user="" password="ClueCon" port="8021" timeout-ms="3000"
       retry="0" retry-interval-ms="1000" ack-timeout-ms="1000"
       ack-lists="true"/>
</settings>
```

| Атрибут | Дефолт | Смысл |
|---|---|---|
| `user` | `""` | пусто → `NULL` (штатный `mod_event_socket` — только пароль) |
| `password` | `ClueCon` | ESL-пароль |
| `port` | `8021` | ESL-порт источника |
| `timeout-ms` | `3000` | дедлайн **connect** (не ожидание ack) |
| `retry` | `0` | число дополнительных попыток **connect**, `0..5` |
| `retry-interval-ms` | `1000` | пауза между попытками connect, мс, `100..5000` |
| `ack-timeout-ms` | `1000` | дедлайн ожидания ack `sessions_purge_done`, мс, `100..3000` |
| `ack-lists` | `true` | `true` — включать `uuids_cleaned`/`uuids_failed` в ack; `false` — только числовые `cleaned`/`failed` (маленькое событие) |

Три таймаута независимы:

- `timeout-ms` ограничивает только установление ESL-соединения;
- `retry`/`retry-interval-ms` повторяют **только connect**; если соединение
  установлено, но ack не пришёл, повтора нет — источник не ответил в отведённый
  дедлайн, purge считается невыполненным;
- `ack-timeout-ms` — дедлайн ожидания ack, а **не** пауза: при приходе ack
  ожидание завершается сразу (happy path — один RTT, ≈20 мс), при отсутствии
  ответа ждётся ровно `ack-timeout-ms`, после чего purge считается
  невыполненным, а перенос продолжается.

Host не задаётся: берётся из `recovery.source_local_ip`. Поле заполняется
на узле-источнике через `mod_tarantool`:

```xml
<addField>
  <param table="recovery" field="source_local_ip" type="varchar(64)"
         isNull="false" value="$${esl_ip}" in-line="true"/>
</addField>
```

`$${esl_ip}` — глобальная переменная с адресом узла, доступным по ESL
(`vars.xml`). Нужна именно глобальная: `in-line` резолвит через
`switch_core_get_variable`, поэтому channel-переменная `local_media_ip` не
подойдёт. При пустом `source_local_ip` (старые строки или не выполнена
миграция таблицы) purge источника пропускается с WARNING.

#### 6.3.1. Событие `handoff_takeover::sessions_purge`

Событие формирует ESL-коннектор target (`ht_esl_sessions_purge_batch()` в
`ht_esl.c`): `esl_event_create_subclass(ESL_EVENT_CUSTOM,
"handoff_takeover::sessions_purge")` + `esl_sendevent()`. Большой список
отправляется чанками по `HT_CHUNK_MAX` (1024) через одно соединение;
заголовок `uuids` (schema 1) по-прежнему принимается как fallback. Источник
принимает событие через `switch_event_bind_removable()` (класс
`SWITCH_EVENT_CUSTOM`, подкласс `handoff_takeover::sessions_purge`),
обработчик — `ht_on_sessions_purge()` в `ht_purge.c`; подписка живёт от `load`
до `unload`. Перед отправкой target подписывается на `sessions_purge_done` и
ждёт ack каждого чанка на том же соединении (§5.5.6).

| Заголовок | Обязателен | Смысл |
|---|---|---|
| `schema-version` | да | `2` для сетевых событий |
| `target` | да | `$${switchs_uuid}` узла-исполнителя; `target == self` → событие игнорируется |
| `source` | да | `$${switchs_uuid}` узла-источника; должен совпасть с локальным, иначе событие игнорируется (DEBUG) |
| `batch-id` | да | uuid, общий для всех чанков одной операции |
| `chunk-index` | да | номер чанка (с 0) |
| `chunk-total` | да | число чанков в батче |
| body | да | csv uuid сессий к гашению (≤1024); пустой body при наличии batch-заголовков — валидный пустой чанк |

Обработка: двухфазный purge по списку в отдельном detached-потоке
(сначала пометить все цели и их партнёров `suppress_bye`/`process_cdr=false`,
затем погасить), чтобы не блокировать доставку событий. Итог пишется в лог:
NOTICE `sessions_purge from <target>: batch=<id> chunk=<i>/<N> requested=… purged=… result=Ok`
или WARNING при таймауте/ошибке. Затем источник публикует `sessions_purge_done`
(body `cleaned:<csv>\nfailed:<csv>`) — по тому же соединению и локально.

Подписка для внешнего наблюдателя (ESL):

```
event plain CUSTOM handoff_takeover::sessions_purge
event plain CUSTOM handoff_takeover::sessions_purge_done
```

Требования: `event_socket` слушает на management-адресе, доступном с
target; ACL/пароль обязательны (иначе возможно несанкционированное
гашение сессий). ESL-клиент вкомпилируется в модуль (как в `mod_hash`),
поэтому зависимости от `mod_esl` нет.

---

## 7. Диагностика

| Что | Как |
|---|---|
| Счётчики | `handoff_takeover status` |
| История | `handoff_takeover list show [json]` |
| ESL-события | `handoff_takeover::takeover_done` / `::takeover_failed` / `::recovery_aborted` / `::sessions_purge` / `::sessions_purge_done` — поля и подписка в §5.5 |
| Транспорт ESL | `sessions_purge to <host>: purged=… failed=…` / `… failed (<err>)` / `sessions_purge from … result=Ok\|Failed` |
| DEBUG-лог переписи | `handoff_takeover debug on` |
| Логи ядра | `[CRIT] Duplicate UUID!` — не погашен локальный дубль |
| Логи модуля | `purge-all requested`, `cannot purge local ghost`, `row … was not resurrected` |

### 7.1. Уровни логов

| Событие | Уровень |
|---|---|
| `purge-all requested, N local session(s)` | NOTICE |
| партнёр помечен `suppress_bye` | DEBUG (`HT_DEBUG`) |
| сессия погашена / таймаут | DEBUG + поля отчёта |
| ghost не удалось погасить перед recover | ERROR |
| строка не восстановлена | WARNING |
| `profile <p> ports: checked=… kept=… remapped=… conflicts=… batch_hits=… failed=… db_dups=…` (сводка на профиль) | NOTICE |
| `uuid=<u> port=<ip>:<port> busy (<hash\|rtcp\|probe>), remapping` (дублирование `ip:port`) | NOTICE |
| `uuid=<u> port=<ip>:<old> -> <ip>:<new> remapped` (замена порта) | NOTICE |
| `uuid=<u> port=<ip>:0 (no port in metadata) -> <ip>:<new> assigned` | NOTICE |
| `port … action=keep` | DEBUG (`HT_DEBUG`, шумно) |
| `profile <p>: N port(s) kept without an allocator reservation (risk R14)` | WARNING |
| `profile <p>: N row(s) deferred (takeover=2), M port request(s) failed` | WARNING |
| `session snapshot failed, aborting the batch` | ERROR + `recovery_aborted` |
| `no RTP ports available on <ip>` | ERROR (строка → `takeover=2`) |
| `subscribed to handoff_takeover::sessions_purge` | NOTICE (при load) |
| `sessions_purge sent to <ip>:<port>: <csv>` | NOTICE |
| `sessions_purge to <ip>:<port> failed (<err>); the source keeps its sessions, continuing` | WARNING |
| `sessions_purge ignored: source=… self=…` / `target==self` | DEBUG (`HT_DEBUG`) |
| `sessions_purge from <target>: requested=… purged=… result=Ok\|Failed` | NOTICE / WARNING |
| `profile <p>: no source_local_ip, cannot ask the source to purge N session(s)` | WARNING |

Пояснение к WARNING `N port(s) kept without an allocator reservation (risk R14)`:
при `policy="check"` порты из metadata, признанные свободными по снимку и
probe, **сохраняются как есть**, но не резервируются в per-IP аллокаторе ядра
(`switch_rtp_request_port()` не вызывается). Ядро при последующем
`choose_port()` для новой сессии может выдать тот же номер, потому что в
аллокаторе он числится свободным; recovery применяет `local_media_port`
буквально и в аллокатор не заходит. Это best-effort: сейчас конфликта нет
(`conflicts=0`), но гарантии на будущее нет. Устраняется `policy="remap"`
(каждый порт берётся через аллокатор), `rtp-port-usage-robustness=true`
снижает вероятность; полное решение — API резерва конкретного порта (backlog).

### 7.2. Типовые проблемы

| Симптом | Причина | Решение |
|---|---|---|
| `[CRIT] Duplicate UUID!` | локальная копия не погашена | обновить модуль (в нём `purge`) или вручную `purge <uuid>` |
| CDR по погашенной ноге всё же ушёл | платформа строит CDR по ESL-событию `CHANNEL_HANGUP_COMPLETE` или через `reporting`-хук, а не CDR-модулем | фильтровать по `variable_process_cdr=false` в событии; CDR-модули, вызываемые в REPORTING, при `process_cdr=false` не запускаются. `force_process_cdr=false` не поможет — он читается внутри модуля и только включает b-leg |
| звонок завершается с BYE при `purge` | нет патча `mod_sofia` (`suppress_bye`) | применить `0030-handoff_takeover.patch`, пересобрать |
| медиа «пропало» после переноса, в логе `PROXY AUDIO RTP` с занятым портом | `policy="skip"` или `keep`, а порт занят внешним процессом | `policy="check"` + `probe="true"`; при повторе — `policy="remap"` |
| WARNING `N port(s) kept without an allocator reservation (risk R14)` | `policy="check"` сохранил порты, но не зарезервировал их в аллокаторе ядра | штатное поведение `check`; для устранения — `policy="remap"` (порт сменится) или `rtp-port-usage-robustness=true` |
| в `list show` растёт `deferred (takeover=2)` | пул портов исчерпан или снимок сессий недоступен | освободить порты (`uuid_kill` мёртвых), затем `takeover retry` |
| `-ERR uuid list: statement is too long` | квота > `HT_SQL_MAX_IN_UUIDS` (1000) | уменьшить квоту (батчинг — backlog) |
| `-ERR single-call takeover needs <queries>` | в конфиге нет секции `<queries>` | добавить секцию |
| `-ERR uuid … not found in recovery` | строки нет или `technology != sofia` | проверить `select * from recovery` |
| `-ERR uuid … is already owned by this node` | перенос на себя | штатный отказ |
| `-ERR no switchs_uuid on this node` | не задан `$${switchs_uuid}` | задать в `vars.xml` |

---

## 8. Ограничения

| Ограничение | Значение | Обход |
|---|---|---|
| `HT_SQL_MAX_IN_UUIDS` | 1000 uuid в одном `IN (...)` | уменьшить квоту; батчинг — backlog |
| `HT_MAX_ROWS` | 4096 строк за проход | повторный `takeover` добирает остаток |
| Политика портов | `keep` не помечает порт в аллокаторе (best-effort): возможна отложенная коллизия | `policy="remap"`; `rtp-port-usage-robustness=true`; API «зарезервировать конкретный порт» — backlog |
| Режим B (cross-wire) | не реализован | backlog |
| Шедулер сирот | не реализован | `purge all` вручную / Этап 4 |
| `purge all` | уничтожает и легитимные вызовы | применять только при возврате узла после раздела |
| Общая БД + split-brain | `CHANNEL_UUID`/`CHANNEL_DESTROY` ядра обновляют `channels`/`calls` **без** `hostname`: переименование/удаление на одном узле задевает строку другого. Единственная правка ядра — owner-scoped удаление `recovery` в untrack (§2.1, `0030-handoff_takeover.patch`); `channels`/`calls` остаются стоковыми | `purge` чистит свои строки по `hostname`, но штатные события ядра глобальны; при split-brain не полагаться на `channels`/`calls`, источник истины — `recovery` + `list sessions` |

### 8.1. Что не входит в модуль

- кластерный арбитраж (кто переносит) — `mod_handoff_cluster`;
- отбраковка RE-INVITE — `mod_sofia` завершает такую сессию сам;
- CDR-запись — формируется по выжившей сессии при hangup; по погашенным
  `purge` ногам CDR подавляется (`process_cdr=false`);
- TLS-пиннинг терминала, Record-Route через источник — операционные проверки стенда.

---

## 9. Проверено на стенде

Стенд: FreeSWITCH **v1.11.3**; в качестве системной БД (Core DB) —
[`mod_tarantool`](https://github.com/omnipbx/mod_tarantool) поверх Tarantool.

| Сценарий | Результат |
|---|---|
| `takeover <src>` / `<uuid>` | перенос работает |
| `purge <a-Leg>` / `<b-Leg>` | обе ноги без BYE; CDR по ним не формируется (`process_cdr=false`) |
| `purge all` | все сессии без BYE, NOTICE в логе, CDR-модули не вызываются |
| обратный перенос node01 → node02 → node01 | `Duplicate UUID` отсутствует, `recovery`-строка выживает |
| `takeover <src>` и `<uuid>` без ручного `suppress_bye` | `session_table` очищается, перенос в обе стороны |

Полный регресс — сценарии §15.2 спецификации (1–51).

---

## 10. Лицензия и автор

**Лицензия**: Mozilla Public License 2.0.

**Автор**: Filippov Anatoliy <error.email@mail.ru>

Модуль происходит от FreeSWITCH
(FreeSWITCH Modular Media Switching Software Library / Soft-Switch Application)
и использует его API (`switch_core_recovery_*` из
[`switch_core_sqldb.c`](https://github.com/signalwire/freeswitch/tree/v1.11.3/src/switch_core_sqldb.c), recovery-механизм
`mod_sofia`, `switch_rtp_request_port()` из
[`switch_core_port_allocator.c`](https://github.com/signalwire/freeswitch/tree/v1.11.3/src/switch_core_port_allocator.c),
ESL-библиотеку из `libs/esl`), но не содержит кода других модулей.
