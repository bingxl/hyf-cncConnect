# AGENTS.md - MTConnect CNC Data Collection

## Project Overview

A multi-system CNC data collection pipeline based on **MTConnect**. Each machine runs a
per-system collector that emits standard SHDR (push) data; an MTConnect agent aggregates
all collectors and exposes HTTP `/probe` `/current` `/sample`; a polling/statistics tool
stores samples in SQLite and reports machining time / produced parts / per-product output.

Supports FANUC (FOCAS2), MAZAK (MTConnect pull mode), offline SIM, and remote SHDR
passthrough. Independent from the `cnc_monitor` project (a sibling under `F:\code\cnc_test`).

本项目使用场景: 
1. 核心目的：数控机床的数据采集，给公司提供直观的数据图标，展示时间段内每台机床的加工数量以及实际开机时间与加工时间；
2. 机床状况：公司共70多台品牌不一的机床分布在多个部门，cnc部门的36台cnc机床，数车部分为走芯机的15台机器与走刀机的9台数控车床3台车铣复合机床

公司上班情况：
分两班倒，白班上班时间为周一到周六 8:30-20:30, 星期天不上班或者8:30-17:00
夜班周一到周六是 20:30-次日8:30 ， 星期天不上班


## Architecture

```
┌── Collector layer: one process per machine → unified SHDR output ──┐
│  FANUC:  fanuc_adapter.exe <ip> <focas-port> <shdr-port>          │
│          FOCAS2 (fwlib32) direct → SHDR                            │
│  MAZAK:  mazak_adapter.exe <ip> <mtconnect-port> <shdr-port>      │
│          MTConnect pull (Probe/Streams) → SHDR                     │
│  SIM:    cnc_sim.exe <shdr-port> <control-port>  (controllable)    │
│  SHDR:   passthrough — agent connects to remote SHDR directly     │
└──────────────────────────┬─────────────────────────────────────────┘
                           │ 127.0.0.1:7878+n
┌── Aggregation layer ──────▼─────────────────────────────────────────┐
│  agent.exe   Devices.xml generated from devices/<type>.xml templates│
│  HTTP: /probe /current /sample   JSON/XML                           │
└──────────────────────────┬─────────────────────────────────────────┘
                           │
┌── Application layer ──────▼─────────────────────────────────────────┐
│  mtc_stats (stream/poll/report)  running time / production / product │
│  program_service.exe  program catalog cache / jobs / upload gate     │
│  webserver.exe  web dashboard + /api/programs/* loopback proxy       │
└──────────────────────────────────────────────────────────────────────┘
```

## Key Files

