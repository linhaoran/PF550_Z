# PF550_Z — 单颗 nRF52840 三路 BLE + ANT+ FE-C 划船机中继（Zephyr / NCS v2.9.3）

本项目基于 **nRF Connect SDK v2.9.3（Zephyr RTOS + Nordic SoftDevice Controller + MPSL + Garmin `sdk-ant` v2.0.0）**，在**单颗 nRF52840（`nice!nano v2`）** 上作为 BLE Central 接入物理 PF-R550 划船机表头，利用 BLE 5.0 多广播实例（Legacy 可连接广播，3 个独立静态随机 MAC）与 MPSL 射频共存，同时对外提供 **3 路 GATT 严格隔离的 BLE 信号 + 1 路 ANT+ FE-C 信号**：

```text
物理 PF-R550 表头 (PF-R550-0200011)
        │  BLE Central (30ms / lat=5 / to=5000ms / 2M PHY / +8dBm / MTU=200 / DLE=204B)
        ▼
  单颗 nRF52840 (PF550_Z V3.0 / Zephyr + MPSL)
   ├── BLE ID 0 (MAC A): PF-R550-0200012   ──► 船道 App (100% 双向透传 + 动态镜像版本 + 晚连 START 重放)
   ├── BLE ID 1 (MAC B): PM5 430550012 Row ──► ErgData App (Concept2 PM5 + 0x0080 Mux + 0x003D 力曲线 + 0.1s 平均配速)
   ├── BLE ID 2 (MAC C): PF550-FTMS-Row    ──► MyWhoosh 等标准 FTMS App (方案 B 纯从属，20B 0x2AD1 flags=0x08FC)
   └── ANT+ FE-C (CH 0): Device #55000     ──► Garmin 手表/码表 (4Hz, 2457MHz, Page 16/22/80/81)
```

### 核心特性（V3.0）
- **三路 BLE GATT 严格隔离**：每路独立静态随机 MAC 与可见服务集，任意组合 1/2/3 路并发连接互不干扰。
- **小米 15 同款高速低功耗 Central 参数**：锁死 `30.00ms` 间隔 + `2M PHY` + `+8dBm` + `MTU=200 / DLE=204B`，划船高速排空表头发送队列（33.3 Hz），空闲自动 `lat=5` 节省表头电量。
- **四路同步启停（FTMS 方案 B）**：表头 / 船道 / ErgData 任一端停机即同步其余各端（2.5s 去重防回环）；FTMS 仅跟随全局启停，本地暂停/结束不影响其他设备。
- **开机静默 + 10s 断连宽限 + 15 分钟真休眠（`WAIT_OFF`）**：无拉桨满 15 分钟自动保存 ErgData 摘要、关停 BLE×3 与 ANT+、**主动断开物理表头**并被动等待表头熄屏（≥20s 无广播），杜绝表头通宵亮屏；下次拉桨/开机自动秒连唤醒。
- **11 态硬件 PWM 柔光蓝灯 + USB-C 交互 Shell (`pf550>`)**：单固件支持真机透传与串口 `pf sim on` 桌面模拟。

---

## 目录结构

