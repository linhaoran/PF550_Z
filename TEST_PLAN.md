# PF550_Z V3.4.2+ 完整测试方案

> **适用固件**：`build/zephyr/zephyr.uf2`（V3.4.2+，单固件同时支持真机透传与串口 `pf sim` 桌面模拟，含 `DEBUG` / `COACH v2` 双日志 Profile）  
> **硬件平台**：`nice!nano v2`（nRF52840 / Adafruit Bootloader 0.11.0 + S340 6.1.1 / 启动基址 `0x00031000`）  
> **核心功能**：物理表头接入（`21.25ms` 素数间隔 / `lat=0` / `to=4000ms` / `2M PHY` / `+8dBm` / `MTU=200` / `DLE=204B`）→ 三路独立 BLE（船道 `PF-R550-0200012` / ErgData `PM5 430550012 Row` / MyWhoosh `PF550-FTMS-Row`）+ ANT+ FE-C (`55000`，完全独立不发 `FINISHED`) + 三路同步启停（FTMS 方案 B 从属）+ 15 分钟真断链休眠（`WAIT_OFF`）+ PWM 柔光 11 态蓝灯 + USB Shell (`pf550>`)。

---

## Stage 0：固件产物校验与一键刷机（耗时约 2 分钟）

1. **校验 UF2 产物安全性**（确认基址 `0x00031000`、nRF52840 FamilyID `0xADA52840`、Flash < 752 KB）：
   ```powershell
   .\tools\dev.ps1 verify
   .\tools\dev.ps1 test-unit
   ```
   - **通过标准**：`verify` 返回 `[OK]`，`test-unit` **60/60** 全绿。

2. **一键刷机并自动接管串口日志**：
   ```powershell
   .\tools\dev.ps1 flash
   ```
   - 双击 `nice!nano v2` 的 `RST` 按键，等待出现 `NICENANO` 盘后脚本会自动校验 `S340`、复制 `zephyr.uf2` 并启动串口监视。
   - **通过标准（观察启动日志）**：
     - `Status LED initialized (PWM soft glow ~3.2%)`
     - `ANT Stack initialized: ...` 且 `ANT+ FE-C Rower configured (dev=55000, type=17, freq=2457MHz)`
     - 打印 3 个互不相同的 `BLE Identity 0/1/2` 静态随机 MAC 地址
     - `Scanning for real PF-R550 rower...`
     - 正式版未连真机前，`STAT` 行显示 `PF550=OFF | PM5=OFF | FTMS=OFF | ANT=OFF`（静默不发广播）。

3. **验证 USB Shell 交互命令**（在 `monitor` 窗口中直接回车输入）：
   ```text
   pf stat
   ```
   - **通过标准**：正常打印 `Rower / BLE / ANT+ / LED` 四行实时状态。

---

## Stage 1：板载柔光蓝灯 10 态逐项验收（耗时约 2 分钟）

在 `monitor` 窗口依次输入 `pf led 0` ~ `pf led 9`，逐项肉眼确认柔光亮度舒适（~3.2% 不刺眼）且闪烁节奏清晰：

| 命令 | 状态名 | 预期灯效（硬件 PWM 多级柔光，高区分度） |
| --- | --- | --- |
| `pf led 0` | `BOOT` | 开机 3.2% 柔光亮 0.5 秒后熄灭 |
| `pf led 1` | `SEARCH` | **平滑呼吸灯**（3 秒周期 `0% ↔ 3.6%` 柔和渐变，扫描表头） |
| `pf led 2` | `CONNECTING` | **明快中速闪**（120ms 亮 / 120ms 灭，连接与服务发现中） |
| `pf led 3` | `WAIT_DATA` | 灭底每 1.2 秒**双闪一下**（已订阅，等待首帧数据） |
| `pf led 4` | `LIVE_IDLE` | **3.2% 柔光常亮**（表头在线 + ANT+ 运行，0 路 BLE 连接） |
| `pf led 5` | `CONN_1` | 0.5% 微光底 + 每 2.4 秒 **1 次** 6.5% 清晰闪脉冲（1 路 BLE 已连） |
| `pf led 6` | `CONN_2` | 0.5% 微光底 + 每 2.4 秒 **2 次** 6.5% 清晰闪脉冲（2 路 BLE 已连） |
| `pf led 7` | `CONN_3` | 0.5% 微光底 + 每 2.4 秒 **3 次** 6.5% 清晰闪脉冲（3 路 BLE 全连） |
| `pf led 8` | `GRACE` | 较亮 5% **均匀慢闪**（400ms 亮 / 400ms 灭，10 秒断连宽限） |
| `pf led 9` | `IDLE_SLEEP` | 全灭静默，每 5 秒极暗 1.5% 轻闪 80ms（15 分钟无拉桨真断链休眠 / `WAIT_OFF`） |
| `pf led 10` | `ERROR` | 8% 极速爆闪（60ms 周期，严重故障） |
| `pf led auto` | 恢复自动 | 回到自动状态机 |

