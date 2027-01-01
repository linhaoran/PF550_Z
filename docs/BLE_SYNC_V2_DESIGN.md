# PF550_Z `PF550-Sync` v2 无线蓝牙协议与运维扩展设计文档

> **文档版本**：v2.1（优化优先版 — 不保留 v1 协议向后兼容包袱，追求结构最简、零正则解析、资源最优）  
> **适用硬件**：单颗 nRF52840（`nice!nano v2`，Bootloader `0.11.0 + S340 6.1.1`，App 基址 `0x00031000`）  
> **适用目标**：PF550_Z v3.5.0（`COACH` / `DEBUG` 双日志 Profile，`BLE_ID_SYNC = 3`）  
> **联动客户端**：[tools/pf550_sync.html](../tools/pf550_sync.html)、[tools/studio/device_sync.js](../tools/studio/device_sync.js)、[tools/pull_board.py](../tools/pull_board.py)、[tools/rowing_analyzer.py](../tools/rowing_analyzer.py)

---

## 1. 设计原则与硬性不变量

### 1.1 优化优先原则（放弃历史包袱）
本设计明确**不考虑与 v1 `PF550-Sync` 协议、v1 文本格式或旧版 Flash 场次头的向后兼容**，升级固件后同步升级 Web 前端与 `pull_board.py`（并在首次升级时直接清理或自然覆盖旧格式 Flash 页）。由此换取三项显著架构收益：

1. **控制面全面 JSON 化**：`VER` / `STAT` / `LIST` / `SYS` / `CFG` / `TIME` / `FLUSH` 等控制指令全部返回紧凑 JSON，彻底淘汰前端与 CLI 脆弱的 13 分组正则解析，代码更短、字段更全、扩展零成本。
2. **原生时间戳直接落入 64 B `fl_sess_hdr`**：将 `session_id` / `boot_seq` 由 `uint32_t` 收敛为 `uint16_t`（上限 65,535 场 / 次），原地腾出 4 字节存原生训练时间戳 `start_time` + 利用现有空余 1 字节存时区 `tz_qhr`，**零破坏 64 B 页整除对齐、零 A 区扫描、不惧 `CLEAR events`、无需 RAM 时间戳缓存**。
3. **精简数据通路**：移除 COACH v1（40 点线性）历史解码分支与旧版 69 B/77 B 双头分支，统一为单一干净的 v2 协议帧与 COACH v3（78 点 DPCM2 + 原生时间戳）格式，显著压缩代码体积与状态分支。

### 1.2 必须坚守的硬件与安全红线

| 维度 | 硬性约束 |
| :--- | :--- |
| **Bootloader & Flash 分区** | 严禁修改 `nice_nano_v2.dts` 中的 S340 基址 `0x00031000`、UF2 Bootloader `0x000F4000` 及 A(28KB) / B1(80KB) / B2(48KB) 分区边界。 |
| **划船零 Flash 擦除** | 任何由 BLE 触发的 `FLUSH` / `CLEAR` / `REBOOT` / `BOOT UF2`，强制校验 `!live.active && !flight_log_is_flushing()`，并在最低优先级工作队列执行。 |
| **三路业务零干扰** | `BLE_ID_SYNC` 继续保持严格 GATT 隔离、运动态自动关闭与 8s 退出保护，绝不阻塞主循环或打断船道 / PM5 / FTMS / ANT+。 |
| **双 Profile 零告警** | `COACH` 与 `DEBUG` 两个 Profile 均需零警告编译并通过 UF2 校验与协议单测。 |

---

## 2. 协议总览（`PF550-Sync` v2 原生协议）

沿用现有 GATT Service 与特征 UUID（避免手机端反复清蓝牙缓存）：
- Service: `7bc45900-23e8-4a1c-9f20-50463535305a`
- RX (`Write` / `Write Without Resp`): `7bc45901-23e8-4a1c-9f20-50463535305a`（文本指令，`\n` 结尾，单条上限 **64 B**）
- TX (`Notify`): `7bc45902-23e8-4a1c-9f20-50463535305a`

### 2.1 Notify 帧类型（精简固定 6 类）

