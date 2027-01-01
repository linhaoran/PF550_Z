# PF550_Z PC 端开发与自动化测试工具链

本目录包含面向 `nice!nano v2 (nRF52840 / S340 6.1.1 UF2)` 的全套 PC 端调试、烧录、串口日志采集、蓝牙三路自动化验证与离线协议单测工具，统一通过 `.\tools\dev.ps1` 调用。

---

## 目录结构

| 文件 | 作用 |
| --- | --- |
| `dev.ps1` | 统一 PowerShell 入口（编译 / UF2 校验 / 自动刷机 / 串口监视 / PC 蓝牙自动化测试 / 协议单测） |
| `serial_monitor.py` | 智能 USB-C 串口日志监视器（自动识别 `VID=0x2FE3`、`--list-ports` 列出串口、`--cmd "a; b"` 分号多命令、掉线自动重连、毫秒时间戳、彩色分级、正则过滤、纯净 UTF-8 日志落盘与诊断汇总） |
| `pf550_sync.html` | **GitHub Pages 极简 nRF52840 蓝牙日志与运维工作台**（`https://linhaoran.github.io/PF550_Z/`，单文件零依赖、零个人隐私）：全面支持 `PF550-Sync` v2 JSON 协议（自动 `TIME` 校时、`SYS` 实时电台/电量快照、`FLUSH` 立即落盘、两段式运维抽屉：`CFG` 休眠与夜间灯效持久化 + **上行/下行信号设置**、通配符 `SCAN` 实扫选型、四路独立开关与悬停/聚焦强校验、`WAKE`/`LED`/`REBOOT`/`BOOT UF2`、缺包区间精准补传、Flash 水位与 DEV/PROD 识别、增量同步记忆、RPE 体感备注、单桨力曲线抽查、A 区事件过滤、二次确认 `CLEAR`、CSV 导出/分享及一键直传 Google Drive） |
| `pf550_studio.html` + `studio/` | PC 本地完整 Web 工作台（`.\tools\dev.ps1 studio` / `lab` / `coach`）：集 **🔬 力曲线逐桨实验室**、**📡 设备与日志采集（BLE + USB Serial）** 与 **🏆 全项 AI 复盘教练** 于一体 |
| `pull_board.py` | 板载黑匣子拉取与无线运维 CLI（`.\tools\dev.ps1 pull [-Ble]`）：支持 USB 串口与无线 `PF550-Sync` 二进制拉取（含 CRC32 校验、COACH v2 78 点 DPCM2 解码、8s 保持保护与 A 区事件导出），以及 `--sys` / `--flush` / `--cfg` / `--cfg-set` / `--cfg-reset` / `--scan` / `--no-pull` 无线运维 |
| `rowing_analyzer.py` | 划船定量分析与双版本 AI 报告合成 CLI（`extract` / `batch-extract` / `merge-ai` / `index`）：确定性提取分段、凹陷聚类与固件健康指标，支持幂等扫描目录补提取缺失报告与精简包（`.\tools\dev.ps1 sync-raw`），合并 `standard` + `strict` 双版本并重建多项目兼容的 `reports_index.json` / `reports_bundle.js` |
| `multisport_analyzer.py` | 全项耐力量化分析器（`list` / `extract` / `sync-recent` / `extract-overall` / `merge-ai`）：纯 Python 标准库直连 Intervals.icu + Garmin Personal API 单场明细/分段/流数据，支持幂等批量补提取近期跨项运动（`.\tools\dev.ps1 sport-sync`），内置零依赖二进制 `.FIT` 解析器 |
| `coach_brief.py` | AI 复盘精简摘要生成器（由 `extract` / `extract-overall` / `pull` 自动调用，也可通过 `.\tools\dev.ps1 ai-brief` 按需刷新）：输出 ~6–11 KB 紧凑 JSON（`logs/ai_brief_*.json`，体积直降 ~94%；`overall` 综合复盘保留最多 31 天 `daily_trend` 逐日表与逐日 `strict_audit` 摘要），并支持 `--check` Schema / 无原始大数组 / 体积预算自检 |
| `doctor.py` | 只读全链路健康体检（`.\tools\dev.ps1 doctor [-Strict]`）：校验 Git/NCS 工具链/`ant_key_local.h` 存在性/UF2 基址与容量/Python venv/`.secrets.local.json`（绝不打印密钥值）/Drive 挂载与体能时效/`reports_index` 一致性/报告同步差集/`agy_queue` 待办与 `clasp` 绑定 |
| `agy_queue.py` | Google Drive `agy_queue.json` 本地消费与自动对账工具（`.\tools\dev.ps1 agy-queue`）：支持 `list` / `extract`（批量提取待办并生成 `ai_brief_*.json`）/ `sync`（`sync-coach` 与 `ai-merge` 后自动将已完成 AI 点评的条目标为 `done`）/ `done` |
| `sync_wellness.py` | 日常多源体能与恢复同步工具（`.\tools\dev.ps1 wellness [-Status]`）：纯标准库读取本地 `.gitignore` 密钥同步最近 14 天 **Intervals.icu** 与 **Garmin** 数据，支持 `--status` 零联网离线查看最新就绪度快照 |
| `init_wellness_history.py` | 首次多年历史初始化回溯脚本（`.\tools\dev.ps1 wellness-init`）：分块拉取多年 Intervals.icu 与 Garmin 历史生成 `wellness_history.json` / `wellness_baseline.json`，并支持 `--summary` 离线打印 `d30/d90/d365` 长期基线汇总表 |
| `gas_wellness_sync.gs` + `gas_coach_ui.html` | **Google Drive 24/7 云端体能同步 + 私人在线 AI 教练 Web App**：部署到 `script.google.com`（`Only myself` 仅自己可见），定时同步 Intervals.icu + Garmin 至 `中转/划船机/wellness/`，并提供手机/电脑随时可看的私有全项双版本 AI 教练看板（支持页内刷新体能、上传日志与可选服务端 Gemini 点评） |
| `gas_log_upload.gs` | 可选独立**只写（Write-Only）上传桥**：`UPLOAD_TOKEN` 强校验、JSON 对象校验、返回 `overwritten` / `updated_at`，供 GitHub Pages `pf550_sync.html` 一键直传 `pf550_ble_*.json` 到 Google Drive `中转/划船机/`，不读取任何个人数据 |
| `secrets.example.json` | 本地密钥模板（复制为被 `.gitignore` 忽略的 `tools/.secrets.local.json` 填入真实 API Key） |
| `ble_verify.py` | Windows PC 端蓝牙自动化验证器（基于 `bleak`）：支持三路业务身份（`pf550`/`pm5`/`ftms`）及第 4 路 `PF550-Sync`（`--target sync`）MAC 唯一性、GATT 严格隔离断言、逐字节解析与 `PF550-Sync` v2（`VER`/`STAT`/`SYS`/`CFG`）协议探测 |
| `test_protocols.py` | 离线 `pytest` 单元测试（60 项）：覆盖 PF-R550 / PM5 / CSAFE / SIG FTMS / COACH v2 DPCM2 / BLE Sync CRC32 / `ble_verify --target sync` / UF2 / `doctor --strict` / `serial_monitor` / `batch-extract` & `sport-sync` & `daily-sync` / `wellness --status` & `wellness-init --summary` / 上下行信号设置与 JSON 转义·防自连 / USB `pf cfg set`·`pf scan` / Studio 串口快捷按钮·快捷键速查弹窗 / Web 双 Tab 运维与 `DIS` / Lab·Coach·GAS·Pages 全量交互与 CSV·Markdown 导出 / GAS 上传桥与缓存清理 / `agy_queue` 对账 / `coach_brief --check` / 无冲突标记守卫 |
| `requirements.txt` | 锁定的 Python 依赖（`pyserial` / `bleak` / `pytest`），运行于隔离虚拟环境 `tools/.venv/` |

