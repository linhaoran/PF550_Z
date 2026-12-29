# Changelog

All notable changes to **PF550_Z** are documented here.
Branch & board policy:
- `main` branch + `vX.Y.Z` annotated tags -> archived in `releases/` -> flashed to **PROD（日常用板）**
- `dev` branch -> experimental work -> flashed to **DEV（开发板 `0B7464E802311687`）**

---

## [Unreleased] - 2026-12-29
### Added
- **固件与 USB Shell 加固**（`src/ble_sync.c`、`src/dual_adv.c/.h`、`src/rower_central.c/.h`、`src/main.c`）：
  - `ble_sync.c` 新增 `json_escape_str()`，对 `SCAN` 返回的通配符与空口 BLE 设备名做 JSON 安全转义。
  - `dual_adv.c/.h` 新增线程安全 `dual_adv_is_id_enabled()`；`SYS` 快照与 `pf stat` 均将禁用下行通道准确回报为 `"DIS"`，并安全转义/展示 `rower.name`。
  - `rower_central.c/.h` 扩展 `rower_central_set_rx_filter()` 接收 `pf550_name` / `pm5_name` / `ftms_name`，连同默认名与 `PF550-Sync` 一并纳入防自连排除列表。
  - USB Shell 新增 `pf cfg set <key> <val>`（支持带空格广播名如 `PM5 430550012 Row`，落盘即时生效）与 `pf scan [pattern]`（4s 主动实扫表头并打印表格）。
- **工具链与自动化管线**（`tools/`）：
  - 新增纯标准库工具 [tools/agy_queue.py](tools/agy_queue.py)（`list` / `extract` / `sync` / `done`）与 `.\tools\dev.ps1 agy-queue`；`sync-coach` / `ai-merge` / `sync-raw` / `daily-sync` 完成后自动静默对账并回填 `"done"`。
  - 新增纯标准库只读全链路体检 [tools/doctor.py](tools/doctor.py) 与 `.\tools\dev.ps1 doctor [-Strict]`（Git / NCS / nrfutil / `ant_key_local.h` 存在性 / 三份 UF2 / venv / `.secrets.local.json` 零泄露 / Drive 挂载与体能时效 / `reports_index` 一致性 / `agy_queue` / `clasp` 绑定）。
  - `tools/pull_board.py` & `tools/dev.ps1`：`pull -Ble` 新增 `-Sys` / `-Flush` / `-Cfg` / `-CfgSet` / `-CfgReset` / `-ScanPattern` / `-NoPull`。
  - `tools/rowing_analyzer.py` 新增 `batch-extract` / `.\tools\dev.ps1 sync-raw`（自动配对同时间戳 `.log`、幂等跳过既有报告、重提保留 AI 点评）。
  - `tools/multisport_analyzer.py` 新增 `sync-recent` / `.\tools\dev.ps1 sport-sync`（自动跳过划船与已归档 `activity_id`，避免重复请求 API）。
  - `tools/dev.ps1` 新增 4 阶段容错汇总 `daily-sync`（体能 → 划船补提 → 跨项补提 → 索引镜像与 `agy_queue` 对账）。
  - `tools/ble_verify.py` & `tools/dev.ps1` 扩展第 4 路 `PF550-Sync` 验证（`--target sync` / `-BleTarget sync`，断言无业务服务泄漏并探测 `VER/STAT/SYS/CFG` v2）。
  - `tools/coach_brief.py` 新增 `validate_ai_brief()` 与 `--check`（Schema、零原始大数组泄漏与 24 KB 字节预算自检）。
  - `tools/sync_wellness.py` 新增 `--status`（`wellness -Status`）与 `tools/init_wellness_history.py` 新增 `--summary`（`wellness-init -Summary`），零联网/零读密钥输出最新就绪度与 `d30/d90/d365` 长期基线表（已校准真实字段 `first_date/last_date/sleep_h.avg/steps.avg/ctl.peak/weight_kg` 与 `load_7d`）。
  - `tools/serial_monitor.py` 新增 `--list-ports`（高亮 `[PF550_Z]` `VID=0x2FE3`）与 `--cmd "a; b"` 分号多命令发送。