---

## Stage 2：桌面无真机自动化验证（PC 蓝牙 + 佳明手表，耗时约 5 分钟）

> 无需单独重编模拟版固件！直接用正式版固件在串口开启桌面模拟：

1. **在 `monitor` 终端输入**：
   ```text
   pf sim on
   ```
   - **预期**：串口打印 `Relay outputs ENABLED (BLE x3 + ANT+ 55000)`、`ANT+ FE-C Rower channel OPEN (dev=55000, 4Hz)`，三路蓝牙广播全部开启，蓝灯变为 `LIVE_IDLE`（常亮柔光）。

2. **另开一个 PowerShell 窗口运行 PC 端自动化蓝牙套件**：
   ```powershell
   .\tools\dev.ps1 test-ble -Seconds 8
   ```
   - **通过标准（全部 4 项均为 `[PASS]`，报告自动存入 `logs/`）**：
     - `[PASS] BLE Scan & Distinct MACs`：同时扫到 `PF-R550-0200012`、`PM5 430550012 Row`、`PF550-FTMS-Row`，3 个 MAC 互不相同。
     - `[PASS] GATT Isolation [pf550/pm5/ftms]`：
       - `pf550` 仅含 `1826/7bc4fec0/180A/180F/FD00`，无 `ce06*`、无 `0x2ACC`；
       - `pm5` 仅含 `ce060000/0010/0020/0030`，无 `1826/7bc4fec0/FD00`；
       - `ftms` 仅含 `1826(2ACC/2AD1/2AD3/2AD9/2ADA)` + `180A`，无 `ce06*`/无私有服务。
     - `[PASS] Live Data [pf550/pm5/ftms]`：
       - `pf550` 持续收到 `0x00FE`（`spm=24, pace=125, watts=180`）与 `0x0140` 力曲线；
       - `pm5` 持续收到 `0x31 / 0x32 / 0x33 / 0x35 / 0x36` Mux 帧、`0x003D` 力曲线及 CSAFE `GETSTATUS` 应答；
       - `ftms` 读出 `2ACC=86 4A 00 00 00 00 00 00`，收到 `2AD1`（20 字节，`flags=0x08FC`）及 `2AD9` Indication `80 00 01`。
     - `[PASS] Concurrent 3-BLE`：三路同时连接收包 8 秒，3 个 `rx_counts` 均持续增长且无掉线。
   - **同步观察蓝灯**：3 路并发测试期间蓝灯应显示 `CONN_3`（常亮每 2 秒熄灭闪 3 下）。

3. **桌面验证 ANT+ FE-C (`55000`)**：
   - 打开佳明手表/码表 → 添加传感器 → 健身器材（FE-C），或直接打开室内划船（若旧手表已配对 `55000` 会自动重连）。
   - **通过标准**：手表实时显示功率 `180 W`、桨频 `24 spm`、距离持续递增；`pf stat` 中 `ANT+ : OPEN (dev=55000 ticks=...)` 计数以约 4/秒 持续增长。

4. **桌面验证全局同步 STOP 注入**：
   - 保持手机任一 App（或手表）连着模拟源，在串口输入：
     ```text
     pf sim stop
     ```
   - **通过标准**：串口打印 `GLOBAL 4-WAY SYNC STOP (origin=SHELL)`，PM5 推完训汇总回 Ready（主循环无卡顿）、FTMS 推 `2ADA=02 01` + Idle、**ANT+ 保持独立不发 `FINISHED`**。

5. **关闭模拟，准备上真机**：
   ```text
   pf sim off
   ```

---

## Stage 3：真实 PF-R550 划船机全链路实测（耗时约 15 分钟）

> **准备**：拔掉电脑 USB（或保留 USB 接笔记本跑 `.\tools\dev.ps1 monitor` 全程录日志），**若手机之前连过旧固件，建议在系统蓝牙里“忽略”旧的 `PF-R550-0200012` / `PM5` 设备以清空手机 GATT 缓存**。

