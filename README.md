# PF550_Z — 单颗 nRF52840 四身份 BLE + ANT+ FE-C 划船机中继与 AI 教练平台

本项目基于 **nRF Connect SDK v2.9.3（Zephyr RTOS + Nordic SoftDevice Controller + MPSL + Garmin `sdk-ant` v2.0.0）**，在**单颗 nRF52840（`nice!nano v2`）** 上作为 BLE Central 接入物理 PF-R550 划船机表头，利用 BLE 5.0 多广播实例（4 个独立静态随机 MAC）与 MPSL 射频共存，同时对外提供 **3 路严格隔离的业务 BLE 信号 + 1 路非运动态无线日志同步通道 + 1 路 ANT+ FE-C 信号**，并配套统一 Web 工作台（支持 **GitHub Pages 手机端直连**）、板载 128 KB 逐桨黑匣子与 **Intervals.icu + Garmin 全景 AI 复盘教练**。

```text
物理 PF-R550 表头 (PF-R550-0200011)
        │  BLE Central (21.25ms 素数间隔 / lat=0 / to=4000ms / 2M PHY / +8dBm / MTU=200 / DLE=204B)
        ▼
  单颗 nRF52840 (PF550_Z V3.4.2+ / Zephyr + MPSL + 128KB COACH v3 黑匣子)
   ├── BLE ID 0 (MAC A): PF-R550-0200012   ──► 船道 App (100% 双向透传 + 动态镜像版本 + 晚连 START 重放)
   ├── BLE ID 1 (MAC B): PM5 430550012 Row ──► ErgData App (Concept2 PM5 + 0x0080 Mux + 0x003D 力曲线插值 + 完赛自动上传)
   ├── BLE ID 2 (MAC C): PF550-FTMS-Row    ──► MyWhoosh / EXR 等标准 FTMS App (方案 B 纯从属，20B 0x2AD1)
   ├── BLE ID 3 (MAC D): PF550-Sync        ──► PC / 手机 Web Bluetooth 无线免拔插拉取 128KB 黑匣子（运动时自动关闭）
   └── ANT+ FE-C (CH 0): Device #55000     ──► Garmin 手表/码表 (4Hz, 2457MHz, Page 16/22/80/81)
```

### 核心特性
- **四身份 BLE GATT 严格隔离**：3 路业务通道（船道 / ErgData / FTMS）+ 1 路按需无线同步通道（`PF550-Sync`，非运动态自动广播、8 秒倒计时保持保护、零射频干扰）。
- **小米 15 同款高速低功耗 Central 参数**：锁死 `30.00ms` 间隔 + `2M PHY` + `+8dBm` + `MTU=200 / DLE=204B`，支持 0x0140 丢片清脏缓存 + 线性插值防尖峰。
- **双板双 Profile 与 128 KB COACH v3 黑匣子**：`DEBUG`（5s 快照 + 故障保险箱）与 `COACH`（64B/桨，原生 `start_time`/`tz_qhr` + 二阶 4-bit DPCM2 压缩每桨最高 78 点高精度力曲线，停桨后后台低优先级异步落盘，划船零擦写）。
- **四路同步启停 + 15 分钟真休眠（`WAIT_OFF`）**：无拉桨满 15 分钟自动保存 ErgData 摘要、关停无线并主动断开表头等待其熄屏，杜绝表头通宵亮屏。
- **清晰的 Web 职责拆分（GitHub Pages 极简采集器 + Google Drive 私人教练 + PC 本地工作台）**：
  - **GitHub Pages 极简蓝牙拉取器**（https://linhaoran.github.io/PF550_Z/ ，由 [.github/workflows/pages.yml](.github/workflows/pages.yml) 仅发布 [tools/pf550_sync.html](tools/pf550_sync.html)，零个人隐私数据）：专职手机 Android Chrome / iOS Bluefy 近距离连接 `PF550-Sync`、CRC32 校验拉取 128KB 黑匣子、即时单桨力曲线抽查、两段式运维抽屉（运行参数持久化 + **上行/下行信号设置**、通配符 `SCAN` 实扫选型与四路独立开关），以及配合只写上传桥 [tools/gas_log_upload.gs](tools/gas_log_upload.gs) 一键直传 Google Drive；
  - **Google Drive 私人在线 AI 教练**（[tools/gas_wellness_sync.gs](tools/gas_wellness_sync.gs) + [tools/gas_coach_ui.html](tools/gas_coach_ui.html)）：部署为 Google Apps Script Web App（`Only myself` 仅自己登录可见），跨设备随时查看全项双版本 AI 复盘报告、实时 Intervals+Garmin 体能恢复条、力曲线对比与历史趋势，本地运行 `.\tools\dev.ps1 sync-coach` 一键同步；
  - **PC 本地完整工作台**（`.\tools\dev.ps1 studio` / `lab` / `coach`）：[tools/pf550_studio.html](tools/pf550_studio.html) 完整保留力曲线深度实验室（3 模板理想基准曲线 + 串口分片体检）、硬件调试终端与离线复盘看板。
