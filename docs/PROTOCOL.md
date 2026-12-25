# 设备协议（安卓 App 对接文档）

固件 v1.1.0 起支持 BLE 蓝牙配网 + 近场控制、局域网 HTTP API，家里没有
Home Assistant 服务器也能用安卓 App 添加设备、看状态、改设置。
有 HA 时 MQTT 上报照旧（见 README），三种通道互不影响。

固件 **v1.2.0** 适配 **v3.1 硬件**（12 颗状态 LED + INA180A2 电流采样，
见 §5），BLE / HTTP / MQTT / 云端协议与 v1.1.0 完全一致，App 无需改动；
`fw` 字段报 `"1.2.0"`。注意 v1.2.0 不要刷到旧 v3 板（电流公式不同，
见 §5），v3 板继续用 v1.1.0。

## 1. BLE（配网 + 近场控制）

设备常开广播，广播名 `BatterySwitch-XXXX`（XXXX = MAC 后 4 位十六进制大写），
广播里带下面的服务 UUID。App 扫描时按服务 UUID 或名字前缀过滤即可。
BLE 与 WiFi 共存，配完网不用断开蓝牙，近场看状态/改设置都能走 BLE。

- MTU：设备请求 517，App 连接后请协商大 MTU（Android `requestMtu(517)`）。
  状态/设置 JSON 都在一帧内发完（状态 <450 字节）。
- 写请求：普通 Write 即可；JSON 超过单帧时 Android 会自动走长写
  （prepare/execute write），设备端 NimBLE 栈透明处理，App 无需分片逻辑。
  配网 JSON 一般 <300 字节，大 MTU 下一帧写完。

### GATT 服务与特征

服务 UUID：`7A3B0001-4C5D-4E6F-8A9B-0C1D2E3F4A5B`

| 特征 | UUID 后缀 | 属性 | 说明 |
|---|---|---|---|
| provision | `7A3B0002-…` | Write | 配网 JSON，写入后存 NVS 并（重）连 WiFi |
| state | `7A3B0003-…` | Read + Notify | 紧凑状态 JSON，连接期间每 5 秒 notify |
| settings | `7A3B0004-…` | Read + Write + Notify | 设置 JSON；读/notify 不含密码，写为部分更新 |
| command | `7A3B0005-…` | Write | 命令 JSON |
| info | `7A3B0006-…` | Read + Notify | 设备信息；连接时、配网后、WiFi 状态变化时 notify |

（`…` = `4C5D-4E6F-8A9B-0C1D2E3F4A5B`）

### provision（写）

```json
{"ssid":"HomeWiFi","pass":"wifi密码","mqtt_host":"192.168.1.10","mqtt_port":1883,
 "mqtt_user":"","mqtt_pass":"","device_name":"battery-switch"}
```

除 `ssid` 外全部可选（不填的保持原值）。`mqtt_*` 没有 HA 服务器就不用填，
或填 `"mqtt_enabled":false`。写入后设备存 NVS、连接 WiFi，并通过 info
特征 notify 连接结果（`wifi:true` + `ip`）。App 应监听 info 确认配网成功，
超时（如 30 秒）未连上提示检查密码。

### state（读 + notify，每 5 秒）

```json
{"bat":[12.31,11.98,12.05,10.87,12.40],"adapter_v":12.02,"adapter_on":false,
 "charging":4,"highest":5,"charge_a":6.35,"discharge_a":2.41,"load_v":12.38,
 "charge_v":12.55,"mode":"charging","solar_today_wh":812.4,"load_today_wh":603.2,
 "scrap":[false,false,false,false,false]}
```

- `bat`：BAT1–BAT5 电压（V）；低于 2V 视为该路没接电池。
- `charging`：正在充电的组号 1–5，0 = 没在充；`highest`：电压最高组（实际供电组）。
- `mode`：`battery` / `charging` / `adapter` / `charging+adapter`。
- `scrap`：每组是否已标记待报废。

### settings（读/写）

读（密码永不回传，只给是否已设置）：