| Type | 名称 | 载荷格式 | 说明 |
| :---: | :--- | :--- | :--- |
| `0x01` | `SYNC_PKT_TEXT` | `[0x01][utf8_chunk...]` | 紧凑 JSON（控制命令）或纯文本行（`EVENTS` 流） |
| `0x02` | `SYNC_PKT_BIN_HDR` | `[0x02][is_coach:1][rec_size:1][slice_cnt:2LE][start_idx:2LE][flags:1][hdr64:64]` = **72 B** | `DUMP` 统一二进制头（含已回算好真实时间的 `hdr64`） |
| `0x03` | `SYNC_PKT_BIN_DATA` | `[0x03][abs_idx:2LE][N * rec_size]` | 批量打包记录，按全场绝对序号 `abs_idx` 定位 |
| `0x04` | `SYNC_PKT_DONE` | `[0x04][cmd_id:1][status:1][crc32:4LE]` = **7 B** | 命令完成帧（含本次响应字节或切片数据的 IEEE CRC32） |
| `0x05` | `SYNC_PKT_EXIT_WARN` | `[0x05][reason:1][remain_sec:1]` = **3 B** | 划船活动 8s 退出倒计时告警 |
| `0x06` | `SYNC_PKT_HELD_ACK` | `[0x06][held:1][ttl_sec:2LE]` = **4 B** | `HOLD` 确认帧 |

### 2.2 命令集与返回约定

| 命令 | 语法 | `cmd_id` | 响应类型 | 运动中允许 | 用途 |
| :--- | :--- | :---: | :---: | :---: | :--- |
| `VER` | `VER` | `'V'` | JSON | 是 | 固件版本、Profile、Git SHA、HW-ID、MTU、能力集 |
| `STAT` | `STAT` | `'S'` | JSON | 是 | A/B 区 Flash 水位、RAM 缓冲状态、复位原因、时钟同步态 |
| `LIST` | `LIST` | `'L'` | JSON | 是 | 场次完整列表（含真实时间戳、时区、告警掩码、阻力、插值数） |
| `SYS` | `SYS` | `'Y'` | JSON | 是 | 实时系统与无线链路快照（表头电量、4 路 BLE、ANT+、LED、休眠） |
| `TIME` | `TIME <unix_s> [tz_qhr]` | `'T'` | JSON | 是 | 写入 UTC Unix 秒数与 15 分钟步进时区（如 UTC+8 = `32`） |
| `DUMP` | `DUMP <id> [start] [cnt]` | `'D'` | 二进制流 | 是（节流） | 全量拉取或指定 `[start, start+cnt)` 精准缺包补传 |
| `EVENTS` | `EVENTS [N]` | `'E'` | 文本行流 | 是 | 流式读取最近 N 条（`0` = 全部）A 区事件 |
| `FLUSH` | `FLUSH` | `'F'` | JSON | **拒绝(3)** | 将 RAM 中已停桨但未落盘的场次立即安全刷入 Flash |
| `WAKE` | `WAKE` | `'W'` | JSON | 是 | 清除 `WAIT_OFF` / `idle_standby`，立即恢复扫描表头 |
| `CFG` | `CFG` / `CFG <k> <v>` | `'G'` | JSON | 是 | 读取或热修改配置（休眠超时、夜间 LED、Sync 等待秒数）并持久保存 |
| `LED` | `LED <0..10\|auto>` | `'I'` | JSON | 是 | 远程测试状态灯 / 闪灯找板子 |
| `SIM` | `SIM <on\|off\|stop>` | `'M'` | JSON | 仅 DEV/DEBUG | 无线控制桌面模拟器（COACH 生产固件编译期关闭） |
| `CLEAR` | `CLEAR <target>` | `'C'` | JSON | **拒绝(3)** | 安全擦除 `events` / `coach` / `normal` / `fault` / `all` |
| `REBOOT` | `REBOOT CONFIRM` | `'R'` | JSON | **拒绝(3)** | 安全软重启 MCU |
| `BOOT` | `BOOT UF2 CONFIRM` | `'B'` | JSON | **拒绝(3)** | 写 `GPREGRET=0x57` 重启进入 nice!nano v2 UF2 U 盘模式 |
| `HOLD` / `BYE` | `HOLD` / `BYE` | 异步控制 | 控制帧 | 是 | 保持连接 / 优雅断开（快速通道抢占） |

**统一 `status` 错误码**：`0`=成功，`1`=参数或命令非法，`2`=目标不存在，`3`=划船或刷盘中拒绝(`EBUSY`)，`4`=传输取消/IO 失败，`5`=ATT MTU < 75B，`6`=缺少 `CONFIRM` 或权限禁用。

---

## 3. 核心数据结构与五大模块详细设计

### 3.1 模块 A：原生 64 B `fl_sess_hdr`（v3）与双态时间戳（`TIME`）

#### 1. 全新 64 B `struct fl_sess_hdr` 字节布局（零跨页、零浪费）
每页 4096 B 仍严格排布 `1 × 64 B 头部 + 63 × 64 B 桨记录 = 4096 B`：