- **六位 AGY 教练 Skill + Intervals.icu & Garmin 全景体能/恢复联动**：
  - 内置 5 个单项/分类教练 Skill（[rowing-coach-analysis](.agents/skills/rowing-coach-analysis/SKILL.md)、[cycling-coach-analysis](.agents/skills/cycling-coach-analysis/SKILL.md)、[running-coach-analysis](.agents/skills/running-coach-analysis/SKILL.md)、[swimming-coach-analysis](.agents/skills/swimming-coach-analysis/SKILL.md)、[other-sport-coach-analysis](.agents/skills/other-sport-coach-analysis/SKILL.md) 覆盖步行/徒步/椭圆机/力量等）与 1 个跨项总教练 Skill（[endurance-overall-coach](.agents/skills/endurance-overall-coach/SKILL.md)），分别通过 `tools/rowing_analyzer.py` 与 `tools/multisport_analyzer.py` 产出完整报告（保留画图/排障数据）并自动生成 ~6–11 KB 的精简 AI 摘要包（`logs/ai_brief_*.json`，via `tools/coach_brief.py`）；所有教练 Skill 仅读取精简包以节省约 94% Token，输出**常规/严肃双版本**报告，在 `PF550_Z Studio (#coach)` 与私有 Google Drive 教练看板（`gas_coach_ui.html`）按项目一键筛选查看；
  - 支持接入 **Intervals.icu**（多年 `CTL/ATL/TSB` + 跨项运动）与 **Garmin 官方个人 API**（Body Battery、睡眠分期、HRV 状态、压力），提供本地多年初始化回溯（`wellness-init`）及 **Google Apps Script 24/7 云端定时同步**（[tools/gas_wellness_sync.gs](tools/gas_wellness_sync.gs)）。

---

## 目录结构

