# PF550_Z 交接文档（Handoff）

更新时间：2027-01-01（**V3.4.2+ BLE 时间信标 `PFCL`（小米 Mix 2S → nRF52840 16ms 校时）+ Android 云端编包 CI + Web 首次校时徽章 + GAS 逐桨明细吸顶表头 + P1/P2 时钟纠偏 + 65 项单测**）

---

## 1. 项目目标与最终架构

基于 **nRF Connect SDK v2.9.3（Zephyr RTOS v3.7.99 + Nordic SoftDevice Controller + MPSL + Garmin `sdk-ant` v2.0.0）**，在**单颗 nRF52840（`nice!nano v2`）** 上同时作为 BLE Central 连接真实 PF-R550 划船机表头，对外输出 **3 路业务 BLE 设备 + 1 路非运动态无线日志同步通道 + 1 路 ANT+ FE-C 划船机信号**，并配套 Web 工作台与多源 AI 教练平台：

```text
物理 PF-R550 表头 (PF-R550-0200011, EF:85:99:1B:D4:4F, Nordic nRF52 BLE 5.0)
        │  BLE Central (21.25ms 素数间隔 / lat=0 / to=4000ms / 2M PHY / +8dBm / MTU=200 / DLE=204B)
        │  订阅 2AD1 + FEC2/FEC3/FEC4，动态镜像 180A DIS 与 2A19 电量
        ▼
  单颗 nRF52840 (PF550_Z V3.4.2+ / Zephyr + MPSL + 10s WDT + DEBUG/COACH v2 双 Profile 黑匣子)
   ├── BLE ID 0 (MAC A): PF-R550-0200012   ──► 船道 App (100% 双向透明镜像 + 晚连 START 重放)
   ├── BLE ID 1 (MAC B): PM5 430550012 Row ──► ErgData App (Concept2 PM5 + 0x0080 Mux + 0x003D 力曲线插值 + 8步完训摘要)
   ├── BLE ID 2 (MAC C): PF550-FTMS-Row    ──► MyWhoosh 等标准 FTMS App (方案 B 纯从属，20B 0x2AD1)
   ├── BLE ID 3 (MAC D): PF550-Sync        ──► PC / 手机 Web Bluetooth 无线二进制拉取 128KB 黑匣子（运动时 0 干扰关闭）
   └── ANT+ FE-C (CH 0): Device #55000     ──► Garmin 手表 (如 Forerunner 255，4Hz 2457MHz Page 16/22/80/81)
```