- **Web 工作台与 Google Apps Script 云端升级**：
  - [tools/pf550_studio.html](tools/pf550_studio.html)（`?v=20261229n`）+ `tools/studio/*.js`：
    - `#lab`：顶部数据集速览条（`#labDatasetStats`）、键盘导航（`↑/↓/←/→/j/k`、`Home`/`End`、`P`）、3 项一键快跳（峰值最高 / 最深凹陷 / 最贴理想）与主图 PNG 导出；
    - `#device`：`SYS` 卡片彩色 `CONN`/`ADV`/`DIS(禁)`/`OFF` 与 `rower.name` 展示，USB 串口新增 `pf ver` / `pf cfg` / `pf scan` / `pf log stat` / `pf log list` 快捷按钮；
    - `#coach`：侧边栏搜索、未复盘筛选、键盘导航（`↑/↓/j/k`、`1`/`2`）、一键复制本场复盘命令、双版本 Markdown 导出与历史趋势汇总 CSV（UTF-8 BOM）导出；
    - 全局顶栏新增「⌨ 快捷键」速查弹窗（`?` / `Esc`）。
  - [tools/pf550_sync.html](tools/pf550_sync.html)：`SYS` 彩色 `DIS(禁)` 与 `rower.name` 展示、单桨预览新增「🏔 峰值最高桨」/ 手机左右滑动切桨 / 桌面 `←`/`→` 快捷键、传输日志新增「📋 复制日志」。
  - [tools/gas_coach_ui.html](tools/gas_coach_ui.html)（已原地部署 **`@15`**）：补齐搜索、报告与原始日志双重未复盘筛选、键盘快捷键、Markdown 导出与趋势汇总 CSV 导出。
  - [tools/gas_wellness_sync.gs](tools/gas_wellness_sync.gs)：自动清理 `raw_logs_meta.json` 中已删除文件的陈旧缓存。
  - [tools/gas_log_upload.gs](tools/gas_log_upload.gs)（已原地部署 **`@3`**）：增加 JSON 对象校验并返回 `overwritten` 与 `updated_at`（保持严格只写）。
- **测试与文档同步**：
  - [tools/test_protocols.py](tools/test_protocols.py) 由 **32 项扩展至 60 项**（含固件运维契约、双 Tab UI、`doctor` 密钥零泄露、`agy_queue`、批提取、`ble_verify`、合并冲突标记守卫等）。
  - 同步更新 `README.md`、`USER_MANUAL.md`、`tools/README.md`、`HANDOFF.md` 与 `.agents/skills/rowing-coach-analysis/SKILL.md`。

---

## [3.5.0] - 2026-12-29 (tag `v3.5.0` @ `6744969`)
### Added
- **上行 / 下行信号设置与通配符实扫选型（零分区改动）**：
  - 扩展 A 区拆分持久化记录（`CFG`、`CFG_RX`、`CFG_PF`、`CFG_PM5`、`CFG_FTMS`、`CFG_RESET`），支持配置上行划船机表头匹配模式（通配符 `*`/`?` 或指定名称，强制排除自身广播名）与下行四路独立开关 + 名称/设备号（船道 APP ≤15B、ErgData ≤24B、FTMS ≤15B、ANT+ 1–65535）。
  - `rower_central.c` 新增 4s 主动 `SCAN [pattern]` 实扫探针；`dual_adv.c` 与 `ant_fec.c` 支持运行期动态刷新广播名/设备号与开关；`SYS.rower` 返回最近连接表头名。
- **硬件触点 RESET 与连续崩溃自动回滚**：
  - nice!nano v2 左侧相邻焊盘 **`GND + 017` (`P0.17`)** 支持通电运行中热短接 ≥1s（或开机 250ms 消抖）触发蓝灯快闪 5 下、立即刷盘 `CFG_RESET` 并冷重启恢复出厂配置（保留 B 区训练日志）；`NRF_POWER->GPREGRET2` 提供 15s 内连续 3 次异常重启自动回滚保护。新增 USB Shell `pf cfg [reset]` 与 BLE `CFG reset`。