| 文件 / 目录 | 作用 |
| --- | --- |
| [prj.conf](prj.conf) / [Kconfig](Kconfig) | NCS v2.9.3 核心配置（4-ID BLE、ANT+ FE-C `55000`、`2M PHY`、`+8dBm`、`MTU=200/DLE=204B`、`DEBUG`/`COACH` Profile） |
| [src/app_config.h](src/app_config.h) | PF-R550 / Concept2 PM5 / 标准 FTMS / `PF550-Sync` 全部 UUID 与协议常量 |
| [src/dual_adv.c](src/dual_adv.c) | 4 路静态随机 MAC 身份、Legacy 广播实例、运行期动态广播名/按位开关及连接/断线自动重广播 |
| [src/rower_central.c](src/rower_central.c) | BLE Central 扫描连接真机（支持通配符/指定名称匹配与 4s `SCAN` 探针、强制防自连）、小米 15 同款参数协商、DIS/电量/心率镜像、`WAIT_OFF` 真休眠状态机 |
| [src/pf550_service.c](src/pf550_service.c) | PF-R550 全透传服务端（`1826`、`7bc4fec0`、`FD00`、`180F`、`180A`） |
| [src/pm5_service.c](src/pm5_service.c) | Concept2 PM5 服务端、CSAFE、0x003D 力曲线（含丢片线性插值）、`0x0080` Mux 与 8 步完训摘要 |
| [src/ftms_service.c](src/ftms_service.c) | 标准蓝牙 SIG FTMS 划船机（`2ACC/2AD1/2AD3/2AD9/2ADA`），方案 B 纯从属 |
| [src/ble_sync.c](src/ble_sync.c) | 第 4 路 `PF550-Sync` 非运动态无线日志拉取与运维服务（CRC32 校验 + 8s 倒计时保持保护 + `CFG`/`SCAN` 无线配置） |
| [src/flight_log.c](src/flight_log.c) | 板载双区黑匣子（A 区持久事件 + 拆分式 `CFG*` 配置持久化 + B 区 `DEBUG` 5s 快照 / `COACH` v2 78 点 DPCM2 逐桨曲线） |
| [src/ant_fec.c](src/ant_fec.c) | ANT+ FE-C 划船机（默认 `dev=55000`, 4Hz，支持运行期动态设备号与独立开关） |
| [src/status_led.c](src/status_led.c) | 11 态高区分度硬件 PWM 柔光状态蓝灯 |
| [src/main.c](src/main.c) | 主分发循环（`row_frame_q` + `aux_frame_q`）、四路同步 STOP、15m 休眠生命周期、`GND + 017` 硬件复位与 `GPREGRET2` 连续崩溃回滚、USB Shell (`pf`) |
| `boards/` | `nice!nano v2` DTS/分区覆盖（保留 UF2 + S340 6.1.1，App 基址 `0x00031000`）、`log_coach.conf`、`log_debug.conf`、`boards.json` |
| [tools/](tools/README.md) | `dev.ps1`、`doctor.py`、`pf550_sync.html`（GitHub Pages 极简蓝牙拉取器）、`pf550_studio.html`（本地完整工作台）、`gas_wellness_sync.gs` + `gas_coach_ui.html`（Google Drive 私人在线教练）、`gas_log_upload.gs`（只写上传桥）、`pull_board.py`、`rowing_analyzer.py`、`multisport_analyzer.py`、`coach_brief.py`、`agy_queue.py`、`sync_wellness.py`、`init_wellness_history.py`、`serial_monitor.py`、`ble_verify.py`、`test_protocols.py` |
| [.github/workflows/pages.yml](.github/workflows/pages.yml) | GitHub Actions 自动部署极简 nRF52840 蓝牙日志拉取器 `pf550_sync.html` 至 GitHub Pages（仅 `main` 触发，不含个人报告） |
| `.agents/skills/*-coach*` | 6 个 AGY 教练 Skill：划船 / 骑行 / 跑步 / 游泳 / 其他（步行·椭圆机·力量等）+ 跨项综合耐力总教练（全员双版本点评 + 多源恢复融合） |
| [USER_MANUAL.md](USER_MANUAL.md) | **完整操作手册**（刷机、双板/双 Profile、连接、排障、GitHub Pages 手机抓取、Intervals+Garmin 云端同步与 AI 复盘） |
| [AGENTS.md](AGENTS.md) | Agent 协作、硬件安全红线与文档同步规范 |

---

## 高频命令速查（[tools/dev.ps1](tools/dev.ps1)）

