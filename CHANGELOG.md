# Changelog

All notable changes to **PF550_Z** are documented here.
Branch & board policy:
- `main` branch + `vX.Y.Z` annotated tags -> archived in `releases/` -> flashed to **PROD（日常用板）**
- `dev` branch -> experimental work -> flashed to **DEV（开发板 `0B7464E802311687`）**

---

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