```json
{"ssid":"HomeWiFi","pass_set":true,"mqtt_host":"192.168.1.10","mqtt_port":1883,
 "mqtt_user":"","mqtt_pass_set":false,"mqtt_enabled":true,"device_name":"battery-switch",
 "adapter_on_v":10.5,"adapter_off_v":11.4,"full_v":12.6,"charge_min_v":9.0,"dwell_min":15,
 "cloud_enabled":true,"cloud_url":"https://bat.250886.xyz"}
```

写：同名字段的部分更新，只发改动的字段即可；`pass` / `mqtt_pass` 为明文字段名
（读时对应 `pass_set` / `mqtt_pass_set`）。改完立即生效并存 NVS，
设备通过 settings 特征 notify 更新后的完整设置（不含密码）。

阈值含义与钳制范围（超范围自动钳到边界）：

| 字段 | 默认 | 范围 | 含义 |
|---|---|---|---|
| `adapter_on_v` | 10.5 | 9.0–12.0 | 最高组低于此持续 60 秒 → 开适配器 |
| `adapter_off_v` | 11.4 | 10.0–13.0 | 任一组高于此持续 5 分钟 → 关适配器（须 > adapter_on_v，否则自动 +0.5） |
| `full_v` | 12.6 | 11.0–13.0 | 充满电压，充到换下一组 |
| `charge_min_v` | 9.0 | 8.0–11.0 | 低于此不充、报故障 |
| `dwell_min` | 15 | 1–120 | 每组充电最短保持分钟数 |

`device_name` 会清洗成小写字母/数字/连字符，用作 mDNS 名（`<device_name>.local`）。

### command（写）

```json
{"cmd":"clear_scrap","pack":3}   // 清除第 3 组待报废标记与计次
{"cmd":"clear_scrap_all"}        // 清除全部
{"cmd":"reboot"}                 // 重启
{"cmd":"factory_reset"}          // 清 WiFi+设置+电量+健康记录，重启进配网模式
```

### info（读 + notify）

```json
{"fw":"1.2.0","mac":"AA:BB:CC:DD:EE:FF","wifi":true,"ip":"192.168.1.50",
 "ssid":"HomeWiFi","name":"battery-switch",
 "device_id":"bat-aabbccddeeff","device_secret":"0123456789abcdef0123456789abcdef"}
```

未连 WiFi 时 `wifi:false`、`ip:""`。

## 2. 局域网 HTTP API

WiFi 连上后可用，地址 `http://<device_name>.local/`（默认
`http://battery-switch.local/`）或 info 里的 IP。无鉴权，仅限家庭局域网使用。

| 方法 | 路径 | 说明 |
|---|---|---|
| GET | `/api/state` | 完整状态 JSON（见下） |
| GET | `/api/settings` | 设置 JSON（同 BLE settings 读格式） |
| POST | `/api/settings` | 写设置，body 为 JSON 部分更新，返回 `{"ok":true}` |
| POST | `/api/cmd` | 命令 JSON（同 BLE command），返回 `{"ok":true}` |
| GET | `/` | 简单中文状态页（浏览器看，10 秒刷新） |

错误返回 HTTP 400 + `{"ok":false,"error":"..."}`。

### GET /api/state 结构

扁平字段与 MQTT 状态主题一致（`bat1_v`…`bat5_v`、`adapter_v`、`adapter_on`、
`charging_pack`、`highest_pack`、`charge_a`、`discharge_a`、`load_bus_v`、
`charge_bus_v`、`mode`、`faults`、`time_source`、`fw`、累计电量
`solar/load/adapter_total_kwh`、分期电量 `solar_today_wh` 等、
供电占比 `solar/adapter_share_{day,week,month,year}_pct`、
`scrap1`…`scrap5` 为字符串 `"true"/"false"` 供 HA 模板），外加两个嵌套结构：

```json
"energy": {
  "day":       {"solar_wh":812.4,"load_wh":603.2,"adapter_wh":0.0,"battery_wh":603.2,
                "solar_share_pct":100.0,"adapter_share_pct":0.0},
  "last_day":  { ... }, "week": { ... }, "last_week": { ... },
  "month":     { ... }, "last_month": { ... },
  "year":      { ... }, "last_year": { ... }
},
"health": [
  {"pack":1,"strikes":0,"scrap":false,"faults":0,"reason":""}, ...
]
```

