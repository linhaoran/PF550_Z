# PF550_Z 操作手册（刷机 · 版本 · 连接 · 调试 · 日志 · 训练分析）

> 适用硬件：单颗 nRF52840（`nice!nano v2`，Bootloader `0.11.0 + S340 6.1.1`，App 基址 `0x00031000`）  
> 适用固件：PF550_Z V3.4.2+（支持 `DEBUG` / `COACH v2` 双日志 Profile、无线 `PF550-Sync` 与双版本 AI 复盘系统）  
> 线上蓝牙日志拉取器（GitHub Pages HTTPS，纯静态 nRF52840 无线下载 + 一键直传 Drive）：https://linhaoran.github.io/PF550_Z/  
> 私人在线 AI 教练（Google Drive + Apps Script 私有 Web App，仅自己登录可见）：见第 7.3 节部署指南  
> 所有命令默认在仓库根目录 `c:\Users\linha\Codex\PF550_Z` 的 PowerShell 中执行。

---

## 目录

1. [硬件概览、双板分工与状态灯速查](#1-硬件概览双板分工与状态灯速查)
2. [编译与刷机指南](#2-编译与刷机指南)
3. [版本管理、切换与回滚](#3-版本管理切换与回滚)
4. [设备连接与日常使用](#4-设备连接与日常使用)
5. [故障排查与深度调试](#5-故障排查与深度调试)
6. [日志查看与数据导出](#6-日志查看与数据导出)
7. [训练情况 AI 分析与复盘看板](#7-训练情况-ai-分析与复盘看板)
8. [附录：高频命令一页速查](#8-附录高频命令一页速查)

---

## 1. 硬件概览、双板分工与状态灯速查

### 1.1 系统信号拓扑

单颗 nRF52840 作为中继连接物理 PF-R550 划船机表头，同时并发输出 3 路严格隔离的 BLE 信号与 1 路 ANT+ 信号：

| 输出通道 | 广播名 / 设备号 | 对接 App / 设备 | 核心职责 |
| :--- | :--- | :--- | :--- |
| **BLE ID 0** | `PF-R550-0200012` | 船道 App | 100% 双向透传 + 晚连 `START` 帧重放 + 同步启停 |
| **BLE ID 1** | `PM5 430550012 Row` | ErgData (Concept2) | PM5 协议仿真 + `0x003D` 力曲线（含丢片线性插值）+ 完赛自动上传日志并回 READY |
| **BLE ID 2** | `PF550-FTMS-Row` | MyWhoosh / EXR / Kinomap | 标准 SIG FTMS 划船机（方案 B 纯从属，仅跟随启停，不干扰其他端） |
| **BLE ID 3** | `PF550-Sync` | PC 命令行 / 复盘网页 | **非运动态无线日志同步链路**（运动时零干扰关闭，闲置/课后自动广播，免拔插拉取 128KB 黑匣子与 A 区事件） |
| **ANT+ FE-C** | Device `#55000` | Garmin 手表 / 码表 | 4 Hz 划船功率/桨频/距离/配速广播 |

### 1.2 双板台账与双日志 Profile 分工

两块板子使用完全一致的无线标识（换板无需重新配对 App/手表），台账记录在 [boards/boards.json](file:///c:/Users/linha/Codex/PF550_Z/boards/boards.json)：

| 板卡角色 | 芯片序列号 | 推荐刷入 Profile | 典型用途 |
| :--- | :--- | :--- | :--- |
| **蓝板**（`dev` 槽位） | `0B7464E802311687` | **`COACH`**（默认，按需切换 `DEBUG`） | 与红板交替使用，无特殊硬件区别；兼作 `dev` 分支实验与验证板卡，默认刷入 128 KB 逐桨训练黑匣子（COACH v2） |
| **红板**（`prod` 槽位） | `38F0CD6FE343760E` | **`COACH`**（[log_coach.conf](file:///c:/Users/linha/Codex/PF550_Z/boards/log_coach.conf)） | 与蓝板交替使用，无特殊硬件区别；128 KB 逐桨训练黑匣子（COACH v2：每桨 64B = 24B 遥测 + 二阶 4-bit DPCM2 压缩力曲线，每桨最高 78 原始点 / 兼容旧版 v1 40 点），保留 A 区 28 KB 精简事件 |

> **两种 Profile 的共同点**：三路 BLE + ANT+ 转发、四路同步启停、15 分钟真休眠与丢片线性插值逻辑 **100% 相同**；同一块板子在 `DEBUG` 与 `COACH` 之间来回切换刷机时，固件通过独立魔数（`PFS1` vs `PFC1`）自动兼容跳过旧格式页，不会崩溃。

### 1.3 11 态蓝灯速查表

| 灯效 | 状态含义 |
| :--- | :--- |
| **缓慢呼吸（3s 周期）** | `SEARCH`：正在扫描物理 PF-R550 表头 |
| **快速闪烁（120ms）** | `CONNECTING`：正在与物理表头建连/发现服务 |
| **暗底双闪（每 1.2s）** | `WAIT_DATA`：已订阅表头，等待首帧数据 |
| **柔和常亮** | `LIVE_IDLE`：表头在线 + ANT+ 开启，当前 0 个 BLE App 连接 |
| **微亮底 + 1 次脉冲（每 2.4s）** | `CONN_1`：已连接 **1 个** BLE App |
| **微亮底 + 2 次脉冲（每 2.4s）** | `CONN_2`：已连接 **2 个** BLE App（例如 船道 + ErgData） |
| **微亮底 + 3 次脉冲（每 2.4s）** | `CONN_3`：已连接 **3 个** BLE App（三路全并发） |
| **急促闪烁（400ms）** | `GRACE`：表头意外断开，10 秒宽限重连倒计时中 |
| **黑底极微闪（每 5s 闪一下）** | `IDLE_SLEEP`：无拉桨满 15 分钟已进入 `WAIT_OFF` 休眠（无线电全关） |
| **极速爆闪（60ms）** | `ERROR`：硬件或射频严重故障（插 PC 看 `pf log events`） |

---

## 2. 编译与刷机指南

### 2.1 环境初始化（新电脑首次执行）

确保已安装 **nRF Connect SDK v2.9.3**（位于 `C:\ncs\v2.9.3` 及 `C:\ncs\bin\nrfutil.exe`），然后创建工具链 Python 虚拟环境：

```powershell
.\tools\dev.ps1 setup
```

### 2.2 登记双板角色（首次使用旧板时执行一次）

```powershell
# 查看当前连接的板子身份与已登记台账
.\tools\dev.ps1 board

# 将当前插在 USB 上的旧板登记为 PROD 日常用板（启用防误刷保护）
.\tools\dev.ps1 board -Register prod
```

### 2.3 编译固件（按需选择 `coach` 或 `debug`）

`dev.ps1` 会为不同 Profile 使用独立构建缓存目录（`build_coach/`、`build_debug/`），日常增量编译自动复用已有 CMake 缓存直接走 Ninja（仅修改 `src/*.c` 时跳过 Devicetree/Kconfig 重配，通常数秒完成；修改 `prj.conf`/Kconfig/DTS 或 `git commit` 后由 Ninja 自动触发重配），并在编译结束后自动同步最新镜像到 `build\zephyr\zephyr.uf2` 且执行 S340 UF2 校验（确保基址 `0x00031000`、不超过 624 KB）：

```powershell
# 编译 COACH 训练黑匣子版（默认 profile，128 KB 逐桨力曲线黑匣子）
.\tools\dev.ps1 build                     # 等价于 -LogProfile coach

# 编译 DEBUG 调试排错版（仅排查底层蓝牙/故障时使用，80 KB 5s 快照 + 48 KB 故障箱）
.\tools\dev.ps1 build -LogProfile debug

# 桌面无划船机模拟版（可搭配任意 LogProfile）
.\tools\dev.ps1 build -LogProfile debug -Sim

# 修改 prj.conf / Kconfig / DTS 后建议强制全新重配
.\tools\dev.ps1 build -LogProfile coach -Pristine
```

> **仅做 UF2 安全校验**：`.\tools\dev.ps1 verify`

### 2.4 刷机操作

#### 方式 A：刷入 DEV 开发板（默认保护 PROD 不被误刷）

```powershell
.\tools\dev.ps1 flash
```

1. 脚本会等待板子进入 UF2 模式；**快速双击 `nice!nano v2` 上的 Reset 键**（或短接 `RST` 与 `GND` 两次），电脑出现 `NICENANO` U 盘。
2. 脚本自动核验板卡序列号、校验 UF2 合法性、拷贝刷入，刷完自动打开串口监听验证启动。
3. 如果想刷完不自动打开串口监控，可加 `-NoMonitor`：`.\tools\dev.ps1 flash -NoMonitor`。

#### 方式 B：安全刷入 / 升级 PROD 日常用板

PROD 板默认禁止直接刷入未归档的 `dev` 开发构建，必须使用 `releases/` 下的稳定发布包：

```powershell
# 刷入最新已归档的稳定版
.\tools\dev.ps1 flash -Target prod

# 刷入指定历史版本
.\tools\dev.ps1 flash -Target prod -Version v3.4.2
```

*(仅在明确要给 PROD 板临时测试开发版时，才可显式加 `-Force` 跳过保护。)*

#### 刷机后必做 2 步核验

```powershell
# 在串口终端输入（或 .\tools\dev.ps1 monitor -Cmd "pf ver" -Duration 3）：
pf ver          # 核对版本号、分支、[COACH] 或 [DEBUG] 标签及 HW-ID
pf log stat     # 核对 A/B 分区状态与 RAM 缓冲是否就绪
```

---

## 3. 版本管理、切换与回滚

### 3.1 分支约定

- **`dev` 分支**：日常开发、新特性验证、先刷 DEV 板实测数天。
- **`main` 分支**：仅存放经过真机实测的稳定版本；每次发版归档到 `releases/vX.Y.Z/` 并打 Git 注释标签。

### 3.2 完整发版流程（`dev` 测稳 → `main` 发版 → 升级 PROD）

```powershell
# 1. 确保 dev 已提交且实测稳定，切回 main 合并
git checkout main
git merge dev

# 2. 更新根目录 VERSION 与 CHANGELOG.md 后提交
git add VERSION CHANGELOG.md
git commit -m "chore: bump version to vX.Y.Z"

# 3. 执行一键发版（自动跑单测 + 编译 + UF2 校验 + 归档 releases/vX.Y.Z + 打 tag）
#    如需发布 COACH 版给主力板，加 -LogProfile coach
.\tools\dev.ps1 release -LogProfile coach

# 4. 刷入 PROD 日常用板
.\tools\dev.ps1 flash -Target prod
```

### 3.3 查看所有可切换/回滚版本

```powershell
.\tools\dev.ps1 releases
```

### 3.4 一键回滚或切换 Profile

- **回滚 PROD 板到历史稳定版**：
  ```powershell
  .\tools\dev.ps1 flash -Target prod -Version v3.4.2
  ```
- **将同一块板在 `DEBUG` 与 `COACH` 间切换**：
  ```powershell
  .\tools\dev.ps1 build -LogProfile coach   # 或 debug
  .\tools\dev.ps1 flash
  ```
  *(如需清空旧模式残留的 Flash 历史区，刷完后在串口执行一次 `pf log clear all` 即可。)*

---

## 4. 设备连接与日常使用

### 4.1 脱离 PC 的日常训练流程（推荐 `COACH` 版主板）

1. **给 nRF52840 上电**（USB 电源或电池供电）：蓝灯缓慢呼吸（`SEARCH`），此时**对外不广播 BLE/ANT+**，避免手机空连。
2. **唤醒划船机表头**（拉一下手柄或按表头开机）：约 3~5 秒内板子自动连上真实表头，蓝灯转为**柔和常亮**（`LIVE_IDLE`），三路 BLE 与 ANT+ 自动开启。
3. **按需连接你的设备（顺序任意，支持 1~3 路并发）**：
   - **船道 App**：搜索并连接 `PF-R550-0200012`；
   - **ErgData App**：搜索并连接 `PM5 430550012 Row`；
   - **MyWhoosh / EXR**：搜索并连接 `PF550-FTMS-Row`；
   - **Garmin 手表 / 码表**：配对 ANT+ 健身器材 `55000`（首次配对后后续自动秒连）。
4. **正常开划**：
   - 蓝灯脉冲数会反映当前已连接的 BLE App 数量（1/2/3 次脉冲）；
   - `COACH` 版会在后台 RAM 无感记录每一桨的高精度力曲线（v2 二阶 DPCM2，每桨最高 78 点，RMSE ~0.12%）与遥测（**即使完全不连任何手机 App 也会正常录制**）。
5. **完赛停桨**：
   - 在**划船机表头 / 船道 / ErgData** 任一端触发结束，四路自动同步停机；
   - ErgData 自动接收 8 步完赛摘要并上传 Logbook，随后自动回归 `READY` 状态；
   - 停桨 2 秒后，板子在低优先级后台自动把整场训练写入 128 KB 板载 Flash（零卡顿、不断连）。
6. **15 分钟自动真休眠**：
   - 划完不用手动断电。无拉桨满 15 分钟（默认 `900s`），板子自动关停三路 BLE 与 ANT+、主动断开表头并进入 `WAIT_OFF`（每 5 秒极微闪一次），确保表头正常自动熄屏省电；下次再开机划船自动秒连唤醒。

---

## 5. 故障排查与深度调试

### 5.1 打开串口监控与交互终端

```powershell
# 自动识别 nRF52840 (VID=0x2FE3)，断线自动重连，日志自动存至 logs/
.\tools\dev.ps1 monitor

# 非交互单次抓命令输出（如看 5 秒状态）
.\tools\dev.ps1 monitor -Cmd "pf stat" -Duration 5 -NoLog
```

### 5.2 串口 Shell (`pf550>`) 完整命令速查

| 命令 | 说明 |
| :--- | :--- |
| `pf ver` | 查看固件版本、Profile（`[COACH]`/`[DEBUG]`）、Git SHA、编译时间、HW-ID 与射频名称 |
| `pf stat` | 查看实时状态：表头链路/电量/心率/丢帧、休眠倒计时、三路 BLE、ANT+ 与灯效 |
| `pf log stat` | 查看板载黑匣子 A/B 分区页数占用率、RAM 缓冲使用率与当前故障标志 |
| `pf log events [N]` | 查看 A 区持久事件流水（最近 N 条，包含历史重启原因、连断错误码与完赛记录） |
| `pf log list` | 列出 Flash 中保存的所有历史场次（含距离、均功、心率、丢片/插值数、页数、故障码） |
| `pf log dump <id\|live>` | 导出指定场次或当前 RAM 中的数据（DEBUG 为 5s 快照，COACH 为逐桨 v2 78 点 DPCM2 / 兼容 v1 40 点曲线） |
| `pf log flush` | 手动立即将当前 RAM 场次刷入 Flash |
| `pf log clear <all\|events\|coach\|normal\|fault>` | 清空指定 Flash 分区 |
| `pf curve on\|off` | 开关实时力曲线诊断流（`FC_FRAG` + `FC_POS` + `FC_PM5_HDR/DAT`，配合 `lab` 使用） |
| `pf sim on\|off\|stop` | 无物理划船机时在桌面开启/关闭模拟划桨，或注入一次全局停机 |
| `pf timeout <秒>` | 临时调整无拉桨自动休眠时长（默认 `900`，`0` 为禁用） |
| `pf wake` | 强制退出 `WAIT_OFF` 休眠并恢复扫描 |
| `pf cfg [reset]` | 查看或一键恢复当前持久化配置（含上行/下行信号名称、开关与休眠/灯效参数；保留 B 区训练记录） |
| `pf led <0..10\|auto>` | 强制预览指定灯效，或恢复自动状态机 |
| `pf dump on\|off` | 开关原始 `0x2AD1` 十六进制报文打印 |

### 5.3 常见异常速查与定位思路

| 现象 | 第一步检查命令 | 常见原因与处理 |
| :--- | :--- | :--- |
| **连不上划船机或中途断连** | `pf log events` | 看 `ROWER DISC reason=0x..`：<br>• `0x08`：射频超时（信号遮挡/干扰，拉近板子与表头距离）<br>• `0x16`：本端主动断开（正常休眠或重置）<br>• `0x22` / `0x3e`：建连握手超时（表头刚唤醒或射频弱，自动重连即可）<br>• `disc_timeout_15s`：GATT 服务发现超时 |
| **板子意外重启** | `pf log events` | 看 `BOOT #N ... rst=0x... [FAULT:MCU_RESET]`，确认是否看门狗（10s WDT）或供电瞬间跌落 |
| **怀疑 ErgData 力曲线异常/锯齿** | `.\tools\dev.ps1 lab` | 连上串口自动开启 `pf curve on` 实测，核对：<br>• `gap` 与 `interp`：是否蓝牙丢片触发了线性插值<br>• `pm5MaxDiff`：转换误差应为 `0`<br>• 打开页面顶部「放大镜」切 `ErgData 手机比例 (1.5:1)` + `中上段放大`，区分真实生理双峰与传输问题 |
| **ErgData 完赛未保存或卡住** | `pf stat` / `pf log events` | 确认完赛时出现 `GLOBAL STOP` 与 `PM5 SUMMARY SENT`；若未同步，检查 ErgData 是否订阅 `0x0080` Mux |
| **三路蓝牙/ANT+ 自动化回归验证** | `.\tools\dev.ps1 test-unit`<br>`.\tools\dev.ps1 test-ble` | `test-unit` 跑 65 项离线协议/UF2/全项教练分析器/FIT解析/体能同步/Drive私有教练架构/`coach_brief`精简包/P1-P2时钟纠偏/真实时间排序/`PFCL`时间信标CRC16单测；`test-ble` 在 Windows 上自动扫描校验三路 BLE 服务与并发数据（需板子开启 `pf sim on` 或连接真机） |

### 5.4 Web 工具分工：本地完整版 `PF550_Z Studio` vs GitHub Pages 精简拉取器 vs Google Drive 私人教练

为了让**蓝牙采集**与**个人训练隐私**各司其职，Web 侧拆分为 3 个职责清晰的入口：

1. **GitHub Pages 极简蓝牙拉取器（公开 HTTPS，零个人隐私数据）**：
   - 源文件为单页零依赖 [tools/pf550_sync.html](tools/pf550_sync.html)，由 [.github/workflows/pages.yml](.github/workflows/pages.yml) 在合并至 `main` 后约 30 秒自动发布至 `https://linhaoran.github.io/PF550_Z/`（仅部署 `index.html` / `pf550_sync.html`，**不含任何 `coach_reports/` 或空壳教练页**）。
   - 专注解决「PC 距划船机 >10m 扫不到蓝牙」的痛点，全面支持 **`PF550-Sync` v2 原生 JSON 协议**：连上自动静默校时（`TIME`，在列表和导出 JSON 中写入真实训练日期时间；顶部状态栏实时展示**是否已精准校时**及**本次开机最早一次 P1 校时时间** `clock_first_sync`）、**Flash 水位进度条 / DEV-PROD 板识别 / 实时系统与表头电量快照（`SYS`）**、增量同步记忆与「⚡ 一键同步新场次」、**⚡ 立即落盘（`FLUSH`）**、72 B 二进制头 + 缺包区间精准补传（`DUMP <id> start cnt`）、**RPE 主观体感备注写入 JSON**、单次力曲线抽查、A 区事件过滤、折叠「⚙️ 运维与设置」抽屉（`CFG` 休眠/夜间 LED 亮度持久化、**「上行信号设置」**通配符/指定名称匹配与 `SCAN` 实扫选型、**「下行信号设置」**四路独立开关与 BLE 名称/ANT+ 设备号自定义、悬停/聚焦限制提示与违规禁保存、`WAKE`、`LED` 找板、`REBOOT`、`BOOT UF2` 免按键进刷机盘）、带二次确认的安全 `CLEAR` 清空、导出逐桨 CSV / 分享，以及配合只写上传桥 [tools/gas_log_upload.gs](tools/gas_log_upload.gs) **一键直传 Google Drive**。
   - **手机端浏览器要求**：**Android** 直接使用 Chrome / Edge（推荐「添加到主屏幕」）；**iPhone (iOS)** 请使用支持 Web Bluetooth 的 **Bluefy – Web BLE Browser**。
2. **Google Drive + Apps Script 私人在线 AI 教练（仅自己登录可见，跨设备随时看）**：
   - 由 [tools/gas_wellness_sync.gs](tools/gas_wellness_sync.gs) + [tools/gas_coach_ui.html](tools/gas_coach_ui.html) 组成，部署为 `Who has access: Only myself`，直接读取你的 Google Drive `中转/划船机/coach_reports/` 与 `wellness/`，详见第 7.3 节。
3. **PC 本地完整工作台 `PF550_Z Studio`（[tools/pf550_studio.html](tools/pf550_studio.html)）**：
   ```powershell
   .\tools\dev.ps1 studio   # 自动启动并打开 http://127.0.0.1:8765/pf550_studio.html#lab（默认落「🔬 力曲线实验室」）
   ```
   *(也兼容 `.\tools\dev.ps1 lab` / `.\tools\dev.ps1 coach`，分别直接打开对应 Tab；不启本地服务直接双击 `tools/pf550_studio.html` 也可离线浏览 `reports_bundle.js`。)*

PC 本地 `PF550_Z Studio` 三大功能 Tab 一览：
- **默认 Tab 1 — `🔬 力曲线实验室`**：实时查看每一桨力曲线与视觉放大镜（`ErgData 1.5:1` / `1:1` / 纵轴放大 / 红蓝差值带 / 峰谷标注 / 分片体检表），支持**横轴同步显示采样点序 + 10% 细粒度进度百分比**（鼠标悬停同步显示精确进度 %），并内置**理想基准曲线（Benchmark）对比**（支持「经典圆拱单峰 / 前驱饱满型 / 有氧稳态型」3 种模板、「按峰值 / 按均力等功」双对齐方式、±5% 理想通道带、理想贴合度定量卡片与「相对理想偏差」辅助图）；顶部快捷栏可直接连串口实时抓包、切换数据集或一键跳转蓝牙拉取。
- **Tab 2 — `📡 设备与日志采集`**：所有硬件入口收口于此——包含 `PF550-Sync` v2 无线蓝牙工作台（自动 `TIME` 校时、Flash 水位与 DEV/PROD 识别、`SYS` 实时电台/电量快照、`FLUSH` 立即落盘、`CFG` 休眠/夜间灯效及「上行信号设置 / 下行信号设置」持久化、`SCAN` 通配符实扫选型、`WAKE`/`LED`/`SIM`(仅DEV)/`REBOOT`/`BOOT UF2`、增量新场次记忆、缺包区间精准补传、RPE 体感备注、逐桨 CSV、A 区事件过滤、二次确认 `CLEAR` 及全局 8 秒倒计时横幅）、USB 串口交互终端（`pf curve on/off`、`pf sim`、`pf stat`、`pf cfg`、`pf log events`）、BLE PF-R550 / PM5 旁路直连与统一本地文件导入。
- **Tab 3 — `🏆 AI 复盘教练`**：共享同一会话库，包含**常规 / 严肃双版本 Tab 切换**、单场深度复盘、多场历史趋势、内置「📖 AI 复盘操作说明」（Google Drive 归档路径与反传指引）与网页直调 Gemini API（支持一次生成双版本）；在左侧训练记录库**双击任意划船记录**即可直接跳转到 `🔬 力曲线实验室` 查看该场完整逐桨力曲线。

---

## 6. 日志查看与数据导出

### 6.1 方式一：无线蓝牙免拔插拉取（`PF550-Sync`，推荐日常使用）

板子通电处于**非运动态**时会自动开启低频蓝牙同步通道 **`PF550-Sync`**（独立第 4 路 MAC，服务 UUID `7bc45900-23e8-4a1c-9f20-50463535305a`，运动时自动关闭、零射频干扰）：

- **3 种自动进入条件**：
  1. **模式 1（无表头待机）**：开机静默扫描满 **15 秒**后若物理表头仍未连接（且不在建连、非 10s 宽限、非 `WAIT_OFF` 熄屏检测期），自动开启同步广播（前 15 秒保留纯净射频窗口优先秒连真划船机）；
  2. **模式 2（课后 30s）**：收到任意一端课程结束信号（`GLOBAL STOP`）且停桨满 **30 秒**、无新 `START` 帧；
  3. **模式 3（久歇 60s）**：未收到结束信号但距上次拉桨或 `START` 帧已满 **60 秒**（*此模式不强行落盘 RAM，不切分当前课程*）。
- **退出机制与 8 秒倒计时保护**：
  - **未连接同步时**：检测到表头建连 / 新 `START` / 拉桨，**0ms 立即关闭 `PF550-Sync` 广播**；
  - **已连接正在拉日志时**：触发上述退出条件不会粗暴中断，而是进入 **8 秒退出倒计时**，PC 端弹出提示 **「日志传输连接即将在 Xs 内断开」** 并提供二选一：**`[立即断开]`** 或 **`[保持连接]`**（保持连接带发包节流与表头握手静默避让，最长安全上限 120s / 60s 无交互自动退出，且**绝不中断船道/ErgData/FTMS/ANT+ 业务连接**）。

**无线拉取命令（无需拔插板子）**：
```powershell
# 自动扫描 PF550-Sync v2，自动校时 + 二进制极速拉取全部场次（支持缺包区间补传）并刷新看板
.\tools\dev.ps1 pull -Ble

# 查看无线系统快照 / 立即刷盘 / 免按键进 UF2 刷机模式（直接调用 pull_board.py）
.\tools\.venv\Scripts\python.exe tools/pull_board.py --ble --sys --flush
.\tools\.venv\Scripts\python.exe tools/pull_board.py --ble --boot-uf2

# 同时拉取最近 50 条 A 区事件日志用于排错
.\tools\dev.ps1 pull -Ble -Events 50

# 拉取过程中若触发重新划桨，自动保持连接直至传完即优雅断开
.\tools\dev.ps1 pull -Ble -AutoHold

# 也可在 PF550_Z Studio 的「📡 设备与日志采集」Tab 中完成可视化无线拉取与全局 8s 倒计时操作
.\tools\dev.ps1 studio
```

**手机端近距离无线拉取（GitHub Pages 极简拉取器，解决 PC >10m 扫不到信号的问题）**：
- `nice!nano v2` 室内隔墙/水箱遮挡有效距离约 8–12m；当 PC 距划船机超过 10m 搜不到 `PF550-Sync` 时，直接用手机打开线上 HTTPS 页面 `https://linhaoran.github.io/PF550_Z/`（即 [tools/pf550_sync.html](tools/pf550_sync.html)，由 [.github/workflows/pages.yml](.github/workflows/pages.yml) 发布）：
  1. **Android 手机**用 **Chrome / Edge**（建议「添加到主屏幕」；iPhone 用 **Bluefy**）走到划船机旁 1–3 米内；
  2. 点击 **「🔌 连接 PF550-Sync」** 后可查看板载 Flash 水位与 DEV/PROD 板识别，直接点 **「⚡ 一键同步新场次」**（自动跳过已上传/已下载的旧记录；未配 Drive 时可点「⬇ 拉取全部」或单场拉取，拉完可填写 **RPE 体感与备注**、即时翻看单桨力曲线、导出逐桨 CSV 或分享文件）；
  3. **上传到 Google Drive（二选一）**：
     - **一键直传（最省事）**：提前在页面右上角「☁️ 云端配置」填入独立只写上传桥（[tools/gas_log_upload.gs](tools/gas_log_upload.gs)）的 URL 与 `UPLOAD_TOKEN`，点击「⚡ 拉取并直传 N 场新记录」或 **「☁️ 一键直传 Google Drive」** 即可直接写入 `中转/划船机/`；
     - **手动保存**：点 **「💾 下载 JSON」** 或 **「📤 分享 JSON」**，将 `pf550_ble_*.json` 保存到 Google Drive `中转/划船机/`（或直接打开私人教练页点「📤 上传日志/报告」）。
  4. **上行 / 下行信号设置与硬件防误配兜底**：
     - **上行信号设置（对接划船机表头）**：支持「通配符匹配」（默认 `PF-R550*`，`*` 匹配任意字符、`?` 匹配单个字符）与「指定名称（精确匹配）」。通配符模式下可点 **`🔍 搜索`**（`SCAN <pattern>`）让开发板实扫 4 秒并列出附近表头，确认所选型号后自动切回「指定名称」精准绑定；板子始终自动排除自身对外名称，不会发生自连。
     - **下行信号设置（对接 APP 与运动手表）**：四路均提供独立开关（关闭即停用该路广播/通道并置灰输入框；`PF550-Sync` 运维通道始终保留）：
       - 船道 APP 范式（POWERFUN）：1–15 个 ASCII 字符（默认 `PF-R550-0200012`）；
       - ErgData 范式（C2 PM5）：1–24 个 ASCII 字符（允许空格，默认 `PM5 430550012 Row`）；
       - FTMS 范式（Zwift / MyWhoosh）：1–15 个 ASCII 字符（默认 `PF550-FTMS-Row`）；
       - ANT+ 范式（运动手表）：1–65535 纯数字设备号（默认 `55000`，手表显示 `FE-C 55000`）。
     - **硬件触点 RESET（非刷机模式，不丢训练记录）**：**通电运行中直接用镊子短接** nice!nano v2 左侧边缘相邻的 **`GND` 与 `017` (`P0.17`)** 焊盘约 **1 秒**（或上电/按 `RST` 复位时短接），板载蓝灯快闪 5 下并自动重启，即清空错误参数并恢复出厂默认配置（保留 B 区全部历史划船日志）。此外，固件利用空闲的 `GPREGRET2` 寄存器提供**启动保护**：15 秒内连续异常重启 3 次将自动回滚至默认配置。
  5. 如需清理板载旧数据，可在页面底部的 **「🗑️ 板载存储清理」** 中选择目标（`events` / `coach` / `all`）经二次确认安全擦除（划船中固件会自动拒绝擦除）。

### 6.2 方式二：USB 串口一键拉取（`COACH` 版）

日常划完若干场后，也可将 `COACH` 板插上 PC USB 执行：

```powershell
# 查看 128 KB Flash 实际占用率，并拉取板子上所有历史场次
.\tools\dev.ps1 pull

# 仅拉取指定场次（例如 #3）
.\tools\dev.ps1 pull -SessionId 3
```

脚本会自动完成：
1. 打印 `COACH-128K` 占用情况（如 `1 sessions, 7/32 pages = 21%`），便于评估空间余量；
2. 逐场导出原始曲线 JSON 至 `logs/pulled/pf550_board_Bxxx_Sxxx_<训练时间|_unchecked|notime>.json`（BLE 拉取为 `pf550_ble_Bxxx_Sxxx_<训练时间|_unchecked|notime>.json`）。**三级校时优先级**：① **BLE 时间信标（`PFCL` 广播帧）/ 船道 App `0x23 0x00` 校时帧 / `PF550-Sync TIME` 指令**（P1 最高可信并锁定；其中 `PFCL` 信标通过 `0xFF` Manufacturer Data / Company ID `0xFFFF` / 11B 载荷 `"PFCL" + uint32 LE UTC epoch + int8 tz_qhr + CRC-16/CCITT-FALSE` 实现免连接单向授时，固件侧支持 `ADV_NONCONN_IND` 被动接收并按 60s 限频调用 `flight_log_set_clock()`；船道 `0x23` 与划船机 `FEC2` 下发的是 CST `UTC+8` 本地伪 epoch，固件端自动减去 `28800s` 还原为标准 UTC 后再配合 `tz_qhr=+32` 存储，`PF550-Sync TIME` 与 `PFCL` 则直接传入标准 UTC）→ ② **物理表头 `FEC2` 时间戳与船道完赛回显 `0x23 0x0B`**（P2 次级时钟，内部标记为 `FL_TZ_ROWER=-126`，同样先减去 `28800s`，且须 `>=` 历史最晚可信水位线且不超前 1 年；**不推进可信水位线**，且同次开机内一旦收到 P1 准确校时，进行中的场次与已落盘的 `FL_TZ_ROWER` / `FL_TZ_UNCHECKED` 场次都会按 `(be - rbe)` 差值自动回溯纠偏，防止主机 RTC 漂移污染记录；若重启后仍未收到 P1 则按 `UTC+8` 兜底展示）→ ③ **异常/归零兜底**（表头时间倒流或跳变时保留表头时间并标 `tz_qhr=-127` / 文件名后缀 **`_unchecked`**，归零时后缀 **`notime`**；反复拉取自动覆盖同名文件而不产生重复副本）。分析器 [rowing_analyzer.py](file:///c:/Users/linha/Codex/PF550_Z/tools/rowing_analyzer.py)、移动端 [pf550_sync.html](file:///c:/Users/linha/Codex/PF550_Z/tools/pf550_sync.html)、PC Studio [device_sync.js](file:///c:/Users/linha/Codex/PF550_Z/tools/studio/device_sync.js) 与 GAS [gas_wellness_sync.gs](file:///c:/Users/linha/Codex/PF550_Z/tools/gas_wellness_sync.gs) 均内置旧版 `+8h` 双偏移自动纠偏兜底（当表头时间晚于当前/导出时间 `>5m` 且回退时区偏移后合理时自动还原）；Web 教练（GAS + PC Studio）与 `reports_index.json` 统一按**真实训练时间降序**排列，不再受 Drive 文件上传时间或 `session_id` 字符串顺序影响；
3. 自动运行 [rowing_analyzer.py](file:///c:/Users/linha/Codex/PF550_Z/tools/rowing_analyzer.py) 生成完整定量复盘报告至 `tools/coach_reports/`、刷新看板索引，并自动顺手生成 ~6–11 KB 的精简 AI 摘要包 `logs/ai_brief_<SESSION_ID>.json`（保留完整日志与曲线数据供实验室与后续深度分析）。

> **清理板载存储**：确认数据已拉取归档后，如需释放 Flash，可在串口执行 `pf log clear coach`（或无线执行 `.\tools\dev.ps1 pull -Ble -ClearTarget coach`）。即使不手动清理，128 KB 环形仓满后也会自动按页循环覆盖最老的场次。

### 6.3 方式三：PC 在线抓包导出（`PF550_Z Studio`）

在 `.\tools\dev.ps1 studio` 的 **「🔬 力曲线实验室」** 或 **「📡 设备与日志采集」** 训练结束后：
- 点击 **`💾 导出 JSON`**（全量曲线与遥测，AI 复盘核心输入）和 **`📊 导出 CSV`**；
- 在「📡 设备与日志采集」串口终端点击 **`⬇ 导出串口 .log`**（含心率、完赛摘要与空口延迟审计）；
- 将导出的原始文件存入 `G:\我的云端硬盘\中转\划船机\` 归档（无线拉取场次仅需放 1 个 `pf550_ble_*.json`，串口录制需放 `pf550_curves_*.json` + 同场 `pf550_serial_*.log`）。

---

## 7. 训练情况 AI 分析与复盘看板

### 7.1 打开 AI 复盘教练 Tab

```powershell
.\tools\dev.ps1 studio  # 默认打开 #lab，点击顶部「🏆 AI 复盘教练」切换
.\tools\dev.ps1 coach   # 直接打开 http://127.0.0.1:8765/pf550_studio.html#coach
```

*(支持离线运行：即使不启本地服务，直接双击 [tools/pf550_studio.html](file:///c:/Users/linha/Codex/PF550_Z/tools/pf550_studio.html) 也会自动加载内置离线包 `reports_bundle.js`。)*

看板核心模块（已升级为**全项耐力 AI 复盘中心**）：
- **项目筛选栏**：顶部支持 **`🌐 全部`** / **`🚣 划船`** / **`🚴 骑行`** / **`🏃 跑步`** / **`🏊 游泳`** / **`🏅 其他`**（步行/徒步/椭圆机/爬楼/力量/HIIT/瑜伽等）/ **`🧭 综合复盘`** 一键筛选与实时场次计数，各项目共享报告库与双版本切换（本地 `PF550_Z Studio` 与私有 Google Drive 云端看板 `gas_coach_ui.html` 均同步支持）；
- **📖 内置操作流程说明卡**：可随时展开/收起，列出划船拉取、骑行/跑步/游泳 API 或 `.fit` 自动提取以及跨项综合复盘操作流程；
- **AI 教练总评卡（双版本 Tab 切换）**：内置 **`💬 常规教练版`** 与 **`🔥 严肃教练版`** 切换标签，一键对比建设性常规点评与高标准竞技考核点评；四维分项条随项目自动切换（划船：抓水/连贯/配速/效率；骑行：配功稳态 VI/有氧效率 EF/踏频控制/分段节奏；跑步：配速策略/Pa:Hr 脱钩/步频跑姿/心率纪律；游泳：SWOLF 效率/配速衰减/划水稳定/游休密度；综合复盘：负荷平衡/恢复质量/强度分布/多项目节律）；
- **全程时序趋势图 & 分段节奏表**：划船展示逐桨功率/心率/桨频/凹陷与 500m 分段；骑行展示功率/心率/踏频/海拔与分段 NP/VI/EF；跑步展示配速/心率/步频/海拔与每公里配速/GCT；游泳展示分趟配速/SWOLF/划数/心率；综合复盘展示周期 `CTL/ATL/HRV/日负荷` 与跨项目训练量结构；
- **专项深度诊断卡**：划船专属保留「典范桨 vs 问题桨叠图 + `🔬 在实验室精查` + 凹陷直方图 + PF550_Z 硬件健康审计」；骑行/跑步/游泳/综合复盘自动展示「心率/功率区间分布、泳姿与游休密度、跨项极化与生理疲劳预警」；
- **多场历史趋势视图**：点击顶部 `📈 历史趋势对比`，按当前项目筛选追踪长期进步曲线。

### 7.2 六位 AI 教练 Skill 与调用方式（五项专项 + 跨项总教练）

项目内置 **6 个独立 AGY Skill**（全员支持 `standard` 常规版 + `strict` 严肃版双视角，并自动融合 Intervals.icu + Garmin 恢复上下文）：

| 教练 | Skill 路径 | 数据来源与核心量化指标 | 对话触发示例 |
| :--- | :--- | :--- | :--- |
| 🚣 **划船教练** | [rowing-coach-analysis](file:///c:/Users/linha/Codex/PF550_Z/.agents/skills/rowing-coach-analysis/SKILL.md) | `PF550-Sync` / 串口 JSON+log（`rowing_analyzer.py`）：力曲线、抓水、光滑率、凹陷聚类、500m 分段与固件健康 | 「分析最新的划船日志」 |
| 🚴 **骑行教练** | [cycling-coach-analysis](file:///c:/Users/linha/Codex/PF550_Z/.agents/skills/cycling-coach-analysis/SKILL.md) | Intervals.icu + Garmin API 或 `.fit`（`multisport_analyzer.py`）：均功/NP、VI、IF/TSS、EF、`Pw:Hr` 脱钩、踏频/空踩与区间分布 | 「分析我最新的骑行」 |
| 🏃 **跑步教练** | [running-coach-analysis](file:///c:/Users/linha/Codex/PF550_Z/.agents/skills/running-coach-analysis/SKILL.md) | Intervals.icu + Garmin API 或 `.fit`：配速/GAP、`Pa:Hr` 脱钩、步频/步幅、GCT/VO 跑姿动力学、正负配速策略 | 「分析我最新的跑步」 |
| 🏊 **游泳教练** | [swimming-coach-analysis](file:///c:/Users/linha/Codex/PF550_Z/.agents/skills/swimming-coach-analysis/SKILL.md) | Intervals.icu + Garmin API（分趟 `lengthDTOs`）或 `.fit`：`/100m` 配速、SWOLF 与漂移、每划走距 DPS、泳姿与游休密度 | 「分析我最新的游泳」 |
| 🏅 **其他运动教练** | [other-sport-coach-analysis](file:///c:/Users/linha/Codex/PF550_Z/.agents/skills/other-sport-coach-analysis/SKILL.md) | Intervals.icu + Garmin API 或 `.fit`：自动归类步行/徒步/椭圆机/爬楼/力量/HIIT/瑜伽，分析心率区间、Z1–Z2 占比、心率漂移、燃脂速率与主项防冲突 | 「分析我最新的步行/椭圆机」 |
| 🧭 **综合总教练** | [endurance-overall-coach](file:///c:/Users/linha/Codex/PF550_Z/.agents/skills/endurance-overall-coach/SKILL.md) | 融合 `wellness_context` / `wellness_history` / `wellness_baseline` 与全部单项报告：`CTL/ATL/TSB`、80/20 极化、HRV/深睡/Body Battery、跨项肌群防伤与下周排课 | 「做一次近 14 天整体耐力复盘」 |

也可通过命令行手动查询与提取确定性量化报告（支持 API 直连或离线 `.fit` 文件，纯标准库零额外依赖）：
```powershell
.\tools\dev.ps1 sport-list [-Sport all|cycling|running|swimming|rowing|other] [-Days 30]
.\tools\dev.ps1 sport-extract -Sport cycling|running|swimming|rowing|other [-Latest | -ActivityId i12345 | -FitFile path\to\file.fit]
.\tools\dev.ps1 sport-overall [-Days 14] [-Copy] [-Pretty]
.\tools\dev.ps1 ai-brief [-Sport all|rowing|cycling|running|swimming|other|overall] [-ReportId <id> | -ReportFile <path>] [-Copy] [-Pretty]
.\tools\dev.ps1 ai-merge [-Sport all|...] [-ReportId <id> | -ReportFile <path>] [-AiFile <path>] [-NoSync]
.\tools\dev.ps1 review-prep [-RawFile <path>] [-LogFile <path>] [-Copy]
.\tools\dev.ps1 review-finish [-ReportId <id> | -ReportFile <path>] [-AiFile <path>] [-NoSync]
.\tools\dev.ps1 agy-queue [-QueueAction list|extract|sync|done] [-QueueFile <name> | -ReportId <id>] [-Copy] [-Reset]
```

> **AGY 本地队列闭环（`agy_queue.py`）**：在 Google Drive 私人教练页面点击 `🤖` 入队的原始划船日志（`raw_log`）、Garmin/Intervals 活动（`kind: "activity"`）或周期综合复盘（`kind: "overall"`）均会写入 `agy_queue.json`；回到 PC 运行 `.\tools\dev.ps1 agy-queue -QueueAction extract`（可选 `-Copy`）即可批量提取确定性报告（划船走 `rowing_analyzer.py`，活动与综合复盘走 `multisport_analyzer.py`）并生成精简包 `logs/ai_brief_<SESSION_ID>.json`。后续执行 `.\tools\dev.ps1 ai-merge` 或 `.\tools\dev.ps1 sync-coach` 时会自动按 `session_id` / `activity_id` / `Bxxx_Sxxx` 将已完成 AI 点评的条目回填为 `"done"`（含 `completed_at`），若 `G:\` 未挂载则静默跳过不报错。

> **AI 精简摘要包（`coach_brief.py`）**：`pull`（USB / BLE）、`rowing_analyzer.py extract` 与 `multisport_analyzer.py extract / extract-overall` 都会在**完整保留原始日志与 `report_<SESSION_ID>.json`** 的前提下，自动在 `logs/ai_brief_<SESSION_ID>.json` 生成约 **6–11 KB**（约省 **94%** 体积）的紧凑摘要包：剔除 `stroke_series` / `raw_pts` / `pm5_pts` / `valleys` / `time_series` 等前端绘图原始数组（`overall` 综合复盘例外保留逐日精简表 `daily_trend`：`date/ctl/atl/tsb/hrv/rhr/sleep_h/bb_hi/load/sports`，最多近 31 天，并输出休息日/多场日/峰值负荷日/最低 HRV 日/短睡日等 `strict_audit` 摘要），自动融合最新 `wellness_context.json`（近 7 天活动 + 当前就绪度）、`wellness_baseline.json`（30/90 天基线）与最近同项目历史（综合复盘则带最近跨项报告摘要），并用确定性 `strict_audit` 预提取停桨范围、连续凹陷串、最差桨及前后半程漂移。**全部 6 个 AI 教练 Skill 均强制仅读取 `logs/ai_brief_<SESSION_ID>.json`**（若恢复数据已更新或需粘贴给 Gemini App，运行 `.\tools\dev.ps1 ai-brief -ReportId <SESSION_ID> -Copy` 一键刷新并复制到剪贴板）。

结果反传看板的两种方式：
1. **方式 A：AGY 本地自动深度分析与回写（推荐主力，零 API 费用）** — 对 Antigravity 下达上述自然语言指令，AGY 会自动提取定量指标、产出 `standard` + `strict` 双版本报告写入 `tools/coach_reports/report_*.json` 并重建 `reports_bundle.js`，**刷新浏览器即可切换查看**。
2. **方式 B：手动反传 JSON 或网页端直调 Gemini API** — 将任意 `report_*.json` 直接**拖入 `PF550_Z Studio` 页面**即可渲染；也可点右上角 **`⚡ 网页直调 Gemini 分析`**（已按运动类型自动切换专属 Prompt 与四维评分项），现场生成双版本报告并导出归档。

### 7.3 接入 Intervals.icu + Garmin 全景体能与恢复基线（本地 + 云端 24/7 自动更新）

将跨项目训练负荷（骑行/跑步/力量/划船）与每日恢复指标接入后，AI 教练可精准区分“全身真疲劳”与“局部肌群/专项技术问题”，并结合日常步数（NEAT）与体重变化给出更科学的减脂与恢复建议。

#### 1. 配置本地密钥（纯标准库零额外依赖，已被 `.gitignore` 忽略）
参考模板 [tools/secrets.example.json](tools/secrets.example.json)，在本地填写 `tools/.secrets.local.json`（永不进 Git、永不打印）：
- **`intervals.api_key`**：填入 Intervals.icu 个人 API Key（`athlete_id` 保持 `"0"` 自动识别）；
- **`garmin.api_key`**：填入 Garmin Connect 国际区（`connect.garmin.com → 设置 → 个人 API 密钥`）生成的官方个人 API 密钥（自动走 `personal.connectapi.garmin.com` 24h JWT 换取；中国区设 `is_cn: true`）。已同时采集白天小睡（`napTimeSeconds` → 独立字段 `nap_h`，不污染夜间主睡眠 `sleep_h` 基线），在恢复条、综合复盘卡片及 AI 精简包（`daily_trend` / `strict_audit`）中透传。

#### 2. 首次多年历史初始化 & 日常本地同步
```powershell
# 首次运行：回溯多年 Intervals.icu + Garmin 全量活动/Body Battery/HRV + 90 天深睡/REM 分期（断点续传）
# 自动产出 logs/wellness_history.json、个人 30/90/365 天基线 logs/wellness_baseline.json 与近 14 天上下文
.\tools\dev.ps1 wellness-init [-Years 5] [-GarminWellnessDays 90]

# 日常刷新最近 14 天双源就绪度（约 10 秒）
.\tools\dev.ps1 wellness [-Days 14]
```

#### 3. Google Apps Script 24/7 云端体能同步 + Google Drive 私人在线 AI 教练（免开电脑 & 仅自己可见）
项目提供完整的私有 Google Drive 云端方案（[tools/gas_wellness_sync.gs](tools/gas_wellness_sync.gs) + [tools/gas_coach_ui.html](tools/gas_coach_ui.html)），所有健康指标与复盘报告完全保存在个人 Google Drive 中、绝不暴露至公开网页（**推荐直接使用第 8 步 `clasp` 命令行原地推送部署，无需网页端手动粘贴**）：
1. 打开 `https://script.google.com` 新建项目（如 `PF550_Z Private Coach`），将 [tools/gas_wellness_sync.gs](tools/gas_wellness_sync.gs) 粘贴到 `Code.gs` 并保存；
2. 点击左侧文件栏 **`+` → HTML**，新建名为 **`CoachUI`** 的文件，将 [tools/gas_coach_ui.html](tools/gas_coach_ui.html) 粘贴保存；
3. 进入「项目设置 → 脚本属性」添加：
   - `INTERVALS_API_KEY`、`INTERVALS_ATHLETE_ID`（`0`）、`GARMIN_API_KEY`、`GARMIN_IS_CN`（`false`）
   - `DRIVE_FOLDER_PATH`（默认 `中转/划船机/wellness`）、`COACH_ROOT_FOLDER`（默认 `中转/划船机`）、`COACH_REPORTS_FOLDER`（默认 `中转/划船机/coach_reports`）
   - `GEMINI_API_KEY`（**可选**，填写后可在私人教练页内单次请求同时生成双版本点评并写回 Drive；默认模型 `gemini-flash-latest`，自动携带 `strict_audit` / `wellness_baseline` / 近 5 场历史精简包，遇 HTTP `503/429` 自动退避重试并降级至 `gemini-flash-lite-latest`，Toast 展示模型名与精确耗时 `elapsed_ms`，Key 永不暴露给前端）
4. 切回编辑器运行一次 `testRunNow` 完成授权测试，再运行一次 `setupDailyTrigger` 安装每天 **07:30 / 21:30** 定时体能同步；
5. 点击右上角 **「部署 → 新建部署 → Web 应用」**：
   - **执行身份**：我（Me）
   - **谁可以访问**：**仅我自己（Only myself）** ← 核心隐私保护，需 Google 账号登录方可打开
   - 复制生成的 Web App URL 收藏到手机/电脑浏览器，即可随时浏览全部 **6 类运动**（划船/骑行/跑步/游泳/其他/综合复盘）的双版本 AI 报告、实时体能/恢复条、力曲线对比与历史趋势；**双击左侧任意划船记录**（采用事件委托，不触发重绘吞噬双击；或点击顶部 `🚣 逐桨明细` / 精选力曲线右上角 `🔍 查看全部逐桨明细`）可进入**逐桨明细视图**，按需通过 `getRawRowingStrokes` 从 Drive 原始 `pf550_*.json` 拉取全部逐桨力曲线（`raw` 存在时省略 `pm5` 体积减半，遇瞬时网络抖动自动重试 1 次），支持分类筛选（全部 / 凹陷≥1% / 中·深凹≥3% / 插值桨 / 精选桨，**动态显示各分类桨数及汇总统计条**：占比、功率均值/区间、配速、桨频、心率、峰力/峰位/峰均比、凹陷均值/最大、RMS 与光滑单峰率）、**画布比例切换（`宽屏` / `ErgData 1.5:1` / `1:1 纵横放大`）**、**纵轴缩放（`0基线全貌` / `放大顶部 50%` / `放大顶部 70%` / `自动聚焦中段`）**、**3 种 Benchmark 理想模板（经典圆拱 / 前驱饱满 / 有氧稳态）与双对齐模式（按峰值 / 按均力等功）**、**主要点位标记（`▲峰力` / `▼凹陷` / `C50抓水` / 异常段高亮 / `理想圆拱 ±5%带` / 平滑参考线 / 红蓝差值带 / 采样点）**、单桨理想贴合度 `fitPct / nRMSE / 峰位差 / 三段偏差`、悬停十字准星读数、快跳（上一桨 / 下一桨 / 最大峰力 / 最大凹陷 / 标杆桨 / `←`/`→` 快捷键）、导出 PNG 与 CSV；报错自动保留 **8 秒红底提示**并收进顶部可点击 **`⚠️ 错误日志`** 弹窗；所有时间字段以带时区 ISO-8601 存储，页面统一**按浏览器本地时区**渲染「今天/昨天/前天/MM-DD HH:mm」；
   - **「周期跨项目训练结构」右上角综合复盘入口**：查看综合复盘（`overall`）报告时，卡片右上角自动显示 **近 7 / 14 / 28 天** 周期选择器、当日状态徽章（`待复盘` / `已入 AGY 队列` / `今日仅量化` / `今日已复盘`）、**`🤖 AGY 入队并复制指令`**（写入 `agy_queue.json` 的 `kind: "overall"` 条目并复制 `endurance-overall-coach` 提示词）与 **`📋 本地命令`**（复制 0-AGY Gemini App 两步命令 `.\tools\dev.ps1 sport-overall -Days <N> -Copy` 与 `ai-merge -Sport overall`）；
   - **「Drive 待分析原始日志」面板**：基于 `raw_logs_meta.json` 增量缓存（`v: 3`，含未来 `+8h` 双偏移防护与 `exportedAt` 兜底）展示短日期时间 + 核心指标，状态与操作全部**图标化**（`🟡` 待分析 / `⏳` AGY 排队 / `✅` 已复盘 / `📊` 仅量化；`⚡` 云端双版 Gemini 复盘 / `🤖` 加入 `agy_queue.json` 并复制指令），悬停可查看完整文件名、训练/上传时间、桨数、RPE 与备注；
   - **「🏃 活动记录 (F255 / Intervals)」面板**：直接复用 `wellness_context.json -> recent_activities`（按 `日期 + 运动类型 + 开始时间±5min` 双源去重），默认剔除划船记录（可勾选「含划船」/「仅未复盘」），展示最近 10 条活动，同样提供图标化状态与 `⚡` / `🤖` 按钮；悬停提示包含运动时长、运动距离、平均功率、心率（均/最高）、训练负荷与热量。云端 `⚡` 一键生成的是汇总级报告（标注 `摘要` 徽章，提示词严禁模型编造不存在的分段数据）；
6. **同步本地 AGY 生成的报告到 Drive（主源与冲突说明）**：本地 `tools/coach_reports/` 为主报告库，云端 Gemini 新生成的报告会直接写入 Drive `coach_reports/`；在本地完成复盘后执行一行命令即可镜像同步至 Drive 并自动对账 `agy_queue.json`（若本地重命名或删除了旧报告，需手动清理云盘中对应的陈旧副本）：
   ```powershell
   .\tools\dev.ps1 sync-coach
   ```
7. **（可选）为 GitHub Pages 蓝牙拉取器开通“一键直传 Google Drive”**：
   - 如希望手机蓝牙拉完后免手动保存、一键落盘到 Drive，可另建一个独立极简 GAS 项目，粘贴 [tools/gas_log_upload.gs](tools/gas_log_upload.gs)，在脚本属性设置 `UPLOAD_TOKEN`（至少 12 位强口令），部署为 `Execute as: Me / Who has access: Anyone`，并将该 URL + 口令填入 `https://linhaoran.github.io/PF550_Z/` 右上角「☁️ 云端配置」。该桥接脚本**严格只写不读（Write-Only）**，仅校验口令并接收 `pf550_*.json/csv/log`，永不读取或返回任何个人报告。
8. **通过 `clasp` 命令行一键推送与原地部署（推荐，免手动粘贴网页端）**：
   - 已集成 `@google/clasp` 到 `.\tools\dev.ps1 gas`，所有绑定 ID 与本地暂存均位于 `.gitignore` 忽略的 `tools/.clasp/`，不会污染 Git 仓库，且不会修改原有 `tools/gas_*.gs` 源码路径。
   - **首次一次性配置**：
     1. 打开 `https://script.google.com/home/usersettings` 开启 **Google Apps Script API**；
     2. 登录授权：`.\tools\dev.ps1 gas -GasAction login`；
     3. 绑定现有项目（`ScriptId` 可在 GAS 编辑器「项目设置」中复制；省略 `-DeploymentId` 会自动列出现有部署 ID 供原地更新）：
        ```powershell
        .\tools\dev.ps1 gas -GasAction bind -GasTarget coach -ScriptId <COACH_SCRIPT_ID> [-DeploymentId <DEPLOYMENT_ID>]
        .\tools\dev.ps1 gas -GasAction bind -GasTarget upload -ScriptId <UPLOAD_SCRIPT_ID> [-DeploymentId <DEPLOYMENT_ID>]
        ```
   - **日常更新（自动保持 Web App URL 不变）**：
     ```powershell
     .\tools\dev.ps1 gas -GasAction status                          # 查看 clasp 版本、登录态与绑定状态
     .\tools\dev.ps1 gas -GasAction push -GasTarget coach           # 仅推送代码到云端编辑器
     .\tools\dev.ps1 gas -GasAction deploy -GasTarget coach         # 推送并原地更新部署 (-Message "说明")
     .\tools\dev.ps1 gas -GasAction deploy -GasTarget upload        # 推送并原地更新只写上传桥
     .\tools\dev.ps1 gas -GasAction deployments -GasTarget coach    # 查看云端部署 ID 列表
     .\tools\dev.ps1 gas -GasAction open -GasTarget coach           # 浏览器打开对应 GAS 编辑器
     ```

### 7.4 关键生物力学指标怎么看？

| 指标 | 健康参考 | 偏离时代表什么 |
| :--- | :--- | :--- |
| **抓水至 50% 峰值行程** | `< 10%`（且空拉滑桨 = `0`） | 数值偏大说明起桨初期拖底/没挂住水 |
| **峰值位置** | `32% ~ 45%` | 偏早为积极蹬腿型；偏晚（`> 55%`）说明前半程发力不足、后半程拉手代偿 |
| **峰均比 (`Peak/Avg`)** | `1.4 ~ 1.8` | 越接近 `1.45` 说明顶部发力越饱满持久；过高（`> 2.1`）说明发力过尖、后半段掉力快 |
| **凹陷位置直方图** | 尽量光滑单峰（凹陷 `< 1%`） | 若集中在 **`30%–50%`**，通常是「蹬腿末段 → 开背/拉手」衔接瞬间张力中断；建议对比典范桨体会直臂悬吊过渡 |
| **功率心率效率 (`W/bpm`)** | 随有氧提升逐步走高 | 同配速下后半段大幅下降表示明显心率漂移或前半程冲太快 |

---

## 8. 附录：高频命令一页速查

```powershell
# --- 编译与刷机 ---
.\tools\dev.ps1 board                              # 查双板登记与当前连接板卡
.\tools\dev.ps1 build -LogProfile coach            # 编 COACH 训练黑匣子版 (默认)
.\tools\dev.ps1 build -LogProfile debug            # 编 DEBUG 深度调试版 (按需排错)
.\tools\dev.ps1 flash                              # 刷入蓝板 (dev 槽位，默认 COACH)
.\tools\dev.ps1 flash -Target prod                 # 刷最新稳定归档版到 PROD 日常用板
.\tools\dev.ps1 flash -Target prod -Version v3.4.2 # PROD 板指定版本升级或回滚
.\tools\dev.ps1 release -LogProfile coach          # (main分支) 测试+编译+归档+打Tag
.\tools\dev.ps1 releases                           # 列出所有可回滚稳定版

# --- 调试与验证 ---
.\tools\dev.ps1 monitor                            # 打开串口日志与 pf550> 交互终端
.\tools\dev.ps1 studio                             # 打开统一 PF550_Z Studio（默认 #lab，含采集与复盘）
.\tools\dev.ps1 doctor [-Strict]                   # 只读全链路体检（不打印任何密钥明文，-Strict 遇 WARN 非零退出）
.\tools\dev.ps1 test-unit                          # 运行 65 项离线单元测试
.\tools\dev.ps1 test-ble -Seconds 8 [-BleTarget all|pf550|pm5|ftms|sync]
                                                   # 运行 Windows 三路业务 / PF550-Sync 第 4 路 BLE 自动化验证

# --- 离线拉取与全项耐力 AI 训练复盘 ---
.\tools\dev.ps1 pull -Ble                          # 免拔插无线拉取 PF550-Sync 日志并更新看板
.\tools\dev.ps1 pull -Ble -Events 50               # 无线拉取场次 + A 区事件日志
.\tools\dev.ps1 pull -Ble -Sys -Cfg -ScanPattern "PF-R550*" -NoPull
                                                   # 免拉取日志，仅通过 BLE 查看状态/配置或实扫附近表头
.\tools\dev.ps1 pull                               # USB 串口从 COACH 板拉取离线场次并更新看板
.\tools\dev.ps1 wellness-init [-Years 5] [-Summary]  # 首次多年历史回溯（-Summary 离线查看基线表）
.\tools\dev.ps1 wellness [-Days 14] [-Status]      # 同步最近 14 天 Intervals.icu & Garmin（-Status 离线查看）
.\tools\dev.ps1 sport-list [-Sport all|cycling|running|swimming|other] [-Days 30]
                                                   # 查看近期骑行/跑步/游泳/划船/其他运动活动列表
.\tools\dev.ps1 sport-extract -Sport cycling|running|swimming|rowing|other [-Latest | -ActivityId i123 | -FitFile x.fit]
                                                   # 提取骑行/跑步/游泳/划船流兜底/其他运动确定性量化报告到看板
.\tools\dev.ps1 sport-sync [-Sport all|cycling|running|swimming|other] [-Days 14] [-Force]
                                                   # 幂等批量补提取近期非划船跨项运动报告与精简包并镜像 Drive
.\tools\dev.ps1 sport-overall [-Days 14] [-Copy]    # 生成跨项综合耐力与恢复周期复盘报告（-Copy 直接复制 ai_brief 到剪贴板）
.\tools\dev.ps1 ai-brief [-Sport all|rowing|cycling|running|swimming|other|overall] [-Copy]
                                                   # 生成 ~5–8 KB AI 专用精简摘要包 (logs/ai_brief_*.json)
.\tools\dev.ps1 ai-merge [-ReportId <id>]          # 从剪贴板读取 AI 双版本 JSON（兼容 BOM/代码块）合并并同步 Drive
.\tools\dev.ps1 review-prep [-RawFile <path>]      # 划船复盘一键前置：同步 Drive 最新 wellness + 自动推导 ID 提取报告与 ai_brief
.\tools\dev.ps1 review-finish -ReportId <id> -AiFile <path>
                                                   # 划船复盘一键收尾：合并双版本 AI JSON + 重建索引 + 同步 Drive 与队列对账
.\tools\dev.ps1 agy-queue [-QueueAction list|extract|sync|done]
                                                   # 查看/提取/自动回填 Google Drive agy_queue.json 本地复盘队列
.\tools\dev.ps1 coach                              # 直接打开 PC 本地 PF550_Z Studio 复盘看板 (:8765/#coach)
.\tools\dev.ps1 sync-coach                         # 重建索引并将本地 coach_reports/ 同步到 Google Drive 私人教练目录
.\tools\dev.ps1 sync-raw [-OutDir <src>] [-Force]  # 幂等批量补提取原始划船日志 -> coach_reports/ & ai_brief_*.json
.\tools\dev.ps1 daily-sync [-Days 14] [-NoSync]    # 一键 4 阶段日常汇总：体能 -> 划船补提 -> 跨项补提 -> 镜像与队列对账
.\tools\dev.ps1 gas -GasAction status              # 查看 clasp 版本、登录态与 GAS 项目绑定状态
.\tools\dev.ps1 gas -GasAction deploy -GasTarget coach  # 一键推送并原地更新私人教练 GAS 部署（保持 URL 不变）
```
> **小技巧**：PC 端 `PF550_Z Studio` 的「🔬 力曲线实验室」支持键盘快捷键（`↑/↓/←/→/j/k` 切桨、`Home/End` 首尾、`P` 钉住参考桨）、一键快跳（峰值最高 / 最深凹陷 / 最贴理想）与主图 PNG 导出；「🏆 AI 复盘教练」支持 `↑/↓/j/k` 切换报告、`1`/`2` 秒切常规/严肃双版、未复盘筛选与历史趋势汇总 CSV 导出；私有在线教练页 `gas_coach_ui.html` 同步支持搜索、未复盘筛选、键盘快捷键与双版本 Markdown 导出。