- **Web 运维抽屉两段式重构**：[tools/pf550_sync.html](tools/pf550_sync.html) 与 [tools/pf550_studio.html](tools/pf550_studio.html) + [tools/studio/device_sync.js](tools/studio/device_sync.js)（`?v=20261229d`）统一拆分为「🎛 运行参数与运维」「📡 上行 / 下行信号设置」双 Tab、对齐 4 行滑动开关表单、悬停/聚焦动态提示条与违规禁保存，并将长说明收纳为折叠块。
- **三级校时可信度与防倒流（零结构体膨胀）**：复用 64B `fl_sess_hdr.tz_qhr`（`-127` = `FL_TZ_UNCHECKED`，`-128` = `FL_TZ_UNKNOWN`）；新增船道 App `0x23` 校时帧（P1 可信锁定，同 `PF550-Sync TIME`）与物理表头 `FEC2` 水位线校验兜底（P2），表头时间倒流或跳变 >1 年时标记 `_unchecked` 且不污染水位线。
- **确定性防重文件名 + 重拉保留既有 AI 点评**：`pull_board.py`、`pf550_sync.html`、`studio/device_sync.js` 统一以训练开始时间（`YYYYMMDD_HHMMSS` / `*_unchecked` / `notime`）命名，彻底消除重复副本；`rowing_analyzer.preserve_existing_ai()` 确保重拉/重提取自动保留既有 `standard+strict` 双版本点评。
- **AI 精简摘要包闭环与 Token 直降 ~94%**：新增 `tools/coach_brief.py`（~6–11 KB，确定性 `strict_audit` + 最新恢复基线 + 历史横向/跨项对比），挂入 `pull` / `extract` / `extract-overall` 自动生成；新增 `.\tools\dev.ps1 ai-brief`（`-Copy`）与 `ai-merge`（UTF-8 BOM / 代码块安全 + 自动 `sync-coach`）；全部 6 个 AI 教练 Skill 强制仅读取精简包；三大拉取入口增加「0 AGY 额度 · Gemini App 3 步复盘」提示。
- **Google Drive 私人在线教练升级**：`gas_wellness_sync.gs` 默认切换 `gemini-flash-latest`（503/429 快速降级 `gemini-flash-lite-latest`）、单次请求输出完整 5 维双版本（`maxOutputTokens: 4096` + `elapsed_ms`）、新增 `raw_logs_meta.json` 增量缓存、`extractRowingReportInGas_()` + `analyzeRawLogInCloud()`（`⚡ 云端` 一键提取+点评）、`enqueueAgyReview()`（`🤖 AGY` 本地队列 `agy_queue.json`）；`gas_coach_ui.html` 支持短日期+`HH:mm`、悬停副信息与 3 级主键/指纹实时对齐。
- **`clasp` CLI 云端部署与 BLE 扫描加固**：`tools/dev.ps1 gas`（push/deploy/status）；`prj.conf` 与 `src/rower_central.c` 增大可丢弃事件与扫描缓冲、`src/ble_sync.c` 开机 15s 静默窗口。
- **COACH v2 黑匣子与无线 `PF550-Sync`**：128 KB 逐桨 64B 二阶 4-bit DPCM2（最高 78 点力曲线）+ 第 4 路 BLE 无线拉取（IEEE CRC32 校验 + 8s 防中断倒计时保护）。
- **全项耐力 AI 教练平台（5 位双版本 AGY Skill）**：新增 `tools/multisport_analyzer.py`（Intervals.icu + Garmin Personal API + 零依赖 `.FIT` 二进制解析）与骑行/跑步/游泳/综合 4 个教练 Skill，统一产出「常规版 + 严肃版」双版本复盘报告。
- **Intervals.icu + Garmin 6.6 年体能基线与 GAS 24/7 云端同步**：新增 `sync_wellness.py`、`init_wellness_history.py`、`gas_wellness_sync.gs`。
- **Web 职责拆分（GitHub Pages 极简采集器 + Google Drive 私人教练）**：
  - GitHub Pages 精简为单文件蓝牙拉取器 `tools/pf550_sync.html`（含单桨力曲线抽查与可选只写上传桥 `tools/gas_log_upload.gs` 一键直传 Drive），完全不含个人报告；
  - 在线 AI 教练托管至私有 Google Apps Script（`gas_wellness_sync.gs` + `gas_coach_ui.html`，`Only myself` 仅自己可见），新增 `.\tools\dev.ps1 sync-coach` 本地一键镜像到 Drive。