```powershell
# --- 双板管理与固件编译/刷机 ---
.\tools\dev.ps1 board                              # 查看 DEV/PROD 台账并识别当前连接板卡
.\tools\dev.ps1 build -LogProfile coach            # 编译 COACH 128KB 逐桨黑匣子版（加 -LogProfile debug 编调试版）
.\tools\dev.ps1 flash                              # 刷入 DEV 开发板（内置 PROD 防误刷保护）
.\tools\dev.ps1 release -LogProfile coach          # (main 分支) 单测 + 编译 + 校验 + 归档 + 打 Tag
.\tools\dev.ps1 flash -Target prod                 # 安全升级或回滚 PROD 日常用板

# --- Web 工作台、无线拉取与多源体能同步 ---
.\tools\dev.ps1 studio                             # 启动 PC 本地完整 PF550_Z Studio（默认 #lab，另支持 lab / coach）
.\tools\dev.ps1 sync-coach                         # 重建索引并镜像 coach_reports/ 到 Google Drive 私人在线教练目录
.\tools\dev.ps1 sync-raw [-OutDir <src>] [-Force]  # 批量扫描 Drive/本地原始日志，补提取缺失报告与精简包并镜像上云
.\tools\dev.ps1 daily-sync [-Days 14] [-NoSync]    # 一键 4 阶段日常汇总：体能同步 -> 划船补提 -> 跨项补提 -> 镜像与队列对账
.\tools\dev.ps1 pull -Ble [-Events 50] [-AutoHold] [-Sys] [-Cfg] [-ScanPattern "PF-R550*"] [-NoPull]
                                                   # 无线拉取 PF550-Sync 128KB 黑匣子或执行运维查询/实扫
.\tools\dev.ps1 wellness-init [-Years 5] [-Summary]  # 首次回溯多年历史生成基线（-Summary 离线看汇总表）
.\tools\dev.ps1 wellness [-Days 14] [-Status]     # 刷新近 14 天负荷/睡眠/HRV/BB（-Status 离线查看快照）
.\tools\dev.ps1 sport-list [-Sport all|cycling|running|swimming|other] [-Days 30]
                                                   # 查看近期骑行/跑步/游泳/划船/其他运动活动列表
.\tools\dev.ps1 sport-extract -Sport cycling|running|swimming|other [-Latest | -FitFile x.fit]
                                                   # 提取骑行/跑步/游泳/其他运动确定性量化报告并更新看板
.\tools\dev.ps1 sport-sync [-Sport all|cycling|running|swimming|other] [-Days 14] [-Force]
                                                   # 幂等批量补提取近期跨项运动报告与精简包并镜像上云
.\tools\dev.ps1 sport-overall [-Days 14] [-Copy]    # 生成跨项耐力与恢复全景周期复盘（-Copy 直接复制 ai_brief）
.\tools\dev.ps1 ai-brief [-Sport all|rowing|cycling|running|swimming|other|overall] [-Copy]
                                                   # 按需刷新/复制 AI 专用精简摘要包 (logs/ai_brief_*.json)
.\tools\dev.ps1 ai-merge [-ReportId <id>]          # 从剪贴板读取 AI 双版本 JSON（兼容 BOM/代码块）合并并同步 Drive
.\tools\dev.ps1 review-prep [-RawFile <path>]      # 划船复盘一键前置：同步 Drive 最新 wellness + 自动命名提取报告与 ai_brief
.\tools\dev.ps1 review-finish -ReportId <id> -AiFile <path>
                                                   # 划船复盘一键收尾：合并双版本 AI JSON + 重建索引 + 同步 Drive 与队列对账
.\tools\dev.ps1 agy-queue [-QueueAction list|extract|sync|done]
                                                   # 查看/提取/自动回填 Google Drive agy_queue.json 本地复盘队列

# --- 串口监视与自动化测试 ---
.\tools\dev.ps1 monitor                            # 智能 USB 串口日志监视与 pf550> 交互终端
.\tools\dev.ps1 doctor [-Strict]                   # 一键只读全链路体检（-Strict 遇 WARN 返回非零）
.\tools\dev.ps1 test-unit                          # 运行 60 项离线协议/UF2/运维信号/体检/批提取/队列/UI/全项教练单测
.\tools\dev.ps1 test-ble -Seconds 8 [-BleTarget all|pf550|pm5|ftms|sync]
                                                   # 运行 Windows PC 三路业务 + 第 4 路 PF550-Sync 自动化验证
```

---

## USB-C 串口交互命令（`pf550>` Shell）

在 `.\tools\dev.ps1 monitor` 窗口按回车即可直接输入（完整列表见 [USER_MANUAL.md](USER_MANUAL.md#52-串口-shell-pf550-完整命令速查)）：

| 命令 | 说明 |
| --- | --- |
| `pf ver` | 打印固件版本、`[COACH]`/`[DEBUG]` Profile、Git SHA、编译时间与 16 位 `HW-ID` |
| `pf stat` | 打印物理表头状态、电量、心率、休眠倒计时、四路 BLE、ANT+ 与灯效 |
| `pf log stat\|events\|list\|dump\|flush\|clear` | 管理板载 A/B 分区黑匣子事件与历史场次 |
| `pf curve on\|off` | 开关实时力曲线诊断流（配合 `.\tools\dev.ps1 lab` 使用） |
| `pf sim on\|off\|stop` | 桌面动态启停模拟划桨或注入四路同步停机事件 |
| `pf timeout <秒>` / `pf wake` | 调整无拉桨自动休眠时长（默认 `900s`）或立即唤醒 |
| `pf cfg [set <key> <val>\|reset]` | 查看、修改或一键恢复持久化配置（含上行/下行信号名称、四路开关、休眠与夜间灯效；保留 B 区训练记录） |
| `pf scan [pattern]` | 主动实扫附近 4s 上行划船机表头（支持 `*`/`?` 通配符）并打印连接态、RSSI、MAC 与名称 |
| `pf led <0..10\|auto>` / `pf dump on\|off` | 预览 11 态蓝灯或开关原始报文抓包 |