```c
#define FL_COACH_VERSION  3u  /* v3: 78-pt DPCM2 + native start_time & tz_qhr */
#define FL_SESS_VERSION   2u  /* DEBUG v2: 16B/5s + native start_time & tz_qhr */
#define FL_EPOCH_MIN      1700000000u /* >= 此值代表真实 UTC Unix 秒 (2023-11 ~ 2106-02) */

struct fl_sess_hdr {
    uint32_t magic;              /* [0..3]   "PFC1" / "PFS1" */
    uint16_t session_id;         /* [4..5]   场次号 (1..65535) */
    uint16_t boot_seq;           /* [6..7]   开机序号 (1..65535) */
    uint32_t start_time;         /* [8..11]  >=1700000000: 真实UTC秒; <1700000000: 未校时的开机相对秒(uptime_s) */
    uint16_t version;            /* [12..13] COACH=3, DEBUG=2 */
    uint16_t fault_mask;         /* [14..15] 9项固件异常位掩码 */
    uint16_t duration_s;         /* [16..17] 训练时长 (秒) */
    uint16_t meters;             /* [18..19] 总距离 (米) */
    uint16_t strokes;            /* [20..21] 总桨数 */
    uint16_t avg_watts;          /* [22..23] 平均功率 (W) */
    uint16_t cal;                /* [24..25] 消耗热量 (kcal) */
    uint8_t  avg_hr;             /* [26]     平均心率 */
    uint8_t  max_hr;             /* [27]     峰值心率 */
    uint8_t  min_drx;            /* [28]     最小5s接收帧数 */
    uint8_t  max_stroke_dt_ds;   /* [29]     最大桨间延迟 (0.1s) */
    uint8_t  rower_disc_reason;  /* [30]     表头断连HCI码 */
    uint8_t  periph_disc_reason; /* [31]     外设异常码 */
    uint32_t rx_total;           /* [32..35] 总收帧数 */
    uint32_t tx_total;           /* [36..39] 总发帧数 */
    uint16_t row_drops;          /* [40..41] 主队列丢包 */
    uint16_t aux_drops;          /* [42..43] 辅队列丢包 */
    uint16_t pf550_skips;        /* [44..45] PF550跳帧 */
    uint16_t sample_count;       /* [46..47] 实际存储记录条数 */
    uint8_t  samples_wrapped;    /* [48]     RAM缓冲是否回绕 */
    uint8_t  end_reason;         /* [49]     0=STOP, 1=ROWER_DISC, 2=IDLE_SLEEP, 3=MANUAL */
    uint16_t gap_strokes;        /* [50..51] 力曲线插值桨数 (COACH) */
    uint16_t interp_points;      /* [52..53] 力曲线插值总点数 (COACH) */
    uint8_t  avg_drag;           /* [54]     平均阻力系数 (COACH) */
    int8_t   tz_qhr;             /* [55]     时区偏移(15分钟为单位, UTC+8=+32, -128=未知) */
    uint32_t data_crc32;         /* [56..59] 全量记录区 IEEE CRC32 */
    uint32_t hdr_crc32;          /* [60..63] 前60字节 IEEE CRC32 */
};
BUILD_ASSERT(sizeof(struct fl_sess_hdr) == 64u, "fl_sess_hdr must remain 64B");
```

#### 2. 单字段双态时间与事后自动反推
- **RAM 时钟状态**（仅 16 B）：
  ```c
  struct pf_wall_clock {
      int64_t  boot_epoch_s; /* unix_s - (k_uptime_get() / 1000), 0 表示未校时 */
      int8_t   tz_qhr;       /* -128 表示未知, UTC+8 = +32 */
  };
  ```
- **开练时写入**：若 `boot_epoch_s > 0`，`live.start_time = (uint32_t)(boot_epoch_s + up_s)` 且 `live.tz_qhr = clock.tz_qhr`；若尚未校时，`live.start_time = up_s`（必然 `< 1700000000`）且 `live.tz_qhr = -128`。
- **连上即静默校时 + 同开机回推**：
  - Web / CLI 连上 `PF550-Sync` 后自动发 `TIME 1766912400 32`。
  - 固件更新 `boot_epoch_s` 与 `tz_qhr`，返回 `{"ok":true,"epoch":1766912400,"tz_qhr":32,"boot_epoch":...}`。
  - 在执行 `LIST` 与 `DUMP` 构造响应时，对任意场次 `h` 调用 5 行纯内存计算函数：
    ```c
    static uint32_t resolve_hdr_epoch(const struct fl_sess_hdr *h, int8_t *tz_out)
    {
        if (h->start_time >= FL_EPOCH_MIN) {
            *tz_out = h->tz_qhr;
            return h->start_time;
        }
        if (h->boot_seq == cur_boot_seq && wall_clock.boot_epoch_s > 0) {
            *tz_out = wall_clock.tz_qhr;
            return (uint32_t)(wall_clock.boot_epoch_s + h->start_time);
        }
        *tz_out = -128;
        return 0u; /* 跨断电且当时未校时 -> 客户端回退至拉取时间 */
    }
    ```
  - **执行 `DUMP` 发送 `0x02 BIN_HDR` 前**，固件直接在内存副本 `hdr64_copy` 中填入回推后的 `start_time` 与 `tz_qhr`（不修改 Flash 原字节），客户端直接解 `hdr64` 即可拿到精确训练开始时间！**零 Flash 扫描、零额外缓存、代码极简。**