### 核心业务规则（均已实现并固化）
1. **三路 BLE GATT 严格按 Identity 隔离**（[src/dual_adv.c](file:///c:/Users/linha/Codex/PF550_Z/src/dual_adv.c)）：各自独立静态随机 MAC 与可见服务集，互不串台。
2. **三路同步启停 + FTMS 方案 B + ANT+ 完全独立**：
   - 表头、船道、ErgData 任一端触发停止 → 同步通知其他三端（含 FTMS 下行跟随，2.5s 去重防回环）；
   - **FTMS（MyWhoosh）保持方案 B**：下行跟随全局 STOP，本地暂停/停止绝不向上传播打断表头/船道/ErgData；
   - **ANT+ FE-C（Garmin 手表）完全独立**：不响应全局 STOP，永不广播 `FE_STATE_FINISHED (0x40)`；起划进入 `IN_USE (0x30)` 后全程维持并单调累计里程与桨数，跨课程归零无缝衔接，完全由手表按键掌控起止（仅 15m 休眠/表头断连关频道时复位回 `READY`）。
3. **开机静默 + 10s 断连宽限 + 15 分钟真休眠（`WAIT_OFF`）**：
   - 物理表头未开机时，三路 BLE 与 ANT+ 全部静默关闭；
   - 表头异常断连时保持 10s（重连中延长至 25s）宽限期；
   - 无划桨活动满 **15 分钟（`900s`）** → 先刷完 ErgData 摘要（≤1.5s）→ 关停 BLE×3 与 ANT+ → **主动断开物理表头** → 进入 `WAIT_OFF` 被动监听（零 `SCAN_REQ` 探测、绝不重连）→ 待表头自动熄屏且停止广播 **≥20 秒** 后回到静默 `SCAN`，下次拉桨/开机 1~2s 自动秒连唤醒。
4. **11 态高区分度 PWM 柔光蓝灯**（[src/status_led.c](file:///c:/Users/linha/Codex/PF550_Z/src/status_led.c)）：硬件 PWM 柔光（~3.2%），区分开机/扫描呼吸/连接中/等首帧/在线空载/1~3 路已连数闪/宽限/休眠/故障。

---

## 2. 硬件与开发环境约束（关键！勿破坏）

| 项目 | 固定参数 / 路径 |
| --- | --- |
| **开发板** | `nice!nano v2`（nRF52840），无 SWD 烧录器，通过 **USB 双击 RST 拖入 UF2** 刷机 |
| **Bootloader** | Adafruit UF2 Bootloader `0.11.0` + SoftDevice `S340 6.1.1`（`NICENANO` 盘） |
| **App 起始基址** | **`0x00031000`**（624 KB App Slot + 80 KB B1 + 48 KB B2 + 28 KB A，`familyId = 0xADA52840`），修改起始基址会导致变砖！每次编译后必须过 `.\tools\dev.ps1 verify` |
| **SDK / Toolchain** | nRF Connect SDK `v2.9.3` (`C:\ncs\v2.9.3`) + Toolchain `2.8.20241119` (`C:\ncs\bin\nrfutil.exe`) |
| **ANT+ 协议栈** | Garmin `sdk-ant` v2.0.0（位于 `modules/`，已 `.gitignore`），非商业评估 Key 存于本地 `src/ant_key_local.h`（**已 `.gitignore`，切勿提交或打印 Key**） |
| **USB 串口** | `VID=0x2FE3`（通常 `COM12 @ 115200`），同时承载日志输出与 `pf550>` Shell 命令 |
| **Python 工具环境** | 隔离虚拟环境 `tools\.venv`（含 `pyserial` / `bleak` / `pytest`），勿全局 `pip install` |
| **构建规则** | 凡改动 `prj.conf` 或 `Kconfig`，必须执行 `.\tools\dev.ps1 build -Pristine`（约 4 分钟）；仅改 `.c/.h` 用增量 `.\tools\dev.ps1 build`（约 15 秒） |

---

## 3. 代码与工具文件清单

| 文件 | 职责与当前状态 |
| --- | --- |
| [prj.conf](file:///c:/Users/linha/Codex/PF550_Z/prj.conf) / [Kconfig](file:///c:/Users/linha/Codex/PF550_Z/Kconfig) / [CMakeLists.txt](file:///c:/Users/linha/Codex/PF550_Z/CMakeLists.txt) | V3.0 配置：Tri-BLE + ANT+ FE-C `55000`、`2M PHY`、`+8 dBm`、`MTU=200`、`DLE=204B`、`IDLE_TIMEOUT_SEC=900`。 |
| [src/app_config.h](file:///c:/Users/linha/Codex/PF550_Z/src/app_config.h) | 全部 PF-R550 / PM5 / FTMS UUID 定义及广播宏兼容层。 |
| [src/dual_adv.c](file:///c:/Users/linha/Codex/PF550_Z/src/dual_adv.c) | 3 路静态随机 MAC 身份、3 路 Legacy 广播实例、`conn_lock` 并发保护与连接追踪。 |
| [src/rower_central.c](file:///c:/Users/linha/Codex/PF550_Z/src/rower_central.c) | BLE Central 状态机：素数间隔 `21.25ms/lat=0/4000ms` + `2M PHY` + `MTU=200/DLE=204B`、4 CCCD 订阅（`2AD1/FEC2/FEC3/FEC4`）、DIS/电量读取、`WAIT_OFF` 被动休眠、扫描看门狗、以及 `PFCL`（`0xFF`/`0xFFFF` + CRC-16/CCITT-FALSE）不可连接 BLE 时间信标被动解析（60s 限频 + `BEACON_SYNC` A 区事件）。 |
| [src/pf550_service.c](file:///c:/Users/linha/Codex/PF550_Z/src/pf550_service.c) | 船道全透传服务端（`1826/7bc4fec0/FD00/180F/180A`），动态镜像真实表头 DIS 版本避免船道误报“固件更新”；仅 `0x23 0x00` 走 P1 校时，`0x23 0x0B` 降级为 P2 `flight_log_set_clock_from_rower()`。 |
| [src/pm5_service.c](file:///c:/Users/linha/Codex/PF550_Z/src/pm5_service.c) | Concept2 PM5 协议转换引擎（`0x0080` Mux、`0x003D` 力曲线、`0x003E`、CSAFE 真实卡路里/功率、8 步非阻塞完训摘要保持 `WORKOUTLOGGED 0x0C`、精确 `0.1s` 平均配速、首连防误触发保护）。 |
| [src/ftms_service.c](file:///c:/Users/linha/Codex/PF550_Z/src/ftms_service.c) | 标准 SIG FTMS 划船机（`2ACC=0x00004E86`、20B `2AD1 flags=0x08FC`、`2AD3/2AD9/2ADA`），方案 B 纯从属 + `cp_ind_busy` 原子保护。 |
| [src/ant_fec.c](file:///c:/Users/linha/Codex/PF550_Z/src/ant_fec.c) | Garmin `sdk-ant` FE-C 划船机（dev `55000`, type `17`, 4Hz, 2457MHz），`k_spinlock` 线程安全状态同步。 |
| [src/status_led.c](file:///c:/Users/linha/Codex/PF550_Z/src/status_led.c) | 11 态高区分度硬件 PWM 柔光蓝灯状态机。 |
| [src/flight_log.c](file:///c:/Users/linha/Codex/PF550_Z/src/flight_log.c) | 双 Profile 板载黑匣子：`DEBUG`（80 KB 5s 快照 + 48 KB 故障箱）与 `COACH`（128 KB 统一环形仓，v2 每桨 64B = 24B 遥测 + 二阶 4-bit DPCM2 最高 78 点力曲线，兼容 v1 40 点），A 区 28 KB 持久事件，MPSL 分片擦除零干扰落盘；内置 P1/P2 三级校时、`FL_TZ_ROWER(-126)` 回溯纠偏，并在 `STAT` JSON 输出 `clock_trusted` 与本次开机最早 P1 校时时间 `clock_first_sync`。 |
| [src/ble_sync.c](file:///c:/Users/linha/Codex/PF550_Z/src/ble_sync.c) | 第 4 路 BLE 身份 `PF550-Sync`（UUID `7bc45900-...`）：非运动态自动广播（无表头待机 / 课后 30s / 久歇 60s），二进制分包 + IEEE CRC32 校验 + 8 秒退出倒计时保持保护（最长 120s）。 |
| [src/main.c](file:///c:/Users/linha/Codex/PF550_Z/src/main.c) | 主分发循环（独立 `row_frame_q` + `aux_frame_q` 防 `bt_rx_wq` 死锁）、4 路同步 STOP 协调、晚连船道 START 帧重放、15m 真休眠生命周期、USB Shell (`pf ver/stat/sim/led/dump/curve/timeout/wake/log`)。 |
| [tools/android_time_beacon/](file:///c:/Users/linha/Codex/PF550_Z/tools/android_time_beacon/README.md) + [.github/workflows/android-beacon.yml](file:///c:/Users/linha/Codex/PF550_Z/.github/workflows/android-beacon.yml) | **小米 Mix 2S BLE 时间信标 Android 极简 App**（零第三方依赖 Kotlin，`minSdk 26`，前台 `BeaconService` 每 3s 刷新不可连接 `PFCL` 广播）+ GitHub Actions 免本地环境云端编译 APK（Artifact `PF550TimeBeacon-debug-apk`）。 |
| [tools/pf550_sync.html](file:///c:/Users/linha/Codex/PF550_Z/tools/pf550_sync.html) + [.github/workflows/pages.yml](file:///c:/Users/linha/Codex/PF550_Z/.github/workflows/pages.yml) | **GitHub Pages 极简 nRF52840 蓝牙日志拉取器**（`https://linhaoran.github.io/PF550_Z/`，仅 `main` 触发、单页零依赖、零个人隐私）：Android Chrome / iOS Bluefy 无线拉取 `PF550-Sync`、顶部展示是否已精准校时与本次开机最早校时时间、单桨力曲线即时抽查、导出 JSON 或一键直传 Google Drive。 |
| [tools/pf550_studio.html](file:///c:/Users/linha/Codex/PF550_Z/tools/pf550_studio.html) + `tools/studio/*.js` | PC 本地完整 Web 工作台（默认 `#lab` 力曲线实验室 + `#device` 设备与无线采集 + `#coach` 全项 AI 复盘教练）：同步展示开机最早 P1 校时徽章、支持理想基准曲线 3 模板、横轴点序/10% 百分比、5 项运动筛选与双版本教练 Tab（`standard` / `strict`）。 |
| [tools/pull_board.py](file:///c:/Users/linha/Codex/PF550_Z/tools/pull_board.py) / [tools/rowing_analyzer.py](file:///c:/Users/linha/Codex/PF550_Z/tools/rowing_analyzer.py) / [tools/multisport_analyzer.py](file:///c:/Users/linha/Codex/PF550_Z/tools/multisport_analyzer.py) | USB / BLE (`PF550-Sync`) 黑匣子拉取器、划船确定性量化分析器与全项耐力分析器（直连 Intervals.icu + Garmin Personal API + 零依赖 `.FIT` 二进制解析，支持 `--mirror-dir` 镜像至 Drive）。 |
| [tools/sync_wellness.py](file:///c:/Users/linha/Codex/PF550_Z/tools/sync_wellness.py) / [tools/init_wellness_history.py](file:///c:/Users/linha/Codex/PF550_Z/tools/init_wellness_history.py) | Intervals.icu + Garmin 官方 Personal API（24h JWT，纯标准库）日常同步与多年断点回溯基线生成。 |
| [tools/gas_wellness_sync.gs](file:///c:/Users/linha/Codex/PF550_Z/tools/gas_wellness_sync.gs) + [tools/gas_coach_ui.html](file:///c:/Users/linha/Codex/PF550_Z/tools/gas_coach_ui.html) + [tools/gas_log_upload.gs](file:///c:/Users/linha/Codex/PF550_Z/tools/gas_log_upload.gs) | **Google Drive 24/7 云端体能同步 + 私人在线 AI 教练 Web App**（部署为 `Only myself` 仅自己可见，读 `中转/划船机/coach_reports/` 与 `wellness/`，逐桨明细表头吸顶锁定，支持页内上传与可选服务端 Gemini）+ 可选独立只写上传桥（`UPLOAD_TOKEN` 校验）。 |
| `.agents/skills/*-coach*` | 6 个 AGY 双版本教练 Skill：划船 / 骑行 / 跑步 / 游泳 / 其他（步行·徒步·椭圆机·力量等）+ 跨项综合耐力总教练。 |
| [tools/dev.ps1](file:///c:/Users/linha/Codex/PF550_Z/tools/dev.ps1) / [USER_MANUAL.md](file:///c:/Users/linha/Codex/PF550_Z/USER_MANUAL.md) / [AGENTS.md](file:///c:/Users/linha/Codex/PF550_Z/AGENTS.md) | 统一命令行工具链（`test-unit` / `release` 内置 `PYTHONUTF8=1` 与 `--basetemp` 防 Windows 编码与联接权限报错）、全量操作手册与 Agent 协作规范（详见 [tools/README.md](file:///c:/Users/linha/Codex/PF550_Z/tools/README.md)）。 |

---

## 4. 版本演进与已解决的核心问题

- **V2.0–V2.3**：跑通单板 Tri-BLE + ANT+ FE-C `55000`；解决 `bt_rx_wq` 死锁（引入 `aux_frame_q`）；修复刷机后扫描卡死（增加 15s 扫描看门狗）；补全 `0x0032` bytes 16..17 恢复 ErgData 平均瓦特；修复 `ATT_READ_BY_TYPE` 稳定发现 `FEC2/3/4`。
- **V2.4–V2.8**：实现 8 步完训摘要 + 保持 `WORKOUTLOGGED(0x0C)`，**500m 课程与自由划实测 ErgData 均成功保存日志**；过滤全部 `40 xx` 把手位置帧消除日志刷屏；实现船道晚连时自动重放表头 START 帧。
- **V2.9**：全仓代码 Review 与并发加固（`rower_conn_lock` / `conn_lock` / `k_spinlock` / `cp_ind_busy`）；修复 ErgData 首次连接误入 `op=2`（实现 1 次直连零重连）；518m 实测 **0 错误、0 警告、+3551/+3551 零丢包**。
- **V3.0（当前已刷入板子）**：
  1. **对比小米 15 直连抓包**（`C:\Users\linha\Codex\PF550\PF550-Direct-A.zip` 内 `btsnoop_hci_20261214_045511.log`）发现：物理 PF-R550 表头本身为 Nordic nRF52（BLE 5.0），划船时发包率高达 **46.5 包/秒**。V2.9 的 `50ms + 1M PHY` 排空速率仅为小米 15（`30ms + 2M PHY + 204B`）的约 1/3，极易导致表头 SoftDevice 发送队列 `NRF_ERROR_RESOURCES` 溢出并触发 `NVIC_SystemReset()` 黑屏重启。V3.0 已将 Central 参数 **100% 对齐小米 15**（`30.00ms` 锁死 + 稳态 `lat=5` + `to=5000ms` + `2M PHY` + `+8dBm` + `MTU=200 / DLE=204B`）。
  2. **修复表头通宵亮屏 Bug**：原 V2.9 休眠只关对外广播、不断物理表头导致表头禁止自动关机。V3.0 改为 **15 分钟无拉桨真断链休眠** + `WAIT_OFF` 被动监听（≥20s 无广播确认表头熄屏后才恢复 `SCAN`）。
  3. **ErgData 平均配速 0.1s 精度修复**：实时与完训摘要平均配速改为精确 `0.1s`（`x:xx.x`），不再截断为 `.0`。

- **V3.1**：
  1. **方案 B1 全链路心率打通**：直接从物理表头 `FEC2 (41 0B / 41 00)` Byte 8（及兼容标准 `2AD1 0x02FE` Bit 9）提取实时心率（10s 超时保护），同步输出到：
     - **PM5（ErgData）**：`0x0032` Byte 6 实时心率 + CSAFE `0xB0 (GETHRCUR)` + 完训摘要 `0x0038` Work HR & `0x0039` 结束/平均/最小/最大心率；
     - **标准 FTMS（MyWhoosh）**：`0x2ACC=0x00004E86`（开启 Bit 10 心率支持），`0x2AD1` 在有心率时自适应发送 21B `0x0AFC`（MTU=23 自动降级 19B `0x0A7C` 不超包）；
     - **ANT+ FE-C**：Page 16 填入心率并标记 ANT+ HRM 源；
     - **一次性探测日志**：连表头后各打印一次 `0x0180` / `FEC3` / `FEC4` / 超长 `0x00FE` 样本。
  2. **表头原厂连接参数探测**：[src/rower_central.c](file:///c:/Users/linha/Codex/PF550_Z/src/rower_central.c) 新增读取标准 GAP `0x1800 / 0x2A04`（PPCP 首选连接参数）并实测确认物理表头原厂声明为 **`int=20.00..40.00ms, lat=0, to=4000ms`（raw `16/32/0/400`）**。

- **V3.2（已实测 2520m 验证通过）**：
  - **5000m 实测 962m 表头重启根因定位**（`logs/pf550_20261222_190401.log`）：
    1. 日志中出现两次**精确间隔 100.4 秒、各持续 15 秒的链路半速阻塞**（`00:30:31..46` 与 `00:32:11..26`），划桨期 `2AD1` 收包率骤降至 `9.4 Hz`（甚至低于空载 `12 Hz`），单桨到达间隔拉长至 `4.7–5.0s`，随后突发回补后表头立即触发 `reason 0x08` 黑屏重启。
    2. 根因一（MPSL 谐波锁相冲突）：Central 锁定 `30.00ms`（`raw=24`）与手机外设默认 `30ms/15ms` 周期整倍共振，两路时钟漂移重叠时连续 ~15 秒抢占 Central 射频时隙；且 `lat=5` 违反表头 PPCP `lat=0`，将单次冲突放大为长达 180ms 的跳过空窗。
    3. 根因二（SDC 控制器 RX 缓冲饥饿）：NCS 默认 `CONFIG_BT_CTLR_SDC_RX_PACKET_COUNT=2`，4 路并发下表头 46.5 pkt/s 突发被硬件 RX 缓冲池截断，积压表头 SoftDevice TX 队列触发 `NRF_ERROR_RESOURCES` 复位。
    4. 根因三（船道瞬时阻塞反压）：突发回补期 `pf550_service` 阻塞 `main` 线程，曾导致 `row_frame_q` 溢出丢弃 105 帧。
  - **V3.2 四项修复**：
    1. [src/rower_central.c](file:///c:/Users/linha/Codex/PF550_Z/src/rower_central.c)：Central 建链即使用表头 PPCP 原生区间内的**素数间隔 `21.25ms`（`raw=17`, `47.1 Hz`）+ `lat=0` + `to=4000ms`**（与 15/30/45ms 手机外设及 250ms ANT+ 均互质，数学上消除连续锁相冲突；取消连接后再发 `lat=5` 更新）。
    2. [prj.conf](file:///c:/Users/linha/Codex/PF550_Z/prj.conf)：`CONFIG_BT_CTLR_SDC_RX_PACKET_COUNT=10`（原 2）、`CONFIG_BT_CTLR_SDC_TX_PACKET_COUNT=8`（原 3）、`CONFIG_BT_BUF_ACL_RX_COUNT=20`（原 10）、`ACL_TX/L2CAP_TX/ATT_TX/CONN_TX_MAX=32`（原 24）。
    3. [src/dual_adv.c](file:///c:/Users/linha/Codex/PF550_Z/src/dual_adv.c)：完整打印 3 路外设连接间隔与 PHY；对低频外设 PM5/FTMS 连接 5s 后温和请求 `45..60ms`（iOS 合规），释放 MPSL 射频余量给表头 Central 与船道透传。
    4. [src/pf550_service.c](file:///c:/Users/linha/Codex/PF550_Z/src/pf550_service.c) & [src/main.c](file:///c:/Users/linha/Codex/PF550_Z/src/main.c)：扩大 `row_frame_q=48` / `aux_frame_q=64`，`STAT` 增加 `drop=R/A` 计数；船道高频率 `2AD1` / `40 xx` 增加在途上限 16 的非阻塞背压保护（永不丢弃 `20..2F` 启停与 `41` 桨汇总帧）。
    5. **修复 Garmin F255 心率锁死回环 Bug**（[src/ant_fec.c](file:///c:/Users/linha/Codex/PF550_Z/src/ant_fec.c)）：V3.1 把表头心率回填到 ANT+ FE-C Page 16 后，F255 优先采用外部 FE-C 心率覆盖自身光电心率，再把该固定值广播回表头形成 `F255→表头→ANT+→F255` 死循环锁死（实测卡死在 72 bpm，表头重启清空后 F255 立刻恢复）。V3.2 恢复 ANT+ FE-C Page 16 恒发 `0xFF`（无效心率），让 F255 专注使用自身光电/心率带，同时保持 PM5（ErgData）与标准 FTMS（MyWhoosh）正常接收真实动态心率。

- **V3.3（当前已编译 `build/zephyr/zephyr.uf2`，待刷机）**：
  1. **片内 1 MB Flash 双区黑匣子分区**（[nice_nano_v2.dts](file:///c:/Users/linha/Codex/PF550_Z/boards/nicekeyboards/nice_nano_v2/nice_nano_v2.dts)，基址仍严格锁定 `0x00031000`）：
     - `code_partition`: `0x31000..0xCD000`（624 KB，UF2 校验同步收紧至 624 KB）；
     - **B1 `flight_norm_partition`**: `0xCD000..0xE1000`（80 KB = 20 扇区，每场必记，FIFO 循环存最近 10–13 场 30 分钟训练）；
     - **B2 `flight_fault_partition`**: `0xE1000..0xED000`（48 KB = 12 扇区，异常场次自动镜像锁存，不被正常训练冲掉）；
     - **A `storage_partition`**: `0xED000..0xF4000`（28 KB = 7 扇区，启停/连断/参数/异常总账，循环留存 30–50 场）。
  2. **零射频干扰落盘机制**（[src/flight_log.c](file:///c:/Users/linha/Codex/PF550_Z/src/flight_log.c)）：
     - 24 KB RAM 缓冲（22 KB = 1,408 条 × 16B = 117 分钟 5s 采样 + 2 KB A 区事件暂存），划船全程 0 次 Flash 擦写；
     - 启用 nRF52840 硬件 **`CONFIG_SOC_FLASH_NRF_PARTIAL_ERASE=y`** + **`CONFIG_SOC_FLASH_NRF_RADIO_SYNC_MPSL=y`**（每片 ~3ms 擦除无缝穿插在 BLE/ANT+ 时隙间）+ 最低优先级独立落盘队列 `flight_log_wq`，仅在 STOP+2s / 表头异常断连 / 15m 休眠 / 手动 flush 时写盘。
  3. **9 项防误报异常判定 (`fault_mask`)**：`ROWER_DISC`、`SILENT_12S`、`LINK_STALL`、`STROKE_LAG`、`Q_OVERFLOW`、`MAIN_JITTER`、`PERIPH_0x08`、`HR_FROZEN`、`MCU_RESET`（开机读 `hwinfo_get_reset_cause()`）。
  4. **USB Shell 导出与清理命令**：`pf log stat / events [N] / list / dump <id|live|b1 id|b2 id> / flush / clear <all|events|normal|fault>`。

- **V3.4（全仓 Code Review 9 项 P0/P1/P2 全面加固）**：
  1. [src/flight_log.c](file:///c:/Users/linha/Codex/PF550_Z/src/flight_log.c)：将 `list_items_buf[20]` 与 `ev_flush_buf[256]` 移至静态 BSS 消除 `pf log list` 栈溢出；修复同页多次重启 `Boot #` 停滞问题及 `[B###]` 显示标签；起划 `meters<=15 && strokes<=2` 以 0 为基准对齐 `1000m`。
  2. [src/pm5_service.c](file:///c:/Users/linha/Codex/PF550_Z/src/pm5_service.c)：将 BT RX 线程的 `on_csafe_write`（`SET_SCREENSTATE`/`reset`/`0x6A`）与 `on_conn` 状态变更全部无锁投递到 `main` 线程执行，彻底消除跨线程状态竞态；新增防飞轮余转回弹的完训自动退回 `READY(op=1)`（`0x6A + 1.5s` 且距 STOP ≥ 3s + 飞轮停稳 + 3s 防重入冷却）。
  3. [src/rower_central.c](file:///c:/Users/linha/Codex/PF550_Z/src/rower_central.c)：`scan_watchdog_handler` 增加 `!dialing` 防拨号期并发重扫，关键跨线程标志加 `volatile`。
  4. [src/pf550_service.c](file:///c:/Users/linha/Codex/PF550_Z/src/pf550_service.c)：`FEC3/FEC4` 完训结算帧改为 `droppable=false` 永不丢弃。
  5. [src/ant_fec.c](file:///c:/Users/linha/Codex/PF550_Z/src/ant_fec.c)：`ant_open/ant_closing/ant_want_open` 全量加 `ant_lock` 保护，消除通道开闭竞态。
  6. [src/main.c](file:///c:/Users/linha/Codex/PF550_Z/src/main.c) & [prj.conf](file:///c:/Users/linha/Codex/PF550_Z/prj.conf)：15m 休眠兜底刷 ErgData 摘要时等满 1.5s 再断 BLE；显式设置 `CONFIG_SHELL_STACK_SIZE=3072`；启用 10s 硬件看门狗 `CONFIG_WATCHDOG=y`（死机自复位并写入 A 区 `[FAULT:MCU_RESET]`）；同步修复 `pf led` 帮助文本及 `volatile` 计数。
  7. [tools/serial_monitor.py](file:///c:/Users/linha/Codex/PF550_Z/tools/serial_monitor.py)：修复 Windows `dsrdtr=True` 导致 `--cmd` 写入卡死的问题（改为 `dsrdtr=False, write_timeout=1.0`）。

- **V3.4.1（ANT+ 完全独立 + 0x3e 假报错消除）**：
  1. [src/ant_fec.c](file:///c:/Users/linha/Codex/PF550_Z/src/ant_fec.c) / [src/main.c](file:///c:/Users/linha/Codex/PF550_Z/src/main.c)：解除 `trigger_global_stop` 对 ANT+ 的联动，彻底移除 `FE_STATE_FINISHED (0x40)`；引入 `session_in_use` 起划后全程保持 `FE_STATE_IN_USE (0x30)`，跨课程归零时 `total_m/total_s` 单调递增无缝续接且保留首桨 3~15m 增量，解决 Garmin F255 完训多拉一桨距离清零 Bug；FTMS 保持现状。
  2. [src/rower_central.c](file:///c:/Users/linha/Codex/PF550_Z/src/rower_central.c)：在 `disc_cb` 与 `subscribe_all` 中校验 `cinfo.state == BT_CONN_STATE_CONNECTED`，消除 `reason 0x3e` 建链失败时误报的 `<err> Rower missing 0x2AD1`。

- **V3.4.2（双板版本管理与固件版本自报）**：
  1. **Git 双分支 + 标签管理**：仓库初始化为 `main`（稳定发布分支，带 `v3.4.1`/`v3.4.2` 注释标签）与 `dev`（日常开发分支），推送至 GitHub 私有仓库备份；`src/ant_key_local.h`、`modules/`、`releases/` 严格 `.gitignore`。
  2. **固件编译期版本注入 + 硬件序列号自报**（[VERSION](file:///c:/Users/linha/Codex/PF550_Z/VERSION) / [CMakeLists.txt](file:///c:/Users/linha/Codex/PF550_Z/CMakeLists.txt) / [src/main.c](file:///c:/Users/linha/Codex/PF550_Z/src/main.c) / [src/flight_log.c](file:///c:/Users/linha/Codex/PF550_Z/src/flight_log.c)）：自动生成 `pf550_version.h`，新增 `pf ver` 命令并在启动日志、`pf stat` 与黑匣子 A 区 `BOOT` 记录中输出版本号、Git SHA、分支与 16 位芯片 `HW-ID`。
  3. **双板台账与防误刷发版工具**（[boards/boards.json](file:///c:/Users/linha/Codex/PF550_Z/boards/boards.json) / [tools/dev.ps1](file:///c:/Users/linha/Codex/PF550_Z/tools/dev.ps1)）：新板 `0B7464E802311687` 已升级至 `0.11.0 + S340 6.1.1` 并登记为 **DEV 开发板**，旧板为 **PROD 日常用板**（首次连电脑后运行 `.\tools\dev.ps1 board -Register prod` 登记序列号）；新增 `board`、`release`、`releases` 命令，`flash` 对 PROD 板默认强制只刷 `releases/` 归档稳定包。

- **2026-12-25 ~ 2026-12-27 完整教练与云端同步里程碑（已合并至 `main`）**：
  1. **PM5 力曲线丢片修复 + COACH v2 黑匣子（78 点 DPCM2）**：[src/pm5_service.c](file:///c:/Users/linha/Codex/PF550_Z/src/pm5_service.c) 实现丢片清脏缓存 + 线性插值；[src/flight_log.c](file:///c:/Users/linha/Codex/PF550_Z/src/flight_log.c) 新增 `COACH` Profile（128 KB 环形仓，v2 每桨 64B 二阶 4-bit DPCM2 压缩最高 78 点力曲线，RMSE ~0.12%，向下兼容 v1 40 点）。
  2. **第 4 路 BLE 无线日志同步（`PF550-Sync`）**：[src/ble_sync.c](file:///c:/Users/linha/Codex/PF550_Z/src/ble_sync.c) + [tools/pull_board.py](file:///c:/Users/linha/Codex/PF550_Z/tools/pull_board.py)，实现免拔插无线二进制拉取（5000m 约 1.5–2.5s，CRC32 校验 + 8s 退出倒计时保持保护）。
  3. **统一 Web 工作台 `PF550_Z Studio` + GitHub Pages 手机端直连**：
     - 合并力曲线实验室（`#lab`）、设备与无线采集（`#device`）与 AI 复盘教练（`#coach`）为单入口 [tools/pf550_studio.html](file:///c:/Users/linha/Codex/PF550_Z/tools/pf550_studio.html)；
     - 逐桨力曲线新增 **理想基准曲线（Benchmark）3 模板**（经典圆拱 / 前驱饱满 / 有氧稳态）、峰值/均力双对齐、±5% 理想通道带、贴合度卡片、相对理想偏差副图与 **横轴点序+10% 进度百分比**；
     - 复盘教练新增 **`💬 常规教练版` / `🔥 严肃教练版` 双版本切换 Tab**（同步升级 `rowing_analyzer.py merge-ai` 与 AGY Skill 默认产出双版报告）；
     - 新增 [.github/workflows/pages.yml](file:///c:/Users/linha/Codex/PF550_Z/.github/workflows/pages.yml)（仅 `main` 触发，自动排除个人 `coach_reports/`），线上 HTTPS 地址 `https://linhaoran.github.io/PF550_Z/#device` 已实测支持 Android Chrome 贴近划船机无线拉取并经 Google Drive 同步回 PC；为 `studio/*.js` 增加 `?v=` 防缓存机制。
  4. **Intervals.icu + Garmin 官方个人 API 多源体能恢复基线 + GAS 24/7 云端更新**：
     - 新增纯标准库 [tools/sync_wellness.py](file:///c:/Users/linha/Codex/PF550_Z/tools/sync_wellness.py) 与多年断点回溯 [tools/init_wellness_history.py](file:///c:/Users/linha/Codex/PF550_Z/tools/init_wellness_history.py)（原生对接 Garmin 国际区官方个人 API `personal.connectapi.garmin.com` 24h JWT + Intervals.icu REST v1，凭据严格保存在 `.gitignore` 的 `tools/.secrets.local.json`）；
     - 已完成 6.6 年全量历史回溯（`2020-05-21 .. 2026-12-27`，2,412 天健康 + 1,993 条运动），生成 `logs/wellness_history.json`、`wellness_baseline.json`、`wellness_context.json` 并播种至 `G:\我的云端硬盘\中转\划船机\wellness\`；
     - 新增 Google Apps Script 云端脚本 [tools/gas_wellness_sync.gs](file:///c:/Users/linha/Codex/PF550_Z/tools/gas_wellness_sync.gs)，支持在 `script.google.com` 每天 07:30 / 21:30 自动更新网盘中的 3 份 JSON（含 `rowing_history` 与 `monthly_rollups`）。

  5. **Web 职责重构（GitHub Pages 极简蓝牙拉取器 + Google Drive 私人在线全项 AI 教练）**：
     - 将 GitHub Pages（[.github/workflows/pages.yml](file:///c:/Users/linha/Codex/PF550_Z/.github/workflows/pages.yml)）精简为专职单文件蓝牙拉取器 [tools/pf550_sync.html](file:///c:/Users/linha/Codex/PF550_Z/tools/pf550_sync.html)（含单桨力曲线即时抽查与一键直传 Drive）；
     - 将在线 AI 教练迁移至私有 Google Drive + Apps Script（[tools/gas_wellness_sync.gs](file:///c:/Users/linha/Codex/PF550_Z/tools/gas_wellness_sync.gs) + [tools/gas_coach_ui.html](file:///c:/Users/linha/Codex/PF550_Z/tools/gas_coach_ui.html)，`Only myself` 仅自己登录可见），并配套独立只写上传桥 [tools/gas_log_upload.gs](file:///c:/Users/linha/Codex/PF550_Z/tools/gas_log_upload.gs) 与 `.\tools\dev.ps1 sync-coach` 本地一键镜像命令；
     - 扩展全项耐力教练套件（[tools/multisport_analyzer.py](file:///c:/Users/linha/Codex/PF550_Z/tools/multisport_analyzer.py) + 骑行/跑步/游泳/综合 4 个新 Skill），共 5 位双版本 AI 教练。

- **2026-12-31 ~ 2027-01-01 BLE 时间信标与时钟/UI 闭环（已合并至 `main`）**：
  1. **P1/P2 三级时钟纠偏与全端真实时间排序**：[src/flight_log.c](file:///c:/Users/linha/Codex/PF550_Z/src/flight_log.c) 新增 `FL_TZ_ROWER (-126)` 与 `g_rower_boot_epoch_s`，同次开机内 P2 表头时钟可被后续 P1 校时按 `(be - rbe)` 精确回溯纠偏；[src/pf550_service.c](file:///c:/Users/linha/Codex/PF550_Z/src/pf550_service.c) 将 `0x23 0x0B` 降级为 P2；Web 教练 / Studio / `rowing_analyzer.py` 全量按真实训练时间降序排序并内置 `+8h` 双偏移兜底。
  2. **小米 Mix 2S → nRF52840 `PFCL` BLE 时间信标**：
     - 统一广播协议：`0xFF` Manufacturer Data，Company ID `0xFFFF`（LE）+ 11B 载荷（`"PFCL"` + `uint32_t LE` UTC epoch + `int8_t` `tz_qhr` + `uint16_t LE` CRC-16/CCITT-FALSE）；
     - 固件侧 [src/rower_central.c](file:///c:/Users/linha/Codex/PF550_Z/src/rower_central.c) 在 `scan_cb()` 放行 `ADV_NONCONN_IND`/`ADV_SCAN_IND` 被动解析 `PFCL`，60s 限频调用 P1 `flight_log_set_clock()` 并记录 `BEACON_SYNC` A 区事件；**蓝板实测开机仅 16 ms（`0.049s → 0.065s`）完成精准校时**；
     - 新增零第三方依赖 Android 极简工程 [tools/android_time_beacon/](file:///c:/Users/linha/Codex/PF550_Z/tools/android_time_beacon/README.md)（前台 `BeaconService` 每 3s 刷新不可连接广播）及云端编包工作流 [.github/workflows/android-beacon.yml](file:///c:/Users/linha/Codex/PF550_Z/.github/workflows/android-beacon.yml)，已成功在小米 Mix 2S 安装并实测通过。
  3. **Web 首次校时状态徽章**：[src/flight_log.c](file:///c:/Users/linha/Codex/PF550_Z/src/flight_log.c) 记录本次开机最早一次 P1 校时时间戳 `g_first_sync_epoch_s` 并在 `STAT` JSON 输出 `clock_trusted` 与 `clock_first_sync`；[tools/pf550_sync.html](file:///c:/Users/linha/Codex/PF550_Z/tools/pf550_sync.html) 与 [tools/studio/device_sync.js](file:///c:/Users/linha/Codex/PF550_Z/tools/studio/device_sync.js) 顶部状态栏按本地时区展示 `🕒 已校时 · 首次 HH:MM:SS` / `🕒 仅表头时钟` / `🕒 未校时`。
  4. **GAS 私人教练逐桨明细表头吸顶**：[tools/gas_coach_ui.html](file:///c:/Users/linha/Codex/PF550_Z/tools/gas_coach_ui.html) 表格改为 `border-collapse: separate` + `th { position: sticky; top: 0; z-index: 2; }`，明细滚动时表头始终锁定可见。

---

## 5. 当前状态、实测记录与已知细节备忘

- **当前仓库与线上状态（2027-01-01）**：
  - **离线单元测试**：`.\tools\dev.ps1 test-unit` **65 / 65 全部通过**（含 `PFCL` CRC16、固件/Web `clock_first_sync` 契约及 P1/P2 时钟纠偏单测）；
  - **双板刷机状态**：**蓝板（`DEV: 0B7464E802311687`）** 已刷入最新 `COACH` 固件（`404,992 B`，`base=0x00031000`，含 `PFCL` 信标 + `clock_first_sync`）并实测与小米 Mix 2S 16ms 校时通过；**红板（`PROD: 38F0CD6FE343760E`）待刷入最新 `COACH` 固件**（`.\tools\dev.ps1 flash -Target prod -Force`）；
  - **GitHub Pages**：`https://linhaoran.github.io/PF550_Z/` 已推送更新（`41d45e7`），含首次校时徽章；
  - **Google Drive 私人教练（GAS）**：[tools/gas_coach_ui.html](file:///c:/Users/linha/Codex/PF550_Z/tools/gas_coach_ui.html) 逐桨明细吸顶表头已改好，待执行 `.\tools\dev.ps1 gas -GasAction deploy -GasTarget coach` 原地部署并提交推送；
  - **实测固件表现**：COACH v2 78 点 DPCM2 固件已连续完成 5000m（`B014`）、2000m（`B018`/`B019`）与 4999m（`B020`，23m42s / 26,072 帧五路全并发 `drop=0/0` / `0` 断连 / `faults=OK` / 661 KB 手机无线拉取零差错）。
- **个人长期生理基线快照（2026-12-27 实测建库）**：
  - 90 天窗口：总练 `92.2h`（近 1 年 `302h`，资深骑跑底子转划船）、Peak `CTL=58.9`、RHR 中位 `55.0`（`51–57`）、HRV 中位 `49.5`（`45–53`）、睡眠均 `7.09h`、Body Battery 峰均 `75.1`、日均步数 `8,248`、体重稳步 `89.9 → 87.4 kg`。
- **历史 2520m 链路压测基准**（[logs/pf550_20261222_193320.log](file:///c:/Users/linha/Codex/PF550_Z/logs/pf550_20261222_193320.log)，10m44s，230 桨，12,466 帧）：
  - **0 Errors / 0 Warnings / 0 Disconnects / `drop=0/0`**，彻底消除 V3.1 的 100s 周期性堵死与表头重启。

### 已知协议与链路细节备忘（后续排查参考）
1. **PF-R550 `FEC2 (41 00)` Byte 8 为“当前分段平均心率”，非 1Hz 瞬时心率**：
   - `41 00` 11B 帧布局已进一步明确：`[2..3]=分段序号 (00 00 / 01 00 / 02 00)`、`[4..5]=分段平均配速 (0.1s/500m)`、`[6..7]=分段平均桨频 (0.1 spm)`、**`[8]=分段平均心率 (bpm)`**、`[9..10]=总距离 (m)`。
   - 5000m 课程默认按 1000m (`E8 03`) 分段，因此在跨越 `1000m`（`131 → 149`）与 `2000m`（`153 → 159`）分段边界时，Byte 8 会因均值清零而瞬间校准到当前真实心率，其余时刻呈滞后均值缓变。
   - 已通过一次性探测确认：表头 `2AD1 0x00FE` 固定 19B（无心率字节）、`0x0180` 全零、`FEC3` 仅在完训结束时下发 2 帧汇总记录（如 `00 00 00 01/02 02 <ts4> ...`）。若未来希望 ErgData/MyWhoosh 获得无滞后的 1Hz 瞬时心率，可在 nRF52840 上增加 1 路 ANT+ Slave 通道直收 F255 心率广播。
2. **手机端外设实际连接参数备忘**：
   - **ErgData（`id=1 PM5`）**：连接 5s 后会先接受我方请求的 `60.00ms`，但 0.75s 后下发 `sample_rate_code=2` 时会主动切回 **`15.00ms / lat=0 / to=5000ms / 2M PHY`**。在 Central 素数间隔 `21.25ms` 下无冲突。
   - **船道 App（`id=0 PF-R550`）**：握手稳定后手机端主动设为 **`30.00ms / lat=0 / to=420ms / 2M PHY`**。注意其 `to=420ms`（仅容忍连续丢 14 个间隔）较紧；若后续出现船道 App 偶发 `reason 0x08` 断连（而非表头断连），可优先从此项及船道手机后台省电/射频干扰入手排查。
3. **待跟进 / 下阶段可选事项**：
   - 如尚未在 `script.google.com` 完成部署，按 [USER_MANUAL.md](file:///c:/Users/linha/Codex/PF550_Z/USER_MANUAL.md) 7.3 节将 [tools/gas_wellness_sync.gs](file:///c:/Users/linha/Codex/PF550_Z/tools/gas_wellness_sync.gs) 跑一次 `testRunNow` + `setupDailyTrigger` 即可开启 24/7 云端定时更新；
   - 若未来想把 `v3.4.2+` COACH v2 正式打包固化为新版本号（如 `v3.5.0`）并升级 PROD 日常用板，切 `main` 更新 `VERSION`/`CHANGELOG.md` 后跑 `.\tools\dev.ps1 release -LogProfile coach` + `flash -Target prod`；
   - 若后续需要消除船道/ErgData 心率的分段均值滞后，可在 nRF52840 增开 1 路 ANT+ Slave 通道直收 Garmin F255 心率广播；
   - 若后续想把公开仓库中 `tools/coach_reports/` 脱敏并改走私有报告库同步（或浏览器 IndexedDB 本地持久化），可随时扩展 [tools/studio/store.js](file:///c:/Users/linha/Codex/PF550_Z/tools/studio/store.js)。