| File | Purpose |
|------|---------|
| `src/adapter.cpp/hpp` | Adapter base class: socket SHDR server, datum registry, changed-value push loop, initial-data send |
| `src/device_datum.cpp/hpp` | MTConnect datum types: `Event`, `Sample`, `Condition`, `Execution`, `ControllerMode`, `PathPosition`, `Availability`, etc. |
| `src/server.cpp/hpp`, `src/client.cpp/hpp` | SHDR TCP server / client handling, heartbeats, framing |
| `src/service.cpp/hpp` | `MTConnectService` main loop + optional Windows service install (`install`/`run`/`debug` commands) |
| `src/string_buffer.cpp`, `src/condition_list.cpp`, `src/logger.cpp`, `src/minIni.c` | Shared helpers (SHDR line buffer, alarm condition list, logging, INI parsing) |
| `src/fanuc/fanuc_adapter.cpp/hpp` | FANUC FOCAS2 collector: connects, configures axes/spindles/macros/PMC/params, gathers positions/status/alarms/macro/PMC |
| `src/fanuc/FanucAdapter.cpp` | FANUC adapter entry point (`main`) |
| `src/fanuc/adapter.ini` | FANUC per-machine config: `[macros]` `[pmc]` `[params]` (e.g. part_total=#6712) |
| `src/mazak/mazak_adapter.cpp` | MAZAK MTConnect-pull collector; `mapTag()` maps remote `tag|value` lines to datum names |
| `src/webserver/webserver.cpp` | Optional web server (C++ rewrite, hosts `web/dist`, REST API over stats.db) |
| `src/db/db.hpp/cpp` + `src/db/stats_db.*` | 数据库抽象层：`Database`/`Statement` 接口 + SQLite 后端；统计建表/upsert/保留清理的后端差异集中在此，便于后续迁移 MySQL/PostgreSQL |
| `src/db/shard.hpp/cpp` | 班次月分库键共享函数：`shift_month_key(ts)`、`month_bounds(ym)`、`month_key_next`、`month_path` |
| `src/db/shard_migrate.hpp/cpp` | 显式分库迁移与校验（`--dry-run` / `--verify-only`），按班次月搬迁旧 `samples` 并核对行数/时间边界/哈希 |
| `src/programs/program_service.cpp` | 独立程序管理服务（仅监听 127.0.0.1:8090）：`programs.db` 缓存、刷新/下载/上传任务队列、按注释模糊检索、上传门禁与审计 |
| `web/src/pages/Programs.tsx` | 前端「程序管理」页：机台/路径树、注释检索、刷新、下载、上传确认弹窗 |
| `tools/genconfig.c` | Reads `jichuang.txt` → generates `agent/Devices.xml` (from templates), `agent/agent.cfg`, `agent/adapters.txt`, per-machine `adapter.ini` |
| `tools/mtc_stats.cpp` | `stream` (增量拉取 agent `/sample?from=<seq>` → SQLite `samples`)、`poll`（兼容旧 `/current` 快照）、`report`（加工时长分桶 / 产量差值 / 分产品）和 `migrate-shards`（显式分库迁移） |
| `tools/shdr_sim.c` | Offline SHDR simulator (push mode, fake FANUC-style data) |
| `tools/cnc_sim.c` / `tools/cnc_sim_ctl.c` | Controllable realistic CNC simulator (SHDR push + local HTTP control API) + control CLI |
| `tools/mazak_sim.c` | Offline Mazak pull-mode simulator (Streams/Probe/Changes commands) |
| `devices/fanuc.xml`, `devices/mazak.xml`, `devices/sim.xml`, `devices/shdr.xml` | Device model templates with placeholders `%NAME% %UUID% %IP% %PORT% %SHDRPORT%` |
| `jichuang.txt` | Machine list v2: `name,type,ip,port[,config]` |
| `build.bat` | Build everything (MSVC x86), caches vcvarsall path in `.vsbuild_cache` |
| `tools/mtc_ctl.cpp` | 服务控制台（`bin\mtc_ctl.exe`）：`start`/`test`/`stop`/`status`/`poll`/`web`/`report`，替代原 start/stop/status/test/view/start_poll/start_web/start_hidden/run_all 脚本 |

## Machine List (jichuang.txt v2)

```
# name,type,ip,port[,config]
#   type: FANUC | MAZAK | SIM | SHDR
ZXJ03,FANUC,192.168.11.186,8193          ; FANUC → FOCAS port
MZK01,MAZAK,192.168.11.200,7878          ; MAZAK → MTConnect port
SIM01,SIM,127.0.0.1,7878                  ; controllable simulator (cnc_sim.exe)
BRIDGE,SHDR,192.168.10.50,7878            ; remote SHDR passthrough
```

- **Adding a system type**: ① write a collector emitting standard SHDR (see `src/fanuc`,
  `src/mazak`) ② add a device template `devices/<type>.xml` ③ genconfig/mtc_ctl dispatch
  automatically by `type`.
- **FANUC per-machine config**: optional 5th column points to a custom `adapter.ini`
  (macro/PMC/param overrides). Default generated to `agent/adapters/<name>/adapter.ini`.

## Ports & Data Flow

- SHDR ports: `shdr_base_port` default **7878**, one per machine (`7878+i`).
- Agent HTTP: default **5000** (`mtc_ctl start [http_port] [shdr_base]` to customize).
- Agent reads adapters via `agent/agent.cfg` `Adapters {}` blocks (host 127.0.0.1 + shdr port).
  `SHDR` type bypasses local collectors — the agent connects to the remote host:port directly.

## Build

```bat
build.bat
```

- MSVC (`cl.exe`) via VS Build Tools：`fanuc_adapter.exe` 为 **x86**（`Fwlib32.lib` 要求），其余为 **x64**。
- Outputs in `bin/`: `fanuc_adapter.exe`, `mazak_adapter.exe`, `genconfig.exe`,
  `shdr_sim.exe`, `mazak_sim.exe`, `cnc_sim.exe`, `cnc_sim_ctl.exe`,
  `mtc_stats.exe`, `program_service.exe`, `webserver.exe`, `mtc_ctl.exe`.
- `Fwlib32.dll` copied to `bin/`; `agent.exe` copied from `../third_party/mtconnect-agent/bin`
  if present (warns otherwise — drop it into `agent/` manually).
- SQLite amalgamation built once into `bin/sqlite3.obj` (`SQLITE_THREADSAFE=0`).
- `webserver.exe` is a C++ rewrite of the stats web server (`src/webserver/webserver.cpp`).
- Build ends by deleting stray `*.obj` left in the project root (MSVC emits them to cwd).
- No separate lint/format/typecheck step; MSVC warnings treated as warnings only.

## Usage

```bat
build.bat                    % compile all (MSVC x86)
bin\mtc_ctl.exe start 5000 7878   % genconfig → collectors → agent → poll → web
bin\mtc_ctl.exe test 5000 7878    % offline demo (all SIM) + status table
bin\mtc_ctl.exe status [5000]     % process table + 机床连接表 + web health
bin\mtc_ctl.exe stop              % 停止 root 下的 agent/采集器/模拟器/poll/web
bin\mtc_ctl.exe report [bucket] [from] [to]   % 统计报表（默认 24h / 1800s）
bin\mtc_ctl.exe poll --alert-url <url> --alert-min 60   % 只启动统计采集
bin\mtc_ctl.exe web               % 只启动 webserver
bin\mtc_stats.exe stream 5000 stats.db 5000 90  % incremental stream (90d retention, hourly prune)
bin\mtc_stats.exe poll 5000 5 stats.db          % legacy /current snapshot
bin\mtc_stats.exe report stats.db 1800          % report
bin\mtc_stats.exe prune stats.db 90             % manual retention cleanup
bin\mtc_stats.exe migrate-shards stats.db --dry-run    % 显式分库演练（不写文件）
bin\mtc_stats.exe migrate-shards stats.db              % 停服备份后显式迁移
bin\mtc_stats.exe migrate-shards stats.db --verify-only % 迁移后核对
```

Check agent: http://127.0.0.1:5000/{probe,current,sample}

## Controllable Simulator (cnc_sim)

`cnc_sim.exe` simulates a 3-axis machining-center style FANUC machine and pushes
realistic SHDR data on `<shdr_port>` for the agent: program cycle (rapid / feed /
spindle / end), axis positions / commanded / loads, feed, spindle speed / load,
part counts (`part`, `part_current`, `part_required`, `part_total`), `tmmode`,
execution / mode / estop / alarm conditions (`servo`, `spindle`, `Xtravel`, ...).

Machine state is controlled over a local HTTP API on `<control_port>` (default
`shdr_port + 2000`):

```
GET  /                  -> command help
GET  /state             -> machine state (JSON)
POST /control           -> {"cmd":"start", ...}  (GET /control?cmd=... also works)

Commands:
  start | stop | hold | resume | reset
  estop | estop_release
  mode <AUTOMATIC|MANUAL|MDI>
  program <O1000|O2000|O3000>        (3 built-in part programs, product comment switches)
  alarm <none|spindle|servo|overtravel|overheat|comms|logic|motion|system>
  jog <axis> <dir> <dist>            e.g. jog X + 20
  mdi <axis> <dist>                  e.g. mdi Z -5
  set <key> <value>                  Fovr | SspeedOvr | part_required |
                                     part_total | part_current | product_index | spindle
  setpos <axis> <value>
```

Convenience CLI: `cnc_sim_ctl.exe <control_port> <command> [args...]`
(e.g. `cnc_sim_ctl 9878 start`, `cnc_sim_ctl 9878 alarm spindle`).
`mtc_ctl start` / `mtc_ctl test` launch `cnc_sim.exe` for SIM entries (control
port = SHDR port + 2000, printed at startup). Each program has multiple product names
(`programInfo`); the simulator switches to the next product every 10 completed
parts (`PRODUCT_SWITCH_PARTS`), and `/state` exposes `product_index` /
`parts_until_switch`.

## Stats Model (mtc_stats)

- `samples` table: `ts, machine, execution, mode, tmmode, program, comment, part_total`
  `PRIMARY KEY(ts, machine)`. Index on `(machine, ts)`.
- `stream`: 流式增量采集 —— 每次 `GET /sample?from=<lastSeq+1>&count=1000` 只拉取新
  事件，按响应事件 `sequence` 续传（`stream_state` 表持久化 seq / instanceId），
  重启或 agent 重启后自动 `/current` 快照重建基线。响应按块读取即时解析，兼容
  长连接流式 agent；`poll` 保留旧 `/current` 全量快照模式。
  `stream` 第 5 个参数 `prune_days>0` 时每小时清理一次过期采样（保留策略）。
- `mtc_stats` / `webserver` 的数据库访问统一走 `src/db/` 抽象层（SQLite 现役）；
  迁移 MySQL 时新增 `db_mysql.cpp` 并在 `db::open()` 分发，upsert 等方言 SQL
  已集中在 `stats_db.cpp`。webserver 每请求独立打开连接（SQLite 单线程编译，
  多线程共享句柄不安全；MySQL 后端可替换为连接池）。
- **采样按月分库（SQLite）**：`samples` 按“班次月”落到 `stats_YYYYMM.db`
  （与 `stats.db` 同目录）；`alarms` / `stream_state` 仍在主库 `stats.db`
  （stream 游标必须全局、报警要跨月保持 active）。
  - 班次月归属 = `localtime(ts - 08:30)` 所在月份（白班 08:30 起算新班次日），
    例：9/1 08:00 的数据属 **8 月**→ `stats_202608.db`。
  - 分库对上层透明：`db::open()` 返回分库门面（`Database`/`Statement`），
    `mtc_stats` / `webserver` 代码无需感知；写入按参数 ts 路由，
    带 ts 范围的读按月库顺序串联（同机台仍按 ts 递增），
    `COUNT/MIN/MAX`、`GROUP BY machine` 跨月合并。
  - `prune_samples`: 整月早于 cutoff 的月库直接**删文件**，边界月执行 `DELETE`。
  - 主库中遗留的旧 `samples` 使用 `mtc_stats migrate-shards` 在停服并备份后
    **显式迁移**（先 `--dry-run`，再正式迁移，再 `--verify-only`）；
    主库 `shard_months` 表登记已建的月库。启动时隐式迁移仅作为空库兜底，
    主库仍有大量样本时拒绝自动搬运，避免双进程竞争。
  - 仅 SQLite 后端分库；MySQL/PostgreSQL 后端保持单库语义。
- `alarms` 表：报警条件（Fault/Warning/Failed）与急停（EmergencyStop=TRIGGERED）
  由 stream/poll 采集入库，occurrence 以 (machine,item_id,first_ts) 唯一；
  webserver 提供 `/api/alarms/current`（当前报警）与 `/api/alarms/history`
  （历史），前端「报警」页展示。
- 通知：`stream` 第 6/7 参数 `alert_url` / `alert_min` 启用 webhook 告警
  （机床离线/恢复、采集断链/恢复，POST `{"text":"..."}` 通用格式）。
- `report` commands:
  1. **Machining time** per machine per bucket: sample counted as machining when
     `execution==ACTIVE && mode==AUTOMATIC`（自动模式实际运行时间；tmmode 只作
     展示字段，不再硬性过滤，避免车铣复合 M 模式漏计）；bucket aligned to wall-clock
     `ts/bucket_sec`. MachSec 由相邻样本时间差累加（样本 i 加工中则累加
     `ts[i+1]-ts[i]`，跨桶按边界拆分），对缺行/间隔不均比“样本数×平均间隔”稳健。
  2. **Power-on time & utilization**: `samples.power`（`Availability=AVAILABLE`=1，
     关机/断联=0，旧数据 NULL 视为开机）；开机时间同样按相邻样本时间差累加。
     **利用率 = 实际加工时间 / 开机时间**。相邻样本间隔超过 90s 视为断联，该时段
     不计入开机时间与加工时间。
  3. **Produced parts** = `part_total` positive-increment sum（相邻样本 `part_total`
     上升则累加差值；兼容计数清零/重启，如断电归零；首尾差值会漏算）.
  4. **Per-product** parts: walk samples per machine, group consecutive runs by `comment`
     (program comment), sum `part_total` deltas per product.

## FANUC Adapter Notes

- Datum names must match `devices/fanuc.xml` data item ids: `avail`, `estop`,
  `execution`, `mode`, `line`, `program`, `programInfo`, `block`, `pathFeedrate`,
  `pathPosition`, `part`/`part_current`/`part_required`/`part_total`, `tmmode`,
  condition ids `servo`/`comms`/`logic`/`motion`/`system`/`spindle`, and axis/spindle items.
- `execution` derived from `cnc_statinfo`: `run==3` (STaRT) → ACTIVE; HOLD/Wait → INTERRUPTED;
  STOP → STOPPED; else READY. `mode` from `aut` (5/6 → MANUAL, 0 → MANUAL_DATA_INPUT, else AUTOMATIC).
- `getProgramComment()` uses `cnc_rdprogdir3` fast path (top=program number) with a
  `cnc_rdprogdir2` paged-scan fallback; populates `programInfo` (or "UNKNOWN").
- Axis scale divisors from `cnc_getfigure`; positions from `cnc_rddynamic2` (machine & absolute).
- One FOCAS connection per machine — do not run `cnc_sampler.exe` against the same FANUC
  machine concurrently.

## Program Management (FANUC only)

- 架构：`webserver.exe` 同源代理 `/api/programs/*` → `program_service.exe`（仅 127.0.0.1:8090）
  → 各 `fanuc_adapter.exe` 的本机控制端口 `127.0.0.1:<shdr_port+1000>`；复用采集器
  已有的唯一 FOCAS 连接，不另开第二条连接。`mtc_ctl` 统一启停程序服务。
- 程序唯一键为 `(machine, path_no, prog_no)`；走心机路径 1/2 分别对应主轴/背轴，
  目录缓存按机台+路径原子替换，失败保留旧缓存；`programs.db` 与 `data/programs/`
  独立于统计库，`config.json` 的 `programs` 段控制端口、自动刷新周期与并发数。
- 注释检索基于本地缓存（`instr(comment_norm, ?)` 子串匹配，`%`/`_` 按字面量），
  不访问机床；刷新/下载/上传均为持久化任务，同机台串行。
- **上传安全**：`programs.upload.enabled` 默认 `false`，需显式开启并在
  `allowed_machines` 白名单内；`prepare` 只预检并返回一次性令牌，`confirm`
  需 `confirm:"UPLOAD"` 且覆盖已有程序须额外 `overwrite:true`；写前备份、
  写后回读校验、全程审计；刷新/下载/启动恢复/测试绝不触发上传，中断标记 `unknown`
  不自动重试。真实机床上传仅做人工单台单程序测试（无运动指令测试程序）。
- **上传实现细节**：
  - `prepare` 用 `normalize_upload_content()` 把内容规范成 FOCAS `cnc_download` 格式
    （LF 换行、首行 `Oxxxx` 程序号、结尾 `%`），自动补齐缺失的 O 号行/`%`，拒绝与目标冲突的程序号；
    预检同时拦截 MDI 模式（`aut==0`）。回读校验用 `nc_compare_key()` 忽略换行与首尾 `%`。
  - `fanuc_adapter` 的 `WRITE` 在目标程序已存在时先 `cnc_delete`（FOCAS 不允许覆盖已存在程序号），
    错误信息附带 FOCAS 返回码（如 `cnc_dwnend failed: EW_PROT(ret=7)`），`EW_BUSY` 重试；
    写失败且旧程序已被删除时 `program_service` 用备份自动恢复。
  - Web 预检通过后直接点「确认上传到机床」，无需输入操作员/UPLOAD；前端自动提交
    `confirm:"UPLOAD"` 与 `actor:"operator"`（后端校验保留）。`log/program_service.log`
    记录 prepare/confirm/任务结果与失败原因（stdout 无缓冲）。
- **下载存档目录**：`programs.download_dir`（默认 `data/program_downloads`）独立于旧
  `programs.storage_dir`（`data/programs`）。`store_file()` 按机床名前缀分类落盘：
  `zdj/<机床名>/O<prog>`（走刀机单路径）、
  `zxj/<机床名>/主轴|背轴/O<prog>`（走芯机双路径）、
  `other/<机床名>/路径<N>/O<prog>`（兜底，直接用程序名，不带哈希与扩展名）。目录创建与文件读写使用 UTF-8→宽字符 API
  以支持中文目录名；历史文件仍按 `files.storage_path` 读取。
- **Web 下载流程（仅服务端落盘）**：点击「从机床下载」只创建 download 任务，由 `program_service`
  从机床读取并落盘到 `programs.download_dir`，**不再从浏览器下载**（不调用 `window.open`）；
  任务 `progress` 含 `file_id/sha256/size/path`。前端完成后显示保存路径与「打开下载文件所在文件夹」
  按钮，调用 `POST /api/programs/reveal`（`{"file_id":N}`），`program_service` 按 `files.storage_path`
  解析服务器路径并执行 `explorer.exe /select,<path>` 打开所在文件夹（路径缺失 404 / Explorer 启动失败 500）。
  `GET /api/programs/files/:id` 保留给脚本直接下载，Web 界面不再使用。
- **上传程序交互（Web）**：`GET /api/programs/cached` 返回 `files` 表按 `(machine,path_no,prog_no)` 最新一条缓存文件列表
  （`id/machine/path_label/prog_no/name/size/sha256/fetched_ts/exists`）。`POST /api/programs/upload/prepare` 支持
  `content_hex`（本地文件）或 `file_id`（服务端缓存文件，服务端按 `storage_path` 直接读盘）二选一；程序号匹配兼容
  `O106`/`O0106` 前导零。前端上传弹窗来源用 `Segmented` 切换：
  ①「从已缓存程序选择」搜索并下拉选择服务器缓存文件（自动填入程序号）；②「本地文件」支持点击选择、拖拽文件到弹窗/页面
  （`drop` 事件，弹窗外页面也可拖入自动打开弹窗）、以及资源管理器复制文件后按 `Ctrl+V`（`document` 的 `paste` 事件读
  `clipboardData.files`/`items`，HTTP 非安全上下文下 `navigator.clipboard.read()` 不可用，Chromium 有时仅给出空壳 `Files`
  信号，需降级提示拖拽/选择）。上传入口按钮始终显示，无白名单机台时弹窗提示需在设置中开启上传并配置白名单。
- **筛选与排序**：`/api/programs` 支持 `category`（zxj/zdj/other，源自机床名前缀）、
  `axis`（main/back，仅 ZXJ 的 path 1/2）、`sort`（comment/prog_no，默认取
  `programs.default_sort`）。默认 `ORDER BY machine,comment_norm,path_no,prog_no`
  使同机床同注释紧挨着。前端保留左侧机台/路径树并叠加类别/轴筛选。
- **配置热重载**：`config.json` 新增 `programs.download_dir`、`programs.default_sort`、
  `programs.list_page_size`、`web.dashboard_range_hours`。`program_service` 按文件
  mtime 自动重载 `cfg::Config`（`g_cfg_mu` 保护，读取走 `cfg_snapshot()`），
  webserver 通过 `GET/POST /api/settings` 提供白名单读写（改前备份 `config.json.bak`，
  敏感项需 `confirm_sensitive:true`）。前端新增 `web/src/pages/Settings.tsx` 与
  `web/src/pages/Help.tsx`（按模块使用说明）。

## MAZAK Adapter Notes

- `mazak_adapter.cpp mapTag()` maps the remote Mazak `tag|value` lines to datum names
  (e.g. `Xact`, `part_total`, `execution`, `mode`). Extend `mapTag()` + `devices/mazak.xml`
  together when adding fields.
- New TCP connection per poll round (`connect` → `getData` → `endRound`); socket stays
  AVAILABLE between rounds so the agent retains last values. SO_RCVTIMEO=3000ms skips slow rounds.
- `mazak_sim.exe` is the matching offline test endpoint.

## Conventions & Gotchas

- All collectors reuse the AMT-derived adapter framework in `src/` — keep shared code there
  rather than duplicating in a new collector.
- `.gitignore` covers generated artifacts: `agent/agent.cfg`, `agent/Devices.xml`,
  `agent/adapters.txt`, `adapters.txt`, `log/`, `.vsbuild_cache`, `stats.db`.
- `bin/`, `agent/` binaries and `web/node_modules` are gitignored (check root `.gitignore`).
- 服务启停统一走 `mtc_ctl.exe`（隐藏窗口、日志重定向到 `log/`）；`build.bat` 是唯一保留的批处理。
- `mtc_stats` is a C++ utility — avoid platform-specific libs beyond WinHTTP/SQLite.
- **本机透明加解密（构建/部署必读）**：本机存在按进程判定的透明加解密机制（文件落盘密文头
  `88 7D 1C xx`，透明读取仅对白名单进程生效）。
  - `node.exe`（Vite/tsc 构建）写入 `web/dist/` 的新文件落盘即**密文**；
  - `webserver.exe` 不在白名单：读取这些文件得到密文，HTTP `/` 与 `/assets/*` 返回乱码（页面空白）；
  - `python` 属于可透明读写的进程：可读到明文；**新建**文件写入为明文，但**原位置覆盖**已加密文件
    会保留加密属性（仍为密文），必须“写入新临时文件 + `os.replace` 原子替换”才能落盘明文；
  - `bash`/`xxd` 读到的是原始密文，直接 `cp` 会把密文原样搬运，不能用来复制构建产物。

  因此 `web/package.json` 的 `build` 必须保留末尾的 `python fix-dist.py`：
  `tsc -b && vite build` 之后由 Python 遍历 `web/dist/`，逐文件“解密读取 → 写临时文件 → 原子替换”
  完成明文落盘，并从 `web/index.html` 重建带哈希资源引用的 `dist/index.html`；发布目录就是
  `web/dist/`（`config.json` 的 `web.web_root` 保持 `web/dist`，勿再另设 `data/web_dist`）。
  任何新增的构建产物（如 public 拷贝的 svg/字体）都由该脚本统一重写，不要在 Node 脚本里做文件操作，
  也不要跳过该步骤；改动前端后需 `npm run build` 再重启 `webserver`（或刷新页面即可，静态文件每次请求直读磁盘）。
  替换/手工放置前端文件时，同样需用 Python 重写或经 `fix-dist.py` 处理后再交给 webserver 托管。