#### 3. 三级校时模型与 `+8h` 未来时钟防护（V3.4.2+ 实装演进）
- **P1（最高可信）**：船道 App `0x23` 校时帧或 `PF550-Sync` 的 `TIME <unix_s> <tz_qhr>` 命令；锁定 `g_clock_trusted = true` 后，P2 表头时间**不可**覆盖。
- **P2（物理表头 `FEC2` 兜底）**：仅连接物理表头开划时，先与 Flash 历史可信最晚水位线比较；若倒流或超前 `> 365 天`，标记 `tz_qhr = FL_TZ_UNCHECKED (-127)`（导出文件名带 `_unchecked` 后缀，`clock_status: "unchecked"`），不污染水位线；未获取到有效时间（`< 1700000000`）则标 `FL_TZ_UNKNOWN (-128)`（文件名后缀 `notime`）。
- **未来时间双偏移防护**：由于部分表头/客户端在 P2 场景下可能误将本地墙钟当成 UTC epoch 写入（产生 `+8h` 双偏移），解析端（`gas_wellness_sync.gs` `summarizeRawLogObj_`）会比对 `start_epoch_s` 与带时区的 `exportedAt`：若 `start_epoch_s > exportedAt + 5min`，且差值在 `8h ± 3h` 内则自动扣减 `8h`，否则回退至 `exportedAt`。
- **全端统一时区契约**：存储与传输层统一使用带时区的 ISO-8601（`Z` 或 `±HH:MM`），前端展示层统一跟随浏览器本地时区渲染（不写死 `UTC+8`）。

---

### 3.2 模块 B：JSON 化控制接口（`VER` / `STAT` / `LIST` / `SYS`）

全部使用静态复用缓冲 `sync_text_buf[1536]`（`LIST` 若场次极多可分批流式 `sync_send_text_chunks` 直接输出 JSON 数组，不受 1536 B 上限限制！）。

#### 1. `VER` 响应示例
```json
{
  "fw": "3.5.0",
  "profile": "COACH",
  "git": "a1b2c3d",
  "branch": "dev",
  "built": "2026-12-28 18:00",
  "hw_id": "0B7464E802311687",
  "proto": 2,
  "mtu": 200,
  "sync_state": "CONNECTED",
  "caps": ["time","sys","flush","wake","cfg","led","dump_range","reboot","scan"]
}
```

#### 2. `STAT` 响应示例
```json
{
  "boot": 21,
  "next_sid": 6,
  "reset_cause": 1,
  "clock_synced": true,
  "a_zone": {"pg": 2, "total_pg": 7, "off": 1240, "stage_b": 0, "drops": 0},
  "b_zone": {"mode": "COACH", "sessions": 4, "pg": 14, "total_pg": 32},
  "ram": {"active": false, "cnt": 0, "max": 640, "fmask": 0}
}
```
*(DEBUG Profile 下 `b_zone` 返回 `{"mode":"DEBUG","b1_sess":3,"b1_pg":8,"b1_total":20,"b2_sess":1,"b2_pg":3,"b2_total":12}`。)*

#### 3. `LIST` 响应示例（流式输出，支持满仓 32 场不截断）
```json
{
  "mode": "COACH",
  "used_pg": 14,
  "total_pg": 32,
  "sessions": [
    {"id":5,"boot":21,"ts":1766905200,"tz":32,"dur":1500,"m":5000,"w":142,"hr_a":148,"hr_m":165,"drag":115,"strokes":420,"pgs":7,"gap":2,"interp":6,"drops":0,"fmask":0}
  ]
}
```

#### 4. `SYS` 响应示例（无线版 `pf stat`，无锁原子读）
```json
{
  "up_s": 4820,
  "epoch": 1766912400,
  "tz": 32,
  "rower": {"state": "SUBSCRIBED", "name": "PF-R550-0200011", "live": false, "bat": 86, "hr": 0, "rx": 14280, "drop_r": 0, "drop_a": 0, "scan_r": 12, "grace": false, "standby": false, "idle_s": 142, "timeout_s": 900},
  "ble": {"pf550": "ADV", "pf_tx": 14250, "pm5": "ADV", "csafe": 4, "curves": 412, "ftms": "ADV", "ft_tx": 1420, "sync": "CONNECTED", "mtu": 200},
  "ant": {"open": true, "dev": 55000, "ticks": 19280},
  "led": {"mode": "SYNC_CONN", "override": -1, "dim": 0},
  "sim": {"en": false, "paused": false}
}
```