### 3.1 开机静默 + 表头接入 + 10 秒断连宽限
1. **划船机关机时给板子上电**：
   - 蓝灯呈 `SEARCH`（每秒短闪 1 下）；手机蓝牙扫不到 `PF-R550-0200012` / `PM5` / `PF550-FTMS-Row`，手表搜不到 `55000`。
2. **开启划船机表头（拉一下桨唤醒表头）**：
   - 蓝灯 `SEARCH` → `CONNECTING` → `WAIT_DATA` → `LIVE_IDLE`（常亮柔光）。
   - 串口日志出现 `Mirrored DIS[0..4]`（真实表头厂商/型号/固件版本已镜像）及 `Relay outputs ENABLED (BLE x3 + ANT+ 55000)`。
3. **测试 10 秒断连宽限**：
   - **场景 A（短暂断连 < 10s）**：断电/移远后 5 秒内恢复，蓝灯从 `GRACE`（300ms 慢闪）无缝回到 `LIVE_IDLE`，已连 App 不断线。
   - **场景 B（真实关机 > 10s）**：关闭划船机表头 10 秒后，蓝灯从 `GRACE` 回到 `SEARCH`，三路 BLE 自动断开并停止广播，ANT+ 通道关闭。

### 3.2 船道全透传验收（单连）
- 打开船道 App 连接 `PF-R550-0200012`：
  - **通过标准**：
    1. 不再误报“有新固件可更新”（因 `180A` DIS 已动态镜像真实表头版本）；
    2. 自由划 & 设定目标距离（如 500m）均能下发到表头并正常计米、桨频、配速、功率、阻尼系数全部实时刷新；
    3. 蓝灯变为 `CONN_1`（常亮每 2 秒熄灭闪 1 下）。

### 3.3 ErgData 验收（单连 & 与船道同连）
- 打开 ErgData 连接 `PM5 430550012 Row`：
  - **通过标准**：
    1. 连上后即使 ErgData 启动握手发送 `SET_SCREENSTATE(1, 2)`，也被 3 秒双门控安全吸收，**不会**锁死数据、**不会**停掉船道；
    2. 开始划桨后，距离、配速 `/500m`、桨频 `s/m`、瓦数 `W`、总时间与**实时力曲线**全部同步更新；
    3. 船道与 ErgData 同时连接时，两路数据独立流畅刷新，蓝灯变为 `CONN_2`。

### 3.4 MyWhoosh 标准 FTMS（方案 B）验收
- 打开 MyWhoosh（或 EXR / Kinomap / nRF Connect）连接 `PF550-FTMS-Row`：
  - **通过标准**：
    1. 识别为标准划船机（FTMS Rower），桨频、功率、配速、距离实时刷新；
    2. 船道 + ErgData + MyWhoosh 三路同连时，蓝灯变为 `CONN_3`，佳明手表同时收 ANT+ `FE-C 55000` 数据，四路数据一致无互相卡顿。

### 3.5 四路同步启停闭环验收（核心验收表）

每项测试均在**四路全连并已划行 ≥ 50 米（耗时 > 5 秒）**状态下执行：

| 用例编号 | 触发动作 | 预期表头行为 | 预期船道行为 | 预期 ErgData 行为 | 预期 MyWhoosh (FTMS) 行为 | 预期佳明 ANT+ 行为 |
| --- | --- | --- | --- | --- | --- | --- |
| **SYNC-1** | **物理表头**按停止/清零 | 停止训练 | 收到 `FEC2 25 0B 02` 同步结束 | 自动弹出完训汇总并回 Ready | 收到 `2ADA=Stopped` 回 Idle | **独立保持 `IN_USE`（不发 `FINISHED`）** |
| **SYNC-2** | **船道 App** 点结束 | 收到 `FEC1 25 0B 02` 同步停机 | 本地结束 | 同步完训汇总回 Ready | 同步 Stopped 回 Idle | **独立保持 `IN_USE`（不发 `FINISHED`）** |
| **SYNC-3** | **ErgData** 点结束训练 | 收到 `FEC1 25 0B 02` 同步停机 | 收到 `FEC2 25 0B 02` 同步结束 | 保存本次训练回 Ready | 同步 Stopped 回 Idle | **独立保持 `IN_USE`（不发 `FINISHED`）** |
| **SYNC-4** | **ErgData** 刚连上 < 3 秒（未划行） | **不受影响** | **不受影响** | 保持 Ready | **不受影响** | **不受影响** |
| **SYNC-5** | **MyWhoosh** 点暂停 / 重置 / 结束（方案 B） | **不受影响，照常划行** | **不受影响，照常计米** | **不受影响，照常计米** | 仅 MyWhoosh 本地停止/暂停 | **不受影响，照常广播** |
| **SYNC-6** | 停机 4 秒后**直接重新拉桨** | 开始新训练 | 新训练计米 | 自动唤醒进入新训练 | 自动推 `2ADA=Started` 计米 | 自动切回 `IN_USE` 计米 |

