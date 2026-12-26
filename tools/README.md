# PF550_Z PC 端开发与自动化测试工具链

本目录包含面向 `nice!nano v2 (nRF52840 / S340 6.1.1 UF2)` 的全套 PC 端调试、烧录、串口日志采集、蓝牙三路自动化验证与离线协议单测工具，统一通过 `.\tools\dev.ps1` 调用。

---

## 目录结构

| 文件 | 作用 |
| --- | --- |
| `dev.ps1` | 统一 PowerShell 入口（编译 / UF2 校验 / 自动刷机 / 串口监视 / PC 蓝牙自动化测试 / 协议单测） |
| `serial_monitor.py` | 智能 USB-C 串口日志监视器（自动识别 `VID=0x2FE3`、掉线/重启/重刷自动重连、毫秒时间戳、彩色分级、正则过滤、自动保存纯净 UTF-8 日志到 `logs/`、退出时输出诊断汇总） |
| `force_curve_lab.html` | PC 端单页力曲线诊断实验室（通过 `.\tools\dev.ps1 lab` 本地启动）：支持 **Web Serial 直连串口（方案 3）**、**Web Bluetooth 直连 PF-R550 / PM5（方案 1 & 2）**、**离线导入 `.json`/`.csv`/`.log`**，实时叠加对比表头原始点 / ErgData `0x003D` / 可调强平滑 / 手柄位移轴与分片完整性体检 |
| `ble_verify.py` | Windows PC 端蓝牙三路自动化验证器（基于 `bleak`）：扫描三路 MAC 唯一性、断言三路 GATT 严格隔离、逐字节解析实时报文（`0x00FE` / `0x0140` / PM5 `0x0080` + `0x003D` + CSAFE / 标准 SIG FTMS `0x2AD1` + `0x2AD9`）、三路并发压力测试，输出 JSON 报告 |
| `test_protocols.py` | 离线 `pytest` 单元测试（15 项）：校验 PF-R550 / PM5 Mux & 0.1s 平均配速 / 完训帧匹配 / CSAFE 转义与异或校验 / SIG FTMS `0x2AD1`（严格 20B）与 `0x2ACC` / UF2 固件基址（`0x00031000`）与 FamilyID（`0xADA52840`） |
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

所有运行日志与蓝牙测试报告统一保存在仓库根目录 `logs/`（已加入 `.gitignore`，不会污染 Git）：
- 串口日志：`logs/pf550_YYYYMMDD_HHMMSS.log`（已去除 ANSI 颜色控制符，带本地毫秒时间戳）
- 蓝牙报告：`logs/ble_verify_<mode>_YYYYMMDD_HHMMSS.json`

---

## 固件侧 USB-C Shell 交互命令（已内置）

固件已启用 Zephyr `CONFIG_SHELL`（复用现有 USB-C CDC 串口，提示符 `pf550>`），在 `.\tools\dev.ps1 monitor` 中可直接回车输入：
- `pf stat` — 立即打印表头状态（含 `WAIT_OFF`）、电量、休眠倒计时、三路 BLE、ANT+ 与灯效
- `pf sim on|off|stop` — 桌面动态启停模拟划桨或触发四路同步停机事件（无需重编固件）
- `pf timeout <秒>` — 动态设置无拉桨真休眠时长（默认 `900` 秒 = 15 分钟，`0` 为关闭）
- `pf wake` — 立即退出 `WAIT_OFF` 休眠状态并恢复主动扫描
- `pf led <0..10|auto>` — 手动遍历测试 11 态 PWM 柔光蓝灯效果
- `pf dump on|off` — 动态开关原始 HEX 报文抓包（平时静默，排障时秒开）
- `pf curve on|off` — 动态开关力曲线诊断流（每桨输出 `FC_FRAG` 原始分片、`FC_POS` 50Hz 手柄位移轨迹与 `FC_PM5_HDR/DAT` 实发 `0x003D` 点阵，配合 `.\tools\dev.ps1 lab` 实时画图分析）

## 划船 AI 复盘教练 (`rowing_coach.html` + `rowing_analyzer.py`)

独立于硬件采集端 (`force_curve_lab.html`) 的训练复盘与历史趋势展示应用：

```powershell
# 启动独立 AI 复盘教练看板 (默认 http://127.0.0.1:8766/rowing_coach.html)
.\tools\dev.ps1 coach

# 免拔插无线蓝牙拉取 PF550-Sync 日志 (或 USB 串口拉取)
.\tools\dev.ps1 pull -Ble [-Events 50] [-AutoHold]
.\tools\dev.ps1 pull [-Port COM14] [-SessionId N]
```

- **AGY 驱动**：项目已内置 `.agents/skills/rowing-coach-analysis/SKILL.md`，直接对 Antigravity 说「分析最新划船日志」即可自动定量分析、生成结构化教练报告并刷新看板。
- **Gemini API 补充**：看板右上角自带「⚡ 网页直调 Gemini 分析」，可脱离 IDE 直接拖入原始导出文件并生成同格式报告。