---

### 3.3 模块 C：免插线运维与零分区配置持久化（`FLUSH` / `WAKE` / `CFG` / `LED` / `SIM`）

#### 1. `FLUSH`（立即安全刷盘）
- 运动态检查：若 `live.active == true`，拒绝并返回 `status=3` + `{"ok":false,"err":"rowing_active"}`。
- 若 `live.count == 0`，直接返回 `status=0` + `{"ok":true,"flushed":false,"msg":"ram_empty"}`。
- 否则触发 `flight_log_request_flush(true, 0)`，在 `sync_wq` 中按 `k_msleep(20)` 等待 `flight_log_is_flushing()` 归零（超时 8 s），返回 `{"ok":true,"flushed":true,"sid":7,"records":420,"pgs":7}`。

#### 2. `WAKE`（退出休眠 / 恢复表头扫描）
- 通过 `main.c` 注册的回调钩子清除 `idle_standby`、刷新 `last_activity_ms` 并调用 `rower_central_exit_idle_sleep()`，返回 `{"ok":true}`。

#### 3. `CFG`（运行参数 + 上行/下行信号设置热修改与 A 区持久化）
受控参数白名单（支持 `CFG reset` 一键恢复出厂默认，保留 B 区历史训练日志）：

| Key | 类型与合法范围 | 默认值 | 说明 |
| :--- | :--- | :---: | :--- |
| `idle_timeout` | `0` 或 `60..3600` (s) | `900` | 无动作进入待机休眠秒数（`0` = 禁用） |
| `led_dim` | `0` 正常 / `1` 夜间20%低亮 / `2` 夜间熄灭仅告警闪 | `0` | `status_led.c` 统一缩放 PWM 占空比 |
| `sync_idle_s` | `30..300` (s) | `60` | Mode 3 停桨后开启 `PF550-Sync` 广播延迟 |
| `rx_mode` | `0` 通配符 (`*`/`?`) / `1` 指定名称 | `0` | 上行表头匹配模式 |
| `rx_name` | `1..24` 可打印 ASCII（禁 `"` `\`） | `PF-R550*` | 上行接收蓝牙名或通配符规则（强制排除自身广播名） |
| `out_mask` | `0..15` (`bit0`=PF550 `bit1`=PM5 `bit2`=FTMS `bit3`=ANT+) | `15` | 下行四路独立开关（不影响 `PF550-Sync`） |
| `pf550_name` | `1..15` 可打印 ASCII（禁 `"` `\`） | `PF-R550-0200012` | 船道 APP 范式广播名（Legacy AD 上限 15B） |
| `pm5_name` | `1..24` 可打印 ASCII（禁 `"` `\`，允许空格） | `PM5 430550012 Row` | ErgData 范式广播名（Scan Response） |
| `ftms_name` | `1..15` 可打印 ASCII（禁 `"` `\`） | `PF550-FTMS-Row` | FTMS 范式广播名（Legacy AD 上限 15B） |
| `ant_dev_num` | `1..65535` 整数 | `55000` | ANT+ FE-C 数字设备号（Page 81 序列号同步） |

- **持久化防覆盖机制（零新增分区）**：
  - 使用紧凑拆分记录写入 A 区：`CFG idle=%u dim=%u sync=%u ant=%u mask=%u rxm=%u`、`CFG_RX %s`、`CFG_PF %s`、`CFG_PM5 %s`、`CFG_FTMS %s` 与 `CFG_RESET`（每条均 `< FL_EV_MAX_TEXT = 104B`）。
  - **换页自动续写保护**：当 `ev_open_page_locked()` 擦除并开启 A 区新页时，自动补写非默认的数值 `CFG` 与自定义名称记录。即使 A 区跑满 7 页循环覆盖，用户配置也**永不丢失**；执行 `CLEAR events`、`CFG reset` 或 `pf cfg reset` 可恢复出厂默认。
  - **硬件防误配兜底**：① `P0.17`（nice!nano v2 左侧相邻 `GND + 017` 焊盘）支持**通电运行中热短接 >=1s**（蓝灯快闪 5 下 + 立即刷盘 `CFG_RESET` + 冷重启）及开机 `250ms` 消抖触发；② `NRF_POWER->GPREGRET2`（index 1，不冲突 UF2 `GPREGRET`）在 15s 内连续异常重启 3 次自动回滚默认配置。
  - 开机 `flight_log_init()` 顺序扫描 A 区回放全部 `CFG*` 记录恢复参数。