| 文件 / 目录 | 作用 |
| --- | --- |
| [prj.conf](file:///c:/Users/linha/Codex/PF550_Z/prj.conf) / [Kconfig](file:///c:/Users/linha/Codex/PF550_Z/Kconfig) | NCS v2.9.3 核心配置（Tri-BLE、ANT+ FE-C `55000`、`2M PHY`、`+8dBm`、`MTU=200/DLE=204B`、`15m` 休眠） |
| [src/app_config.h](file:///c:/Users/linha/Codex/PF550_Z/src/app_config.h) | PF-R550 / Concept2 PM5 / 标准 FTMS 全部 UUID 与协议常量 |
| [src/dual_adv.c](file:///c:/Users/linha/Codex/PF550_Z/src/dual_adv.c) | 3 路静态随机 MAC 身份、3 路 Legacy 广播实例及连接/断线自动重广播 |
| [src/rower_central.c](file:///c:/Users/linha/Codex/PF550_Z/src/rower_central.c) | BLE Central 扫描连接真机、小米 15 同款参数协商、DIS/电量镜像、`WAIT_OFF` 真休眠状态机 |
| [src/pf550_service.c](file:///c:/Users/linha/Codex/PF550_Z/src/pf550_service.c) | PF-R550 全透传服务端（`1826`、`7bc4fec0`、`FD00`、`180F`、`180A`） |
| [src/pm5_service.c](file:///c:/Users/linha/Codex/PF550_Z/src/pm5_service.c) | Concept2 PM5 服务端（`0x0000/0010/0020/0030`）、CSAFE、力曲线、`0x0080` Mux 与 8 步完训摘要 |
| [src/ftms_service.c](file:///c:/Users/linha/Codex/PF550_Z/src/ftms_service.c) | 标准蓝牙 SIG FTMS 划船机（`2ACC/2AD1/2AD3/2AD9/2ADA`），方案 B 纯从属 |
| [src/ant_fec.c](file:///c:/Users/linha/Codex/PF550_Z/src/ant_fec.c) | ANT+ FE-C 划船机（`dev=55000`, 4Hz） |
| [src/status_led.c](file:///c:/Users/linha/Codex/PF550_Z/src/status_led.c) | 11 态高区分度硬件 PWM 柔光状态蓝灯 |
| [src/main.c](file:///c:/Users/linha/Codex/PF550_Z/src/main.c) | 主分发循环（`row_frame_q` + `aux_frame_q`）、四路同步 STOP、15m 休眠生命周期、USB Shell (`pf`) |
| `boards/nice_nano_v2.*` | `nice!nano v2` 板级定义与分区覆盖（保留 Adafruit UF2 + S340 6.1.1，App 基址 `0x00031000`） |
| [tools/](file:///c:/Users/linha/Codex/PF550_Z/tools/README.md) | 统一开发/烧录/日志/自动化测试脚本 `dev.ps1`、`serial_monitor.py`、`ble_verify.py`、`test_protocols.py`、`pf550_studio.html`（+ `studio/*.js`）、`pull_board.py`、`rowing_analyzer.py` |
| [USER_MANUAL.md](file:///c:/Users/linha/Codex/PF550_Z/USER_MANUAL.md) | **完整操作手册**（刷机、双板/双 Profile 切换、设备连接、故障排查、日志导出与 AI 训练分析） |
| [AGENTS.md](file:///c:/Users/linha/Codex/PF550_Z/AGENTS.md) | Agent 协作与文档同步规范（要求需求/操作变更同步更新 `USER_MANUAL.md`） |
| [TEST_PLAN.md](file:///c:/Users/linha/Codex/PF550_Z/TEST_PLAN.md) | 完整硬件与桌面分阶段测试手册 |
| [HANDOFF.md](file:///c:/Users/linha/Codex/PF550_Z/HANDOFF.md) | 项目交接与版本演进记录 |

---

## 快速编译、烧录与双板版本管理

所有构建、校验、双板识别/防误刷、发布归档、串口日志和自动化测试均已封装至 [tools/dev.ps1](file:///c:/Users/linha/Codex/PF550_Z/tools/dev.ps1)（支持 Windows + `nice!nano v2` UF2 Bootloader `0.11.0` + `S340 6.1.1`）：

- **分支与双板约定**（台账见 [boards/boards.json](file:///c:/Users/linha/Codex/PF550_Z/boards/boards.json)）：
  - **`main` 分支 + `vX.Y.Z` 标签** → 归档至 `releases/vX.Y.Z/` → 专供 **PROD 日常用板（旧板）**；
  - **`dev` 分支** → 日常开发/实验编译 → 专供 **DEV 开发板（新板 `0B7464E802311687`）**；
  - 两块板使用完全一致的蓝牙/ANT+ 标识，零配置偏差；通过芯片唯一序列号防误刷（拦截未归档的开发版误刷到日常板）。

```powershell
# 1. 查看已登记双板与当前连接的板卡角色 / 首次插上旧板时登记为日常板
.\tools\dev.ps1 board
.\tools\dev.ps1 board -Register prod

# 2. 开发日常（在 dev 分支改代码 -> 编 -> 刷开发板 -> 串口看 pf ver / pf stat）
.\tools\dev.ps1 build                     # 增量编译（改 prj.conf/Kconfig 加 -Pristine）
.\tools\dev.ps1 flash                     # 自动识别 DEV 开发板并刷入 build/zephyr/zephyr.uf2

# 3. 验证通过后发版（切回 main 合并 -> 更新 VERSION 与 CHANGELOG -> 提交 -> 一键归档+打 Tag）
.\tools\dev.ps1 release                   # 单测 + 编译 + UF2 校验 + 归档 releases/vX.Y.Z + 打 tag
.\tools\dev.ps1 releases                  # 查看所有本地可回滚的稳定版本

# 4. 安全升级或一键回滚日常用板（PROD）
.\tools\dev.ps1 flash -Target prod                    # 刷最新稳定归档版
.\tools\dev.ps1 flash -Target prod -Version v3.4.2    # 刷入或回滚到指定版本

# 5. 单独打开串口日志、单测与 PC 蓝牙自动化测试
.\tools\dev.ps1 monitor
.\tools\dev.ps1 test-unit
.\tools\dev.ps1 test-ble -Seconds 8
```

---

## USB-C 串口交互命令（`pf550>` Shell）

在 `.\tools\dev.ps1 monitor` 窗口按回车即可直接输入：

| 命令 | 说明 |
| --- | --- |
| `pf ver` | 打印固件版本号、Git SHA、分支、编译时间、16 位芯片硬件序列号（`HW-ID`）及射频标识 |
| `pf stat` | 打印版本/HW-ID、物理表头状态（`SCAN/DIAL/DISC/UP/WAIT_OFF`）、电量、休眠倒计时、三路 BLE、ANT+ 与灯效 |
| `pf sim on\|off\|stop` | 动态开启/关闭桌面模拟划桨，或注入一次四路同步停机事件 |
| `pf timeout <秒>` | 动态调整无拉桨真休眠时长（默认 `900` 秒 = 15 分钟，`0` 为禁用，调试可设 `15`） |
| `pf wake` | 立即退出 `WAIT_OFF` 休眠状态，恢复主动扫描物理表头 |
| `pf led <0..10\|auto>` | 遍历预览 11 态 PWM 柔光蓝灯效果，或恢复自动状态机 |
| `pf dump on\|off` | 动态开关 PF-R550 原始报文 HEX 抓包 |
