# PF550_Z 操作手册（刷机 · 版本 · 连接 · 调试 · 日志 · 训练分析）

> 适用硬件：单颗 nRF52840（`nice!nano v2`，Bootloader `0.11.0 + S340 6.1.1`，App 基址 `0x00031000`）  
> 适用固件：PF550_Z V3.4.2+（支持 `DEBUG` / `COACH v2` 双日志 Profile、无线 `PF550-Sync` 与双版本 AI 复盘系统）  
> 线上 Web 工作台（GitHub Pages HTTPS，手机蓝牙无线拉取 / 力曲线实验室）：https://linhaoran.github.io/PF550_Z/#device  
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
| **DEV 开发板**（新板） | `0B7464E802311687` | **`DEBUG`**（[log_debug.conf](file:///c:/Users/linha/Codex/PF550_Z/boards/log_debug.conf)） | `dev` 分支实验、蓝牙排错、5s 运行快照（80KB）+ 故障保险箱（48KB）、实时串口抓包 |
| **PROD 日常用板**（旧板） | 首次插上执行 `board -Register prod` 登记 | **`COACH`**（[log_coach.conf](file:///c:/Users/linha/Codex/PF550_Z/boards/log_coach.conf)） | 划船机日常脱离 PC 使用；128 KB 逐桨训练黑匣子（COACH v2：每桨 64B = 24B 遥测 + 二阶 4-bit DPCM2 压缩力曲线，每桨最高 78 原始点 / 兼容旧版 v1 40 点），保留 A 区 28 KB 精简事件 |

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
# 编译 COACH 训练黑匣子版（推荐日常主力板使用，128 KB 逐桨力曲线黑匣子）
.\tools\dev.ps1 build -LogProfile coach

# 编译 DEBUG 调试排错版（推荐 DEV 测试板使用，80 KB 5s 快照 + 48 KB 故障箱）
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
| `pf led <0..10\|auto>` | 强制预览指定灯效，或恢复自动状态机 |
| `pf dump on\|off` | 开关原始 `0x2AD1` 十六进制报文打印 |

### 5.3 常见异常速查与定位思路

| 现象 | 第一步检查命令 | 常见原因与处理 |
| :--- | :--- | :--- |
| **连不上划船机或中途断连** | `pf log events` | 看 `ROWER DISC reason=0x..`：<br>• `0x08`：射频超时（信号遮挡/干扰，拉近板子与表头距离）<br>• `0x16`：本端主动断开（正常休眠或重置）<br>• `0x22` / `0x3e`：建连握手超时（表头刚唤醒或射频弱，自动重连即可）<br>• `disc_timeout_15s`：GATT 服务发现超时 |
| **板子意外重启** | `pf log events` | 看 `BOOT #N ... rst=0x... [FAULT:MCU_RESET]`，确认是否看门狗（10s WDT）或供电瞬间跌落 |
| **怀疑 ErgData 力曲线异常/锯齿** | `.\tools\dev.ps1 lab` | 连上串口自动开启 `pf curve on` 实测，核对：<br>• `gap` 与 `interp`：是否蓝牙丢片触发了线性插值<br>• `pm5MaxDiff`：转换误差应为 `0`<br>• 打开页面顶部「放大镜」切 `ErgData 手机比例 (1.5:1)` + `中上段放大`，区分真实生理双峰与传输问题 |
| **ErgData 完赛未保存或卡住** | `pf stat` / `pf log events` | 确认完赛时出现 `GLOBAL STOP` 与 `PM5 SUMMARY SENT`；若未同步，检查 ErgData 是否订阅 `0x0080` Mux |
| **三路蓝牙/ANT+ 自动化回归验证** | `.\tools\dev.ps1 test-unit`<br>`.\tools\dev.ps1 test-ble` | `test-unit` 跑 27 项离线协议/UF2/分析器/体能同步单测；`test-ble` 在 Windows 上自动扫描校验三路 BLE 服务与并发数据（需板子开启 `pf sim on` 或连接真机） |

### 5.4 统一 Web 工作台：`PF550_Z Studio`（本地 + GitHub Pages 线上 HTTPS 版）

所有 PC 端实时看曲线、无线/有线拉日志与 AI 复盘已整合为单一入口 [tools/pf550_studio.html](tools/pf550_studio.html)，同时支持**本地运行**与 **GitHub Pages 线上 HTTPS 访问**：

- **本地完整版（推荐 PC 复盘，自动加载全部历史报告）**：
  ```powershell
  .\tools\dev.ps1 studio   # 自动启动并打开 http://127.0.0.1:8765/pf550_studio.html#lab（默认落「🔬 力曲线实验室」）
  ```
  *(也兼容 `.\tools\dev.ps1 lab` / `.\tools\dev.ps1 coach`，分别直接打开对应 Tab；不启本地服务直接双击 `tools/pf550_studio.html` 也可离线浏览 `reports_bundle.js`。)*
- **GitHub Pages 线上 HTTPS 版（推荐手机近距离蓝牙抓包，解决 PC >10m 信号衰减）**：
  - 仓库已配置 [.github/workflows/pages.yml](.github/workflows/pages.yml)，每次合并推送至 `main` 后约 30 秒自动发布纯静态前端（仅打包 `index.html` / `pf550_studio.html` 与 `studio/*.js`，**自动排除 `tools/coach_reports/` 个人训练数据与固件源码**，保护隐私）。
  - **在线入口（已强制 HTTPS，原生支持 Web Bluetooth）**：
    - 蓝牙拉取页（推荐手机「添加到主屏幕」）：`https://linhaoran.github.io/PF550_Z/#device`
    - 逐桨力曲线实验室：`https://linhaoran.github.io/PF550_Z/#lab`
  - **手机端浏览器要求**：**Android** 直接使用 Chrome / Edge（首次需授予蓝牙/附近设备权限）；**iPhone (iOS)** 请使用支持 Web Bluetooth 的 **Bluefy – Web BLE Browser** 打开上述链接。

三大功能 Tab 一览：
- **默认 Tab 1 — `🔬 力曲线实验室`**：实时查看每一桨力曲线与视觉放大镜（`ErgData 1.5:1` / `1:1` / 纵轴放大 / 红蓝差值带 / 峰谷标注 / 分片体检表），支持**横轴同步显示采样点序 + 10% 细粒度进度百分比**（鼠标悬停同步显示精确进度 %），并内置**理想基准曲线（Benchmark）对比**（支持「经典圆拱单峰 / 前驱饱满型 / 有氧稳态型」3 种模板、「按峰值 / 按均力等功」双对齐方式、±5% 理想通道带、理想贴合度定量卡片与「相对理想偏差」辅助图）；顶部快捷栏可直接连串口实时抓包、切换数据集或一键跳转蓝牙拉取。
- **Tab 2 — `📡 设备与日志采集`**：所有硬件入口收口于此——包含 `PF550-Sync` 无线蓝牙拉取板载黑匣子（带全局 8 秒倒计时横幅）、USB 串口交互终端（`pf curve on/off`、`pf sim`、`pf stat`、`pf log events`）、BLE PF-R550 / PM5 旁路直连与统一本地文件导入。
- **Tab 3 — `🏆 AI 复盘教练`**：共享同一会话库，包含**常规 / 严肃双版本 Tab 切换**、单场深度复盘、多场历史趋势、内置「📖 AI 复盘操作说明」（Google Drive 归档路径与反传指引）与网页直调 Gemini API（支持一次生成双版本）。

---

## 6. 日志查看与数据导出

### 6.1 方式一：无线蓝牙免拔插拉取（`PF550-Sync`，推荐日常使用）

板子通电处于**非运动态**时会自动开启低频蓝牙同步通道 **`PF550-Sync`**（独立第 4 路 MAC，服务 UUID `7bc45900-23e8-4a1c-9f20-50463535305a`，运动时自动关闭、零射频干扰）：

- **3 种自动进入条件**：
  1. **模式 1（无表头待机）**：物理表头未连接（且不在建连、非 10s 宽限、非 `WAIT_OFF` 熄屏检测期）；
  2. **模式 2（课后 30s）**：收到任意一端课程结束信号（`GLOBAL STOP`）且停桨满 **30 秒**、无新 `START` 帧；
  3. **模式 3（久歇 60s）**：未收到结束信号但距上次拉桨或 `START` 帧已满 **60 秒**（*此模式不强行落盘 RAM，不切分当前课程*）。
- **退出机制与 8 秒倒计时保护**：
  - **未连接同步时**：检测到表头建连 / 新 `START` / 拉桨，**0ms 立即关闭 `PF550-Sync` 广播**；
  - **已连接正在拉日志时**：触发上述退出条件不会粗暴中断，而是进入 **8 秒退出倒计时**，PC 端弹出提示 **「日志传输连接即将在 Xs 内断开」** 并提供二选一：**`[立即断开]`** 或 **`[保持连接]`**（保持连接带发包节流与表头握手静默避让，最长安全上限 120s / 60s 无交互自动退出，且**绝不中断船道/ErgData/FTMS/ANT+ 业务连接**）。

**无线拉取命令（无需拔插板子）**：
```powershell
# 自动扫描 PF550-Sync，二进制极速拉取全部场次（5000m 约 1.5~2.5 秒）并刷新看板
.\tools\dev.ps1 pull -Ble

# 同时拉取最近 50 条 A 区事件日志用于排错
.\tools\dev.ps1 pull -Ble -Events 50

# 拉取过程中若触发重新划桨，自动保持连接直至传完即优雅断开
.\tools\dev.ps1 pull -Ble -AutoHold

# 也可在 PF550_Z Studio 的「📡 设备与日志采集」Tab 中完成可视化无线拉取与全局 8s 倒计时操作
.\tools\dev.ps1 studio
```

**手机端近距离无线拉取（GitHub Pages 线上版，解决 PC >10m 扫不到信号的问题）**：
- `nice!nano v2` 室内隔墙/水箱遮挡有效距离约 8–12m；当 PC 距划船机超过 10m 搜不到 `PF550-Sync` 时，直接用手机打开线上 HTTPS 页面 `https://linhaoran.github.io/PF550_Z/#device`（部署流程见 5.4 节与 [.github/workflows/pages.yml](.github/workflows/pages.yml)）：
  1. **Android 手机**用 **Chrome / Edge**（建议「添加到主屏幕」；iPhone 用 **Bluefy**）走到划船机旁 1–3 米内；
  2. 点击 **「🔌 连接 PF550-Sync」** → **「⬇ 拉取全部场次」** → **「💾 导出原始 JSON 存档」**，得到 `pf550_ble_*.json`；
  3. 直接把该 `.json` 分享保存到手机 **Google Drive App → `中转/划船机/`**，PC 端 `G:\我的云端硬盘\中转\划船机\` 自动同步到位即可分析。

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
2. 逐场导出原始曲线 JSON 至 `logs/pulled/pf550_board_Bxxx_Sxxx_*.json`（或 `pf550_ble_*.json`，均可直接拖入 `PF550_Z Studio` 查看）；
3. 自动运行 [rowing_analyzer.py](file:///c:/Users/linha/Codex/PF550_Z/tools/rowing_analyzer.py) 生成定量复盘报告至 `tools/coach_reports/` 并刷新看板索引。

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

看板核心模块：
- **📖 内置操作流程说明卡**：可随时展开/收起，一键复制 Google Drive 中转目录与标准 AI 分析提示词，清楚列出“放哪些文件到网盘”以及“分析结果如何反传回看板”；
- **AI 教练总评卡（双版本 Tab 切换）**：内置 **`💬 常规教练版`** 与 **`🔥 严肃教练版`** 切换标签，一键对比建设性常规点评与高标准竞技考核点评；包含综合评分环 + 四维分项（抓水 / 连贯 / 配速 / 效率）+ 亮点 / 改进点 / 下次训练处方；
- **全程逐桨趋势图**：单图叠加功率（W）、心率（bpm）、桨频（spm）、凹陷深度（%）与丢片插值标记；
- **分段节奏表**：自动按 500m（或 250m）统计配速、功率、心率、有氧效率（`W/bpm`）、峰值位置与凹陷率；
- **典范桨 vs 问题桨 / 插值桨叠图**：直观对比最光滑的高功典范桨与凹陷最深的问题桨（支持 `理想基准` 叠图、`ErgData 比例` 与 `顶段放大`），并可点击 **`🔬 在实验室精查`** 一键跳到力曲线实验室放大细看；
- **凹陷位置直方图**：定位发力凹陷集中在行程的哪一区间（例如 `30%–50%` 蹬腿→开背衔接点）；
- **多场历史趋势视图**：点击顶部 `📈 多场历史趋势`，追踪长期均功、光滑率、AI 评分与 `W/bpm` 进步曲线；
- **硬件健康审计卡**：一并汇总当场并发链路、`drop=0/0`、丢片插值统计与完赛回归状态。

### 7.2 生成 AI 教练点评与结果反传看板的两种方式

1. **方式 A：AGY 本地自动深度分析与回写（推荐主力，零 API 费用）**
   - 项目已配置专属 Skill：[rowing-coach-analysis](file:///c:/Users/linha/Codex/PF550_Z/.agents/skills/rowing-coach-analysis/SKILL.md)。
   - 将无线拉取的 `pf550_ble_*.json`（或串口录制的 `pf550_curves_*.json` + `pf550_serial_*.log`）放入 `G:\我的云端硬盘\中转\划船机\`（或执行完 `.\tools\dev.ps1 pull -Ble`）后，直接对 Antigravity 说：
     > **「分析最新的划船日志」**
   - AGY 会自动执行 `rowing_analyzer.py` 精确计算全部定量指标、对比历史场次、融合你的 Intervals.icu + Garmin 生理恢复上下文，**同时生成「常规教练版（`standard`）」与「严肃教练版（`strict`）」两版点评**写入 `tools/coach_reports/report_*.json` 并重建 `reports_bundle.js`——**刷新浏览器页面即可直接切换查看双版本报告**。
2. **方式 B：手动反传 JSON 或网页端直调 Gemini API**
   - 若外部会话/工具已生成结构化 `report_*.json`，直接**拖入 `PF550_Z Studio` 页面任意位置**或点「📂 导入报告 JSON」即可立即渲染；
   - 也可在「🏆 AI 复盘教练」点右上角 **`⚡ 网页直调 Gemini 分析`**（支持一次生成双版本），直接对刚蓝牙拉取的场次（或本地原始 JSON）现场生成点评，再点 `💾 导出当前报告` 保存至 `tools/coach_reports/`。

### 7.3 接入 Intervals.icu + Garmin 全景体能与恢复基线（本地 + 云端 24/7 自动更新）

将跨项目训练负荷（骑行/跑步/力量/划船）与每日恢复指标接入后，AI 教练可精准区分“全身真疲劳”与“局部肌群/专项技术问题”，并结合日常步数（NEAT）与体重变化给出更科学的减脂与恢复建议。

#### 1. 配置本地密钥（纯标准库零额外依赖，已被 `.gitignore` 忽略）
参考模板 [tools/secrets.example.json](tools/secrets.example.json)，在本地填写 `tools/.secrets.local.json`（永不进 Git、永不打印）：
- **`intervals.api_key`**：填入 Intervals.icu 个人 API Key（`athlete_id` 保持 `"0"` 自动识别）；
- **`garmin.api_key`**：填入 Garmin Connect 国际区（`connect.garmin.com → 设置 → 个人 API 密钥`）生成的官方个人 API 密钥（自动走 `personal.connectapi.garmin.com` 24h JWT 换取；中国区设 `is_cn: true`）。

#### 2. 首次多年历史初始化 & 日常本地同步
```powershell
# 首次运行：回溯多年 Intervals.icu + Garmin 全量活动/Body Battery/HRV + 90 天深睡/REM 分期（断点续传）
# 自动产出 logs/wellness_history.json、个人 30/90/365 天基线 logs/wellness_baseline.json 与近 14 天上下文
.\tools\dev.ps1 wellness-init [-Years 5] [-GarminWellnessDays 90]

# 日常刷新最近 14 天双源就绪度（约 10 秒）
.\tools\dev.ps1 wellness [-Days 14]
```

#### 3. Google Apps Script 24/7 云端自动更新到 Google Drive（免开电脑）
项目提供开箱即用的云端定时脚本 [tools/gas_wellness_sync.gs](tools/gas_wellness_sync.gs)，与本机脚本输出 100% 同构：
1. 打开 `https://script.google.com` 新建项目，将 `tools/gas_wellness_sync.gs` 全文粘贴到 `Code.gs` 并保存；
2. 进入「项目设置 → 脚本属性」添加：`INTERVALS_API_KEY`、`INTERVALS_ATHLETE_ID`（`0`）、`GARMIN_API_KEY`、`GARMIN_IS_CN`（`false`）、`DRIVE_FOLDER_PATH`（`中转/划船机/wellness`）；
3. 切回编辑器先运行一次 `testRunNow` 完成授权测试，再运行一次 `setupDailyTrigger` 即可自动创建每天 **07:30** 与 **21:30** 定时更新任务；
4. 首次将本机 `logs/wellness_*.json` 拷贝到 `G:\我的云端硬盘\中转\划船机\wellness\` 后，云端脚本会持续增量维护多年历史与长期基线，AGY 每次复盘会自动优先读取最新快照。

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
.\tools\dev.ps1 build -LogProfile coach            # 编 COACH 训练黑匣子版 (PROD主力)
.\tools\dev.ps1 build -LogProfile debug            # 编 DEBUG 深度调试版 (DEV测试)
.\tools\dev.ps1 flash                              # 刷入 DEV 开发板
.\tools\dev.ps1 flash -Target prod                 # 刷最新稳定归档版到 PROD 日常用板
.\tools\dev.ps1 flash -Target prod -Version v3.4.2 # PROD 板指定版本升级或回滚
.\tools\dev.ps1 release -LogProfile coach          # (main分支) 测试+编译+归档+打Tag
.\tools\dev.ps1 releases                           # 列出所有可回滚稳定版

# --- 调试与验证 ---
.\tools\dev.ps1 monitor                            # 打开串口日志与 pf550> 交互终端
.\tools\dev.ps1 studio                             # 打开统一 PF550_Z Studio（默认 #lab，含采集与复盘）
.\tools\dev.ps1 test-unit                          # 运行 27 项离线单元测试
.\tools\dev.ps1 test-ble -Seconds 8                # 运行 Windows 三路 BLE 自动化验证

# --- 离线拉取与 AI 训练复盘 ---
.\tools\dev.ps1 pull -Ble                          # 免拔插无线拉取 PF550-Sync 日志并更新看板
.\tools\dev.ps1 pull -Ble -Events 50               # 无线拉取场次 + A 区事件日志
.\tools\dev.ps1 pull                               # USB 串口从 COACH 板拉取离线场次并更新看板
.\tools\dev.ps1 wellness-init [-Years 5]            # 首次多年历史初始化回溯 (生成长期基线 + 全量档案)
.\tools\dev.ps1 wellness [-Days 14]                # 日常同步最近 14 天 Intervals.icu & Garmin 恢复/负荷
.\tools\dev.ps1 coach                              # 直接打开 PF550_Z Studio AI 复盘教练看板 (:8765/#coach)
```