`energy` 每期：`solar_wh` 发电量、`load_wh` 用电量、`adapter_wh` 适配器供电量、
`battery_wh` 电池供电量、`*_share_pct` 供电来源占比（分母 = 发电量 + 适配器供电量）。
周期：日 = 自然日，周 = ISO 周（周一至周日），月/年 = 自然月/年，
`last_*` 为上一个完整期。`health[].reason` 为最近一次计次原因
（`fast_fall` / `no_full` / `low_vs_peers` / `undervoltage`）。

## 3. 配网与重置流程

1. **首次上电**（无 NVS WiFi、无 config.h）：设备进配网模式，BLE 广播
   `BatterySwitch-XXXX`；充放电逻辑照常独立运行，不依赖网络。
2. App 扫到设备 → 连接 → 写 provision → 监听 info，`wifi:true` 即配网成功。
   之后 App 可走局域网 HTTP（mDNS/IP）或继续 BLE 近场控制。
3. **换路由器/忘密码**：长按开发板 BOOT 键 3 秒 → 清 WiFi 凭证重启进配网模式
   （阈值、电量、健康记录保留），App 重新配网即可。
4. **恢复出厂**：App 发 `factory_reset` 命令，全部清掉。
5. 设置优先级：NVS（App 写入）> `include/config.h`（编译期出厂默认）。
   BOOT 清 WiFi 后若 config.h 里有 SSID，重启会按出厂默认重连——
   用 App 配网的设备建议固件不带 config.h（官方产物即如此）。

## 4. 云端远程访问（bat.250886.xyz）

手机不在局域网时经云端看状态/改设置。本地模式（BLE/局域网/MQTT）不依赖云端，
`cloud_enabled`（默认开）可在设置里关，`cloud_url` 默认 `https://bat.250886.xyz`。

### 设备身份与认领

- `device_id` = `bat-` + MAC 12 位十六进制小写（如 `bat-aabbccddeeff`）。
- `device_secret` = 首次开机随机生成的 32 位十六进制，存 NVS，恢复出厂后重新生成。
- 两者只经 **BLE info 特征**和**局域网 `/api/state`** 暴露（近场才能读到）。
  App 配网/添加设备时读到后，把设备认领（claim）到用户云端账号；
  未认领前云端对设备请求回 403，设备安静重试等待认领。

### 设备 → 云端 API（设备主动请求，带身份头）

所有请求带头 `X-Device-Id`、`X-Device-Secret`。

| 方法 | 路径 | 周期 | 说明 |
|---|---|---|---|
| POST | `/api/device/state` | 60 秒 | body = 完整状态 JSON（同 `/api/state`，含 `date` 本地日期 `YYYY-MM-DD` 与今日发电/用电/适配器/电池 Wh，云端按日存历史；NTP 未同步时 `date:null`，云端跳过历史） |
| GET | `/api/device/commands` | 20 秒 | 拉待执行指令，未认领（403）时降为 60 秒 |
| POST | `/api/device/ack` | 执行后 | body `{"ids":[指令id,...]}` 确认已执行 |

指令格式（GET 响应）：

```json
{"commands":[
  {"id":123,"cmd":"set_settings","payload":{"adapter_on_v":10.8}},
  {"id":124,"cmd":"clear_scrap","pack":3},
  {"id":125,"cmd":"clear_scrap_all"},
  {"id":126,"cmd":"reboot"},
  {"id":127,"cmd":"factory_reset"}
]}
```

`set_settings` 的 `payload` 即设置 JSON 部分更新（同 BLE/局域网 settings 写格式）；
其余命令同 BLE command。设备执行后统一 ack 全部 id（执行失败也 ack 并打串口日志，
避免毒指令反复下发）。

> TLS 说明：设备端目前不校验证书（`setInsecure`），后续版本做证书固定。
> 局域网 HTTP API 无鉴权，仅限家庭网络；云端通道靠 device_secret 鉴权，
> secret 不要经 BLE/局域网之外的渠道传播。