#### 3b. `SCAN [pattern]`（上行表头 4 秒实扫探针）
- 响应 `cmd_id='N'`，调用 `rower_central_scan_probe(pat, 4000, ...)` 开启 4 秒有界主动扫描（匹配通配符 `*`/`?`，强制排除自身广播名；若当前已连接表头则置顶标注 `connected:true`）。
- 返回按连接状态与 RSSI 降序去重的候选列表：`{"ok":true,"pattern":"PF-R550*","devices":[{"name":"PF-R550-0200011","rssi":-48,"addr":"AA:BB:CC:DD:EE:FF","connected":false}]}`。

#### 4. `LED` 与 `SIM`
- `LED <0..10|auto>`：复用 `status_led_set_override()`，返回 `{"ok":true,"override":...}`。
- `SIM <on|off|stop>`：受 Kconfig `CONFIG_PF550_SYNC_ALLOW_SIM` 保护（`log_debug.conf` 默认 `y`，`log_coach.conf` 默认 `n`）。关闭时返回 `status=6` + `{"ok":false,"err":"disabled_in_coach"}`。

---

### 3.4 模块 D：原生分段拉取与精准缺包补传（`DUMP <id> [start_idx] [count]`）

#### 1. 固件端统一实现
- 省略 `start_idx` / `count` 时等价于 `start_idx = 0, count = info.rec_count`（全量拉取）。
- 指定范围时校验 `start_idx < info.rec_count`，裁剪 `take_total = min(count, info.rec_count - start_idx)`。
- 发送 **72 B `0x02 BIN_HDR`**：
  - `slice_cnt = take_total`
  - `start_idx = start_idx`
  - `flags = (start_idx > 0 || take_total < info.rec_count) ? 0x01 : 0x00`
  - `hdr64` 始终为完整 64 B 头部（已填入回推后的真实 `start_time` / `tz_qhr`，且 `hdr64.sample_count` 与 `hdr64.data_crc32` 始终代表全场总记录数与全场 CRC32）。
- 循环发送 `0x03 BIN_DATA`（包头携带全场绝对序号 `abs_idx`），末尾 `0x04 DONE` 携带本次切片的 `crc32`。

#### 2. 客户端缺包补传流程

```mermaid
sequenceDiagram
    participant C as Web / CLI 客户端
    participant F as nRF52840 (PF550-Sync)

    C->>F: DUMP 7
    F-->>C: 0x02 BIN_HDR (72B, slice_cnt=420, start_idx=0, hdr64.data_crc32=0xABCD)
    F-->>C: 0x03 BIN_DATA (abs_idx=0..419, 假设 120..125 丢包)
    F-->>C: 0x04 DONE (status=0, crc=0xABCD)

    Note over C: 位图检测到缺失区间 [120, 126)
    C->>F: DUMP 7 120 6
    F-->>C: 0x02 BIN_HDR (72B, slice_cnt=6, start_idx=120, flags=0x01)
    F-->>C: 0x03 BIN_DATA (abs_idx=120, 6 records)
    F-->>C: 0x04 DONE (status=0, slice_crc=0x1234)

    Note over C: 1. 验切片 CRC OK<br/>2. 原地回填 ordered[120..126)<br/>3. 复验全场 CRC32 == hdr64.data_crc32
```

- 缺失区间间隔 ≤ 3 条时合并为单次 `DUMP` 请求减少 RTT；最多执行 **2 轮精准补包**，极端静默损坏时兜底整场重拉 1 次。

---

### 3.5 模块 E：安全软重启与免按键进 UF2 刷机（`REBOOT` / `BOOT UF2`）

1. **显式口令**：必须发送 `REBOOT CONFIRM` 或 `BOOT UF2 CONFIRM`，否则返回 `status=6`。
2. **安全互锁**：若 `live.active || flight_log_is_flushing()`，拒绝并返回 `status=3`。
3. **先应答、后延迟复位**：先刷 A 区审计日志、回传 JSON `{"ok":true,"mode":"UF2","delay_ms":300}` 与 `0x04 DONE`，再通过 `k_work_schedule(&reboot_dwork, K_MSEC(300))` 延迟 300 ms 执行：
   ```c
   if (pending_boot_uf2) {
       nrf_power_gpregret_set(NRF_POWER, 0, 0x57u); /* Adafruit UF2 DFU magic */
   }
   sys_reboot(SYS_REBOOT_COLD);
   ```
4. **前端保护**：收在折叠的「⚙️ 高级运维」面板内，二次确认提示「仅在板子已插 USB 连接电脑准备刷固件时点击」。