### 3.6 长时间稳定性与异常恢复测试
- **20 分钟持续划行压测**（三路 BLE + ANT+ 全开）：观察串口日志无 `err=`、`drop:`、无重启，任意 App 杀掉后台后重新打开可 3 秒内重连恢复数据。
- **排障利器**：若任意一步出现异常，在串口输入 `pf dump on` 开启原始报文抓包，复现后发给我 `logs/pf550_*.log` 与 `logs/ble_verify_*.json` 即可秒定位。

---

## V3.0 专项验收清单（已合入当前固件）

1. **小米 15 同款 BLE Central 参数握手核对**：
   - 物理 PF-R550 表头连上并完成订阅后，串口日志必须完整打印以下 4 项：
     - `Rower PHY updated: tx=2 rx=2 (1=1M 2=2M)`
     - `Rower DLE updated: tx=204B/... rx=204B/...`
     - `Rower active MTU=200`
     - `Rower conn params: int=21.25ms lat=0 to=4000ms` *(V3.2 素数间隔抗 MPSL 谐波锁相；取代 V3.0 旧值 `30.00ms/lat=5`)*
2. **15 分钟真断链休眠 + `WAIT_OFF` 防通宵亮屏验收**：
   - 表头连上后在串口输入 `pf timeout 15`（临时缩短至 15 秒便于测试）；
   - 静止不拉桨满 15 秒后，观察：
     1. 串口打印 `No stroke for 15s -> entering true idle sleep (will disconnect physical PF-R550)`、`Relay outputs DISABLED`、`Idle sleep: disconnecting PF-R550 ...`；
     2. **物理表头屏幕蓝牙图标立刻变为“未连接”**；
     3. `STAT` / `pf stat` 显示 `rower=WAIT_OFF`、`standby=1`，蓝灯进入 `IDLE_SLEEP`，且物理表头尚未熄屏前**绝不重连**；
   - 等待物理表头自动黑屏关机（或手动关闭表头蓝牙）满 20 秒：
     - 串口打印 `Physical PF-R550 confirmed OFF (>=20s adv silence) -> resuming silent SCAN` 与 `Console confirmed OFF -> idle standby cleared, ready to auto-wake on next power-on`；
   - 再次拉桨/开机表头，确认 1~2 秒自动重连并恢复三路 BLE + ANT+；
   - 测完输入 `pf timeout 900`（或重启板子）恢复默认 15 分钟；如需中途强行退出 `WAIT_OFF`，可输入 `pf wake`。
3. **ErgData 平均配速 0.1s 精度 + 5000m 长距离不重启压测**：
   - 船道 + ErgData + Garmin F255 同开完成 5000m 课程或自由划；
   - 确认 ErgData 实时及完训记录中的平均配速精确显示 `x:xx.x`（不再截断为 `.0`），三端运动记录均完整保存，且物理 PF-R550 表头全程无黑屏重启。

---

## Stage 4：V3.4.2+ 三级校时、防重拉取、精简包与云端/本地 AGY 双通道验收

### 4.1 三级校时与防倒流（`_unchecked` / `notime`）
- **P1（最高可信）**：连接船道 App（下发 `0x23` 校时帧）或连接 `PF550-Sync`（发送 `TIME <unix_s> <tz_qhr>`）；
  - **通过标准**：`clock_synced: true`，拉取文件名格式为 `pf550_ble_Bxxx_Sxxx_YYYYMMDD_HHMMSS.json`，`board_session.clock_status == "trusted"`，且后续物理表头时间**无法**覆盖已锁定的可信时钟。