---

## 快速开始

> 虚拟环境 `tools\.venv` 已配置完成；如需重建或在新电脑初始化，运行：
> ```powershell
> .\tools\dev.ps1 setup
> ```

### 1. 智能串口日志监视（最常用）

```powershell
# 自动识别板子（VID=0x2FE3），插拔/重启/刷机自动重连，完整日志自动保存到 logs/pf550_YYYYMMDD_HHMMSS.log
.\tools\dev.ps1 monitor

# 只在终端高亮显示匹配关键字的行（logs/ 里仍会保存全量日志）
.\tools\dev.ps1 monitor -Filter "STAT|ERR|FEC1|SET_SCREENSTATE|FTMS CP|PM5 DBG"

# 指定端口或定时抓取 60 秒后自动退出并打印汇总
.\tools\dev.ps1 monitor -Port COM12 -Duration 60
```

### 2. PC 端蓝牙三路自动化验证（不依赖手机 App）

利用 Windows 电脑自带蓝牙直接连接板子，一键排查“扫不到 / GATT 串台 / 数据没更新 / 多路并发互相干扰”：

```powershell
# 全套测试：scan -> gatt 隔离断言 -> data 逐字节解包 -> concurrent 三路同时连接压测
# 自动在 logs/ 下生成 ble_verify_all_YYYYMMDD_HHMMSS.json
.\tools\dev.ps1 test-ble

# 仅检查三路广播与 MAC 唯一性
.\tools\dev.ps1 test-ble -Mode scan

# 仅检查三路 GATT 严格隔离（确认船道无 PM5 服务、PM5 无 0x1826/FEC0、FTMS 无私有服务）
.\tools\dev.ps1 test-ble -Mode gatt

# 仅检查某一路的实时数据帧与控制指令响应（监听 10 秒）
.\tools\dev.ps1 test-ble -Mode data -BleTarget pm5 -Seconds 10
.\tools\dev.ps1 test-ble -Mode data -BleTarget pf550 -Seconds 10
.\tools\dev.ps1 test-ble -Mode data -BleTarget ftms -Seconds 10

# 仅跑三路并发连接稳定性测试（持续 15 秒）
.\tools\dev.ps1 test-ble -Mode concurrent -Seconds 15
```

