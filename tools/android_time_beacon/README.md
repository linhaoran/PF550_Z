# PF550 BLE 时间信标（小米 Mix 2S Android 端）

极简零第三方依赖 Android 工程（`minSdk 26`，兼容 Mix 2S MIUI / Android 9–10 及 Android 12+），持续通过 BLE 不可连接广播（`ADV_NONCONN_IND`）单向发布 `PFCL` 标准 UTC 时间与时区，供 nRF52840（nice!nano v2）开机扫描时在 1 秒内完成 **P1 级精准校时**。

## 广播协议（`0xFF` Manufacturer Specific Data）
- **Company ID**：`0xFFFF`（小端 `FF FF`）
- **Payload（11 字节）**：
  - `[0..3]` ASCII `"PFCL"` (`50 46 43 4C`)
  - `[4..7]` `uint32_t` LE 标准 UTC Unix 时间戳（秒）
  - `[8]` `int8_t` 时区偏移 `tz_qhr`（15 分钟为单位，例如 `UTC+8` = `+32` = `0x20`）
  - `[9..10]` `uint16_t` LE CRC-16/CCITT-FALSE（覆盖 `[0..8]`，poly `0x1021`，init `0xFFFF`）
- **广播参数**：`ADVERTISE_MODE_LOW_POWER`、`ADVERTISE_TX_POWER_MEDIUM`、`setConnectable(false)`、`setIncludeDeviceName(false)`，每 **3 秒**刷新一次时间戳与 CRC16。

## 构建与安装
- **方式 A（推荐，云端免环境编译）**：推送至 GitHub `dev` 或 `main`（或在 GitHub Actions 手动运行 **`Build PF550 Android Time Beacon APK`** 工作流 `.github/workflows/android-beacon.yml`），在运行结果页面的 **Artifacts** 中直接下载 `PF550TimeBeacon-debug-apk` 解压安装到小米 Mix 2S。
- **方式 B（本地 Android Studio）**：直接打开 `tools/android_time_beacon/`，同步 Gradle 后点击 Run 或 Build APK（零第三方库）。

## 小米 Mix 2S（MIUI）长期保活设置
1. 应用信息 → 开启 **自启动**；
2. 省电策略 → 设为 **无限制**；
3. 多任务卡片 → 长按/下拉给 **PF550 时间信标** 加锁；
4. 建议插电放置于划船机旁。

## nRF Connect 快速联调
在写/装 APK 前，可先在 Mix 2S 上打开 **nRF Connect → ADVERTISER**：
1. 新建广播，关闭 Connectable（可选，固件同时支持可连接与不可连接 `ADV_NONCONN_IND` 广播）；
2. 添加 **Manufacturer Data**：Company ID 填 `0xFFFF`，Data 填 11 字节 `PFCL` 载荷（可在 PC 用 Python 生成当前 UTC 帧）；
3. 启动广播后观察 nRF52840 串口是否打印：
   `BLE time beacon synced: epoch=... tz=...`