- **P2（物理表头兜底）**：仅连接物理 PF-R550 表头（未开船道、未连 `PF550-Sync`）直接开划：
  - 若表头时间 `>=` Flash 历史可信最晚水位线且超前 `<= 365 天`：正常采信，生成 `YYYYMMDD_HHMMSS.json`；
  - 若表头时间被重置/倒流（早于水位线）或异常跳变 `> 1 年`：保留表头时间并标 `tz_qhr=-127`、文件名后缀 **`_unchecked`**、`clock_status == "unchecked"`，且**不污染**历史水位线；
  - 若表头时间归零（`< 1700000000`）：文件名后缀固定为 **`notime`**、`clock_status == "unsynced"`。
- **事后自动纠正**：同一开机周期（`boot_seq` 未变）内先记为 `notime` / `unchecked` 的进行中场次，后续连船道 `0x23` 或 `PF550-Sync TIME` 后自动升级为真实可信时间。

### 4.2 确定性防重拉取与既有 AI 点评保留
1. 对同一场训练重复执行 `.\tools\dev.ps1 pull`（USB 或 `-Ble`）或在 `pf550_sync.html` / `PF550_Z Studio` 重复拉取；
2. **通过标准**：
   - `logs/pulled/` 与 Google Drive 目录下**不产生重复副本**（同名文件原地覆盖）；
   - 已存在 AI 双版本点评的 `tools/coach_reports/report_*.json` 在重拉时输出 `(preserved existing AI review)`，`ai_coach` 与 `ai_coach_editions.{standard,strict}` 完整保留。

### 4.3 AI 精简摘要包与 0 AGY 额度 3 步闭环
1. 执行 `.\tools\dev.ps1 pull`、`rowing_analyzer.py extract`、`multisport_analyzer.py extract / extract-overall`；
2. **通过标准**：
   - 完整日志与 `report_*.json` 原样保留，同时自动生成 `logs/ai_brief_<SESSION_ID>.json`（典型体积 ~6–11 KB，约省 **92%–94%**，含 `strict_audit` / `wellness` / `recent_same_sport`）；
   - 全部 6 个 `.agents/skills/*-coach*` 仅读取 `logs/ai_brief_<SESSION_ID>.json`；
   - 执行 `.\tools\dev.ps1 ai-brief -Copy` → 贴进 Gemini Skill 复制返回的 JSON → 执行 `.\tools\dev.ps1 ai-merge`（自动剥离 UTF-8 BOM 与 Markdown 代码块围栏、合并双版本、重建索引并镜像同步 Google Drive）。

### 4.4 Google Drive 私人在线教练面板验收
1. 确认 GAS 后端与前端已通过 `.\tools\dev.ps1 gas -GasAction deploy -GasTarget coach`（或粘贴 `Code.gs` + `CoachUI.html`）更新部署；
2. **通过标准**：
   - 顶部「全项训练记录库」及详情页日期胶囊统一**按浏览器本地时区**显示 `今天/昨天/前天/MM-DD HH:mm`（划船报告不再把相对时长区间 `00:00:00 – ...` 误显示为 `00:00`）；
   - 「Drive 待分析原始日志」基于 `raw_logs_meta.json` 增量缓存（`v: 3`，含 `+8h` 未来时钟防护与 `exportedAt` 兜底）单行显示 `短日期 时:分 · 🚣 距离 · 时长 · 功率(配速) · 心率`（悬停展示完整文件名、训练/上传时间、桨数、RPE、备注及 `⚠时间未核验` 提示）；
   - 「🏃 活动记录 (F255 / Intervals)」复用 `wellness_context.json -> recent_activities`（默认剔除划船，可勾选「含划船」/「仅未复盘」），展示最近 10 条活动，悬停展示运动时长、运动距离、平均功率、心率（均/最高）、负荷与热量；
   - 通过 3 级键（`session_id` → 硬件主键 `Bxxx_Sxxx` → 源文件名/距离+桨数指纹）或活动 `activity_id` 与上方训练记录库实时对齐状态，状态与按钮全部图标化（`🟡`/`⏳`/`✅`/`📊`；`⚡`/`🤖`），点击已匹配行可直达对应复盘报告；
   - **`⚡`** 按钮一键完成云端定量提取（活动生成带 `摘要` 徽章的汇总级报告）+ 单次双版本 Gemini 点评（默认 `gemini-flash-latest`，503/429 快速降级 `gemini-flash-lite-latest`，Toast 展示模型名与精确耗时 `elapsed_ms`）；
   - **`🤖`** 按钮将任务写入 Drive `agy_queue.json`（`status: "pending"`，活动含 `kind: "activity"`）并复制对应项目复盘指令到剪贴板，本地 `agy_queue.py` 消费/对账后标记 `"done"`。