### 3. 离线协议与固件产物单元测试（无需接硬件）

```powershell
.\tools\dev.ps1 test-unit
```

### 4. 编译、UF2 安全校验、双板防误刷与发布归档

```powershell
# 查看双板登记状态（boards/boards.json）并识别当前插着的板卡（支持 UF2 模式或运行态 pf ver）
.\tools\dev.ps1 board
.\tools\dev.ps1 board -Register prod   # 首次插上旧板时登记为日常用板

# 校验当前 build/zephyr/zephyr.uf2 是否匹配 S340 (0x00031000 / 0xADA52840 / <=624KB)
.\tools\dev.ps1 verify

# 编译真机透传版 / 桌面模拟版（编译后自动执行 verify）
.\tools\dev.ps1 build
.\tools\dev.ps1 build -Sim -Pristine

# 在 main 分支打包归档稳定版（单测 + 编译 + SHA256 归档到 releases/vX.Y.Z/ + 打 Git Tag）
.\tools\dev.ps1 release
.\tools\dev.ps1 releases

# 一键刷机（带双板序列号防误刷保护）
.\tools\dev.ps1 flash                                # 刷当前 build 到开发板（若插的是日常板会自动拦截）
.\tools\dev.ps1 flash -Target prod                   # 给日常用板刷最新稳定归档版
.\tools\dev.ps1 flash -Target prod -Version v3.4.2   # 给日常用板刷入/回滚到指定历史归档版
.\tools\dev.ps1 flash -NoMonitor                     # 仅刷机，不自动打开串口监视
```

---

## 日志与报告输出