---

## 4. 实测资源与计算压力影响评估

基于当前 `build_coach` 与 `build_debug` 实测 `zephyr.map` / `zephyr.bin` 数据：

### 4.1 Flash 空间评估（App 分区 `624.0 KB` + Data Flash `156 KB`）

| 指标 | `COACH` 当前实测 | `DEBUG` 当前实测 | v2（优化优先版）预计增量 | 升级后余量 |
| :--- | :---: | :---: | :---: | :---: |
| **App Code Flash**（总 624 KB） | `378.4 KB` (60.6%) | `378.8 KB` (60.7%) | **+2.5 ~ 3.8 KB** *(删 v1 分支后更轻)* | **~242 KB (38.8%)** |
| **B 区黑匣子**（128 KB / 32 页） | 63 桨/页 | 252 tick/页 | **+0 B**（`fl_sess_hdr` 仍严格 64 B） | 不变 |
| **A 区事件区**（28 KB / 7 页） | ~350–400 条滚动 | ~350–400 条滚动 | 仅改配置时 +1 条 `CFG` (~52 B)，**无 `SMETA` 占用** | 几乎不变 |

> 当前涉及模块基准：`ble_sync.c.obj` = 5.49 KB、`flight_log.c.obj` = 14.73 KB (COACH) / 13.51 KB (DEBUG)、`main.c.obj` = 11.58 KB、`status_led.c.obj` = 1.12 KB。

### 4.2 RAM 空间评估（总 SRAM `256.0 KB`）

| 指标 | `COACH` 当前实测 | `DEBUG` 当前实测 | v2 预计增量 | 升级后余量 |
| :--- | :---: | :---: | :---: | :---: |
| **总静态 RAM** | `190.7 KB` (74.5%) | `171.6 KB` (67.0%) | **+~230 B** | **~65.1 KB (COACH)** |
| **动态 Heap 分配** | 12 KB 池 | 12 KB 池 | **+0 B**（全静态分配） | 不变 |
| **`sync_wq` 线程栈** | `2,560 B` | `2,560 B` | 复用静态 `sync_text_buf[1536]`，峰值栈增 **< 128 B** | 非常充裕 |

静态 RAM 精确明细：
- `sync_cmd_msg` 48 B → 64 B × 8 槽：**+128 B**
- `pf_wall_clock`（`boot_epoch_s` + `tz_qhr`）：**+16 B**
- 延迟重启 `k_work_delayable` + 标志：**+48 B**
- 运行配置 + 回调钩子表：**+40 B**
- **无需 RAM 时间戳缓存表**（已原生写入 64 B `fl_sess_hdr`）→ 合计约 **+232 B**（占剩余 RAM 不到 `0.4%`）。

### 4.3 计算压力与实时性评估

| 运行阶段 | 计算与 I/O 开销分析 | 对划船三路 BLE + ANT+ 影响 |
| :--- | :--- | :--- |
| **划船运动态**（20–25 Hz 转发热路径） | `BLE_ID_SYNC` 默认 `OFF`；开练瞬间仅 1 次 `k_uptime_get()/1000` 赋值（< 2 µs）；`led_dim` 每 50 ms 多 1 次整型缩放（< 1 µs）。 | **几乎为零（< 0.01% CPU）** |
| **非运动态控制指令**（`VER`/`STAT`/`SYS`/`TIME`/`CFG`/`WAKE`/`LED`/`REBOOT`/`BOOT`） | 纯内存原子读 + 一次紧凑 JSON `snprintk`，耗时 **< 1.5 ms**，不碰 Flash。 | **零影响** |
| **`LIST` 与 `DUMP` 时间戳获取** | 直接读 `hdr64.start_time` + 5 行整数运算，**0 次 A 区 Flash 扫描**。 | **零影响** |
| **`DUMP` 精准缺包补传** | 补 3–6 条记录仅需 **~10–20 ms**（替代原整场 420 桨 ~2 s 重传），**显著降低射频与 Flash 读负载**。 | **净正向优化** |
| **`FLUSH` 主动刷盘** | 仅允许 `!live.active` 时执行；MPSL Partial Erase 每页 ~85 ms，在最低优先级队列异步等待，不阻塞主循环与 WDT。 | **零干扰** |

---

## 5. 固件、前端与 CLI 联动改造清单