## 5. v3.1 硬件：状态 LED 映射与电流采样（固件 v1.2.0）

本节是给 PCB 布局对接的硬件映射，App 协议不变（状态 JSON 字段同 v1.1.0，
`highest_pack` 即供电 LED 对应的组，`charging_pack` 即充电 LED 对应的组）。

### 74HC595 级联与 LED 映射

两颗 74HC595 级联，共用 DS/SHCP/STCP（GPIO5/6/7）：ESP32 DS → 595#1 DS，
595#1 Q7'（级联输出，pin 9）→ 595#2 DS。固件每次移位 16 位：先送
595#2 的字节（被后送的字节顶进 #2），再送 595#1 的字节，最后 STCP
锁存——继电器与 LED 同一帧更新，锁存前输出保持旧值。

12 颗 LED + 5 路继电器 + 1 路适配器 CTL = 18 路输出，两颗 595 只有
16 路，适配器/故障两颗 LED 改由空闲 GPIO 直驱（GPIO11/12 在开发板右侧、
靠近板子右下 LED 区；它们是 ADC2 脚，WiFi 开着时不能做模拟量，
做数字输出没问题）。GPIO13 保持空闲备用。

| 输出 | 接什么 | 亮的条件 |
|---|---|---|
| 595#1 Q0–Q4 | 继电器 K1–K5 线圈（经 ULN2803） | 高=吸合（一次至多一颗） |
| 595#1 Q5 | BAT4 充电 LED | BAT4 继电器吸合中 |
| 595#1 Q6 | BAT5 充电 LED | BAT5 继电器吸合中 |
| 595#1 Q7 | 适配器 CTL（直连 LTC4412） | 高=关、低=开 |
| 595#2 Q0–Q4 | BAT1–BAT5 供电 LED | 该组为电压最高组且适配器未实际供电 |
| 595#2 Q5–Q7 | BAT1–BAT3 充电 LED | 对应组继电器吸合中 |
| GPIO11 | 适配器 LED（直驱，高=亮） | 适配器实际供电（使能且电压 > 最高组 +0.2V） |
| GPIO12 | 故障 LED（直驱，高=亮） | 任一组待报废或 <`charge_min_v`（默认 9.0V）时 1Hz 闪烁 |

逻辑要点：

- 供电指示同一时刻只有一个来源：适配器实际供电 → 适配器 LED 亮、供电
  LED 全灭；否则最高组供电 LED 亮。适配器仅使能但电池电压更高时
  适配器 LED 不亮（此时电池在供）。无电池接入时供电 LED 全灭。
- 充电 LED 跟继电器触点实况：换组先断后合的 100ms 死区内全灭。
- 故障 LED 闪烁周期 1 秒（500ms 亮 / 500ms 灭）；无故障灭。
- LED 随主循环更新，状态变化时才移位，不影响继电器/采样时序。

### 电流采样：INA180A2 + 分流电阻

v3.1 用 INA180A2（增益 50V/V）替代 ACS712，ADC 引脚不变
（充电 GPIO2、放电 GPIO4）。单向输出，0A 时 0V，无 2.5V 零点偏移：

| 通道 | 分流电阻 | Vout | 固件公式 |
|---|---|---|---|
| 充电 | 5mΩ | `I × 0.005 × 50 = I × 0.25 V/A`（8A→2.0V） | `I_charge = V / 0.25` |
| 放电 | 10mΩ | `I × 0.010 × 50 = I × 0.5 V/A`（2.5A→1.25V） | `I_discharge = V / 0.5` |

小于 0.05A 记 0（失调/零点噪声死区）。状态 JSON 的 `charge_a` /
`discharge_a` 字段含义不变，只是换了传感器。

### 与旧 v3 板的兼容性

v1.2.0 只用于 v3.1 硬件。刷到 v3 板上继电器/适配器控制与 LED 位都无害
（16 位移位后落在单颗 595 里的仍是继电器字节，GPIO11/12 是空脚），
但电流公式不对：ACS712 零点 2.5V 会被读成充电 10A / 放电 5A 假电流，
充电判据与电量统计全错。v3 板继续用 v1.1.0，不要升级到 v1.2.0。