所有运行日志、蓝牙测试报告与个人体能恢复数据统一保存在仓库根目录 `logs/`（已加入 `.gitignore`，不会污染 Git）：
- 串口日志：`logs/pf550_YYYYMMDD_HHMMSS.log`（已去除 ANSI 颜色控制符，带本地毫秒时间戳）
- 蓝牙报告：`logs/ble_verify_<mode>_YYYYMMDD_HHMMSS.json`
- 离线板载拉取：`logs/pulled/pf550_ble_*.json` / `pf550_board_*.json`
- 多源体能与恢复上下文：`logs/wellness_context.json`（近 14 天）、`logs/wellness_baseline.json`（30/90/365 天个人基线）、`logs/wellness_history.json`（多年全量档案）

---

## 固件侧 USB-C Shell 交互命令（已内置）

固件已启用 Zephyr `CONFIG_SHELL`（复用现有 USB-C CDC 串口，提示符 `pf550>`），在 `.\tools\dev.ps1 monitor` 中可直接回车输入：
- `pf stat` — 立即打印表头状态（含 `WAIT_OFF`）、电量、休眠倒计时、三路 BLE、ANT+ 与灯效
- `pf sim on|off|stop` — 桌面动态启停模拟划桨或触发四路同步停机事件（无需重编固件）
- `pf timeout <秒>` — 动态设置无拉桨真休眠时长（默认 `900` 秒 = 15 分钟，`0` 为关闭）
- `pf wake` — 立即退出 `WAIT_OFF` 休眠状态并恢复主动扫描
- `pf cfg [reset]` — 查看或一键恢复持久化配置（含上行/下行信号名称、四路开关、休眠与夜间灯效；保留 B 区训练记录）
- `pf led <0..10|auto>` — 手动遍历测试 11 态 PWM 柔光蓝灯效果
- `pf dump on|off` — 动态开关原始 HEX 报文抓包（平时静默，排障时秒开）
- `pf curve on|off` — 动态开关力曲线诊断流（每桨输出 `FC_FRAG` 原始分片、`FC_POS` 50Hz 手柄位移轨迹与 `FC_PM5_HDR/DAT` 实发 `0x003D` 点阵，配合 `.\tools\dev.ps1 lab` 实时画图分析）

## 统一 Web 工作台 (`pf550_studio.html` + `studio/*.js` + `rowing_analyzer.py`)

集成实时力曲线实验室、无线/有线硬件采集与 AI 复盘教练的统一单入口 Web 应用：