| 模块 / 文件 | 改造要点 |
| :--- | :--- |
| [src/flight_log.h](../src/flight_log.h) / [src/flight_log.c](../src/flight_log.c) | 升级 `fl_sess_hdr` 至 64 B v3（`uint16` sid/boot + `uint32 start_time` + `int8 tz_qhr`）；移除 COACH v1 40 点兼容分支；实现 `pf_wall_clock`、JSON 版 `STAT`/`LIST` 流式格式化、`FLUSH` 同步等待与 A 区 `CFG` 持久化及换页自动续写 |
| [src/ble_sync.h](../src/ble_sync.h) / [src/ble_sync.c](../src/ble_sync.c) | 命令缓冲扩至 64 B；全控制命令改为 JSON 响应；统一 72 B `0x02 BIN_HDR`；实现 `TIME` / `SYS` / `FLUSH` / `WAKE` / `CFG` / `LED` / `SIM` / `DUMP` 切片 / `REBOOT CONFIRM` / `BOOT UF2 CONFIRM` |
| [src/main.c](../src/main.c) & [src/status_led.h](../src/status_led.h)/[c](../src/status_led.c) | 暴露无锁 `SYS` 快照聚合与运维钩子表；`status_led.c` 增加 `led_dim` 夜间降亮缩放 |
| [Kconfig](../Kconfig) & `boards/log_*.conf` | 新增 `CONFIG_PF550_SYNC_ALLOW_SIM`（`DEBUG=y`, `COACH=n`）与 `CONFIG_PF550_SYNC_ALLOW_UF2`（默认 `y`） |
| [tools/pf550_sync.html](../tools/pf550_sync.html) & [tools/studio/device_sync.js](../tools/studio/device_sync.js) | 全面切至 `JSON.parse()`（移除旧正则）；连上静默发 `TIME`；列表直接展示真实训练日期时间；新增「📡 实时状态」卡、「⚡ 立即落盘」按钮、缺包位图合并补传与折叠「⚙️ 运维设置 / UF2 刷机」面板；同步更新 Studio 脚本 `?v=...` |
| [tools/pull_board.py](../tools/pull_board.py) & [tools/rowing_analyzer.py](../tools/rowing_analyzer.py) | `pull_board.py` 切至 v2 JSON 控制面 + 72 B `BIN_HDR` + 精准补包 + `--sys`/`--flush`/`--boot-uf2`；`rowing_analyzer.py` 优先使用 `board_session.started_at` 作为训练发生时间 |

---

## 6. 分阶段实施路线与验收测试矩阵

### 6.1 分期实施（在 `dev` 分支按 3 步提交，每步保持全端可用）
- **Phase 2A（数据面 + JSON 控制面基座）**：升级 `fl_sess_hdr` v3 + `VER`/`STAT`/`LIST`/`SYS`/`TIME`/`FLUSH` JSON 化 + 72 B `BIN_HDR` + 前端/CLI 同步切换。
- **Phase 2B（可靠性与运维配置）**：`DUMP` 切片精准补包 + `WAKE` + `CFG`（含 A 区换页续写持久化）+ `LED` 夜间降亮。
- **Phase 2C（调试与免按键刷机）**：`SIM`（仅 `DEBUG`/DEV）+ `REBOOT CONFIRM` + `BOOT UF2 CONFIRM` + 补齐单测与 `USER_MANUAL.md`。

### 6.2 验收测试矩阵

| 类别 | 验证项 | 通过标准 |
| :--- | :--- | :--- |
| **双 Profile 编译** | `.\tools\dev.ps1 build -LogProfile coach` & `debug` + `verify` | 零警告；`zephyr.bin` 增量 < 5 KB；UF2 基址 `0x00031000` 校验通过 |
| **离线单测** | [tools/test_protocols.py](../tools/test_protocols.py) | 64 B `fl_sess_hdr` v3 解包、双态 `start_time` 回推、72 B `BIN_HDR`、缺失区间合并补包、JSON 契约断言全部通过 |
| **DEV 实板验证** | 1. 断电重启 → 先划 1 场 → 手机连入自动 `TIME` → `LIST`/`DUMP`<br>2. 停桨立即点 `FLUSH`<br>3. 模拟丢 3 个 `0x03` 包触发精准补包<br>4. `CFG led_dim 1` 并在 A 区写满换页后重启<br>5. 插 USB 点 `BOOT UF2 CONFIRM` | 1. JSON `started_at` 误差 < 3 s<br>2. `< 1.5 s` 刷盘完成且 `LIST` 立即可见<br>3. 仅补拉缺失区间且全场 CRC32 通过<br>4. 换页与断电后夜间降亮仍生效<br>5. 300 ms 后弹出 `NICENANO` UF2 盘符 |
| **安全互锁测试** | 模拟划船进行中（`live.active=true`）发 `FLUSH`/`CLEAR`/`REBOOT CONFIRM`/`BOOT UF2 CONFIRM` | 全部返回 `status=3 (EBUSY)`，三路 BLE 与 ANT+ 零丢包、零断连 |