## [3.4.2] - 2026-12-23
### Added
- **固件版本与硬件序列号自报**：
  - 新增根目录 `VERSION` 单一版本源，`CMakeLists.txt` 编译期自动生成 `pf550_version.h`（注入版本号、Git 短 SHA + `-dirty` 标记、当前分支名、编译时间）。
  - 固件新增 `pf ver` 串口命令，并在启动日志、`pf stat` 与黑匣子 A 区 `BOOT` 记录中自动输出版本号、Git SHA 与 nRF52840 16 位芯片硬件序列号（`HW-ID`，与 UF2 USB 序列号一一对应）。
- **双板版本管理与防误刷体系**：
  - 初始化本地 Git 双分支（`main` 稳定 / `dev` 开发）与标签管理，建立 `boards/boards.json` 双板台账（DEV 开发板 `0B7464E802311687` / PROD 日常用板）。
  - 升级 `tools/dev.ps1`：新增 `board`（识别并登记当前连接板卡）、`release`（校验 `main` 干净树 + 单测 + 编译 + SHA256 归档到 `releases/vX.Y.Z/` + 打 Git Tag）、`releases`（列出历史归档），并在 `flash` 中增加日常用板防误刷拦截与按版本一键回滚（`-Target prod -Version vX.Y.Z`）。

## [3.4.1] - 2026-12-22
### Changed
- **ANT+ FE-C 完全独立**：解除 `trigger_global_stop` 对 ANT+ 的联动，移除 `FE_STATE_FINISHED (0x40)`，起划后持续维持 `IN_USE (0x30)` 并跨课程单调累加距离与桨数，由 Garmin 手表独立控制起止。
- **消除建链 `reason 0x3e` 假报错**：在 `disc_cb` / `subscribe_all` 中校验连接态，避免建链失败触发误报 `<err> Rower missing 0x2AD1`。

## [3.4.0] - 2026-12-22
### Changed
- 全仓 9 项 P0/P1/P2 并发与稳健性加固：`flight_log` 大缓冲移入静态 BSS、`pm5_service` 状态变更无锁投递主线程 + 飞轮停稳自动退回 `READY`、`rower_central` 拨号防并发重扫、`pf550_service` 结算帧永不丢弃、`ant_fec` 全量自旋锁保护、启用 10s 硬件看门狗 `CONFIG_WATCHDOG=y`。

## [3.3.0] - 2026-12-22
### Added
- 片内 1 MB Flash 双区黑匣子（A 区 28 KB 总账 + B1 80 KB 常规池 + B2 48 KB 异常保险箱 + 24 KB RAM 零射频干扰落盘 + `pf log` 命令组）。

## [3.2.0] - 2026-12-22
### Fixed
- Central 改为 PPCP 区间素数间隔 `21.25ms / lat=0 / to=4000ms` + 扩大 SDC RX/TX 缓冲池，彻底根治 100s 周期锁相堵死与表头重启（2520m 实测 0 错误 0 丢包）。
- ANT+ FE-C Page 16 恢复发送 `0xFF` 切断 Garmin F255 心率锁死回环。

## [3.1.0] - 2026-12-22
### Added
- 从物理表头 `FEC2 (41 00 / 41 0B)` Byte 8 提取心率并同步输出至 PM5（ErgData）与标准 FTMS（MyWhoosh）；探测并记录表头 GAP PPCP 参数。

## [3.0.0] - 2026-12-21
### Added
- 15 分钟无拉桨真断链休眠 + `WAIT_OFF` 被动监听防表头亮屏；ErgData 0.1s 精确平均配速；Central `2M PHY / +8dBm / MTU=200 / DLE=204B`。