```powershell
# 启动统一 PF550_Z Studio（默认 http://127.0.0.1:8765/pf550_studio.html#lab）
.\tools\dev.ps1 studio

# 也可直接跳转到对应 Tab
.\tools\dev.ps1 lab
.\tools\dev.ps1 coach

# 免拔插无线蓝牙拉取 PF550-Sync 日志 (或 USB 串口拉取)
.\tools\dev.ps1 pull -Ble [-Events 50] [-AutoHold]
.\tools\dev.ps1 pull [-Port COM14] [-SessionId N]

# 首次初始化回溯多年历史 + 建立个人长期基线 (断点续传)
.\tools\dev.ps1 wellness-init [-Years 5] [-GarminWellnessDays 90] [-Source all|intervals|garmin]

# 日常同步 Intervals.icu + Garmin 最近 14 天恢复与跨项目负荷 (密钥填在 tools/.secrets.local.json)
.\tools\dev.ps1 wellness [-Days 14] [-Source all|intervals|garmin]

# 骑行 / 跑步 / 游泳 / 其他运动 / 跨项综合复盘量化提取（支持 API 直连或离线 .FIT）
.\tools\dev.ps1 sport-list [-Sport all|cycling|running|swimming|rowing|other] [-Days 30]
.\tools\dev.ps1 sport-extract -Sport cycling|running|swimming|other [-Latest | -ActivityId i123 | -FitFile x.fit]
.\tools\dev.ps1 sport-overall [-Days 14] [-Copy] [-Pretty]

# 生成 ~5–8 KB AI 专用精简摘要包（logs/ai_brief_*.json，可选 -Copy 复制到剪贴板 / -Pretty 格式化）
.\tools\dev.ps1 ai-brief [-Sport all|rowing|cycling|running|swimming|other|overall] [-ReportId <id> | -ReportFile <path>] [-Copy] [-Pretty]
.\tools\dev.ps1 ai-merge [-Sport all|...] [-ReportId <id> | -ReportFile <path>] [-AiFile <path>] [-NoSync]

# 划船 AI 复盘两步极速闭环（自动同步最新 Drive wellness + 自动命名提取 / 合并 + 重建索引 + 同步 Drive & 队列对账）
.\tools\dev.ps1 review-prep [-RawFile <path>] [-LogFile <path>] [-Copy]
.\tools\dev.ps1 review-finish [-ReportId <id> | -ReportFile <path>] [-AiFile <path>] [-NoSync]

# 管理 Google Drive agy_queue.json 本地 AGY 复盘队列（list / extract / sync / done）
.\tools\dev.ps1 agy-queue [-QueueAction list|extract|sync|done] [-QueueFile <name> | -ReportId <id>] [-Copy] [-Reset]

# 将本地 coach_reports/ 镜像到 Google Drive，供私人在线 GAS 教练立即读取（同步完成后自动对账 agy_queue.json）
.\tools\dev.ps1 sync-coach

# 通过 clasp 命令行一键推送与原地更新 Google Apps Script（免网页粘贴/重新部署）
.\tools\dev.ps1 gas -GasAction login                                     # 首次登录（需先在 script.google.com/home/usersettings 开启 API）
.\tools\dev.ps1 gas -GasAction bind -GasTarget coach -ScriptId <ID>      # 绑定私人教练 GAS 项目（可选 upload）
.\tools\dev.ps1 gas -GasAction deploy -GasTarget coach                   # 推送并原地更新 Web App 部署
```

- **职责清晰的三入口分工**：
  - **GitHub Pages 极简蓝牙拉取器（`https://linhaoran.github.io/PF550_Z/`）**：由 `.github/workflows/pages.yml`（仅 `main` 触发）仅部署单文件零依赖 `tools/pf550_sync.html`（不含任何个人报告），供 Android Chrome / iOS Bluefy 贴机无线拉取 `PF550-Sync`、即时抽查单桨力曲线、下载 JSON 或经只写上传桥 `tools/gas_log_upload.gs` 一键直传 Google Drive。
  - **Google Drive 私人在线 AI 教练（`gas_wellness_sync.gs` + `gas_coach_ui.html`）**：部署为 `Only myself`（仅自己登录可见），24/7 云端定时更新体能数据并跨设备展示全部 6 类运动（划船/骑行/跑步/游泳/其他/综合复盘）的双版本复盘报告；本地复盘后执行 `.\tools\dev.ps1 sync-coach` 同步上云。
  - **PC 本地完整工作台（`pf550_studio.html` + `studio/*.js`）**：完整保留「🔬 力曲线实验室」「📡 设备与日志采集（BLE + USB Serial）」与「🏆 全项 AI 复盘教练」；修改 `tools/studio/*.js` 时请同步递增 `pf550_studio.html` 中的 `?v=` 防缓存版本号。
- **AGY 六位教练驱动**：项目已内置 `rowing-coach-analysis`、`cycling-coach-analysis`、`running-coach-analysis`、`swimming-coach-analysis`、`other-sport-coach-analysis` 与 `endurance-overall-coach` 6 个 Skill（均强制仅读取 `logs/ai_brief_<SESSION_ID>.json` 精简摘要包，完整日志与 `report_*.json` 保留供看板/实验室/排障使用），直接对 Antigravity 说「分析最新的划船/骑行/跑步/游泳/步行/椭圆机」或「做一次近 14 天整体耐力复盘」即可自动定量分析、同时生成**常规教练版 + 严肃教练版**双版本结构化报告，刷新本地看板并同步至 Google Drive。
