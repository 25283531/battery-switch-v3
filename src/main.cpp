// battery-switch-v3 固件 v1.3.0（ESP32-S3 Super Mini）
// v1.3.0：适配 v3.1 硬件——单颗 74HC595（8 位移位，同 v1.1.0），仅 2 颗状态
//         LED：Q5 = 适配器电源灯，Q6 = 充电灯（任一组充电中）；电流采样
//         INA180A2 + 分流电阻（同 v1.2.0 系数）。
//         【注意】v1.3.0 只用于 v3.1 板（INA180）：旧 v3 板的 ACS712 零点 2.5V
//         会被读成充电 10A / 放电 5A 的假电流，充电逻辑与电量统计全错，
//         不要刷到 v3 板（v3 板继续用 v1.1.0）。
//         v1.2.0（第二颗 595 级联 + 12 颗 LED）对应硬件方案已取消、从未制板，
//         被 v1.3.0 取代，不要再用。
// v1.1.0：BLE 蓝牙配网 + 近场控制、局域网 HTTP API、设置存 NVS（App 可改阈值），
//         无 Home Assistant 的家庭也能用安卓 App；协议见 docs/PROTOCOL.md。
//
// 硬件：5 组 3 串三元锂 + 1 路 12V 适配器，充放电分母线。
//   放电：每路 LTC4412 理想二极管并联，电压最高自动供电，固件不切换、无断电空档。
//   充电：太阳能控制器 → CHARGE_BUS → 5 颗 SRA 继电器选一组充，一次只吸合一颗。
//   适配器：理想二极管挂 LOAD_BUS，595 Q7 控制 LTC4412 CTL（高=关，低=开，
//           悬空默认导通，所以冷启动不死锁，见 docs/DESIGN-v3.md §4）。
// 旧 v2 的继电器轮换放电、同组又充又放逻辑已删除，不再实现。
//
// 引脚（DESIGN-v3.md §3）：
//   GPIO1  V_BAT_ADC  CD74HC4051 公共端（ADC1）
//   GPIO2  A_CHARGE   INA180A2 充电电流（ADC1，5mΩ 分流，0.25V/A）
//   GPIO4  A_DISCHARGE INA180A2 放电电流（ADC1，10mΩ 分流，0.5V/A）
//   GPIO5/6/7         74HC595 DS / SHCP / STCP（单颗，8 位移位）
//   GPIO8/9/10        CD74HC4051 S0 / S1 / S2
//   GPIO3 strapping 脚不用；GPIO11/12/13 空闲；GPIO48 板载 RGB 灯不碰；B+ 不接。
// 4051 通道：A0-A4 = BAT1-BAT5，A5 = 适配器电压，A6 = LOAD_BUS，A7 = CHARGE_BUS。
// 595 输出：Q0-Q4 = 继电器 K1-K5 线圈（经 ULN2803，高=吸合），
//           Q5 = 适配器 LED（高=亮），Q6 = 充电 LED（高=亮），
//           Q7 = 适配器 CTL（直连，高=关、低=开）。
//           每次移位 8 位、STCP 锁存，继电器与 LED 同一帧更新，
//           锁存前输出不变，不会抖继电器。

#include <Arduino.h>
#include <ArduinoJson.h>
#include <ESPmDNS.h>
#include <HTTPClient.h>
#include <WiFiClientSecure.h>
#include <Preferences.h>
#include <PubSubClient.h>
#include <WiFi.h>
#include <time.h>

#include "ble_service.h"
#include "energy_stats.h"
#include "http_api.h"
#include "pack_health.h"
#include "settings.h"

static const char* kFwVersion = "1.3.0";

// ---------- 引脚 ----------
static const int PIN_V_BAT_ADC   = 1;
static const int PIN_A_CHARGE    = 2;
static const int PIN_A_DISCHARGE = 4;
static const int PIN_595_DS      = 5;
static const int PIN_595_SHCP    = 6;
static const int PIN_595_STCP    = 7;
static const int PIN_MUX_S0      = 8;
static const int PIN_MUX_S1      = 9;
static const int PIN_MUX_S2      = 10;
static const int PIN_BOOT_BUTTON = 0;   // Super Mini 板载 BOOT 键，长按 3 秒清 WiFi 配网

static const int PACK_COUNT = 5;

// ---------- 阈值（DESIGN-v3.md §7 默认值，存 NVS，App 可改、立即生效） ----------
// adapter_on_v=10.5 adapter_off_v=11.4 full_v=12.6 charge_min_v=9.0 dwell_min=15
static const float V_EMPTY         = 2.0f;   // 低于此视为该路没接电池
static const float V_SOLAR_PRESENT = 10.5f;  // CHARGE_BUS 高于此视为有太阳能
static const float I_CHARGE_OK     = 1.0f;   // 充电电流 >1A 视为真在充
static const float I_CHARGE_MIN    = 0.5f;   // <0.5A 持续 10min 退出充电
static const float V_SWITCH_LEAD   = 0.5f;   // 充电组追上第二低组 +0.5V 可提前换组

static const uint32_t T_ADAPTER_ON_MS   = 60UL * 1000;        // 60 秒
static const uint32_t T_ADAPTER_OFF_MS  = 5UL * 60 * 1000;    // 5 分钟
static const uint32_t T_LOW_CURRENT_MS  = 3UL * 60 * 1000;    // 低电流退出 3 分钟
static const uint32_t T_REENTRY_WAIT_MS = 10UL * 60 * 1000;   // 低电流退出后冷却 10 分钟再试
static const uint32_t T_RELAY_DEAD_MS   = 100;                // 换组死区：先断后合
static const uint32_t T_RELAY_SETTLE_MS = 200;                // 吸合后等触点稳再信电流读数
static const uint32_t T_CYCLE_MS        = 5000;               // 采样/决策周期
static const uint32_t T_MQTT_PUBLISH_MS = 60UL * 1000;        // MQTT 上报周期

// 分压 100k+20k，倍率 6.0（v2 是 5.7 且疑似没乘，这次别再错）
static const float DIVIDER_RATIO = 6.0f;
// 电流采样（v3.1）：INA180A2（增益 50V/V）+ 分流电阻，单向、0A 输出 0V
// （没有 ACS712 的 2.5V 零点偏移）。Vout = I × Rshunt × 50：
//   充电 5mΩ  → 0.25V/A（8A→2.0V）；放电 10mΩ → 0.5V/A（2.5A→1.25V）。
// I = Vout / (V/A)。INA180 小失调与 ADC 零点噪声用死区兜底：<0.05A 记 0，
// 免得电量积分累出假电量；真实涓流 <0.05A 本来也不在充电判据量级内。
static const float INA180_GAIN            = 50.0f;    // INA180A2
static const float CHARGE_SHUNT_OHM       = 0.005f;   // 充电分流 5mΩ
static const float DISCHARGE_SHUNT_OHM    = 0.010f;   // 放电分流 10mΩ
static const float CHARGE_V_PER_A    = INA180_GAIN * CHARGE_SHUNT_OHM;     // 0.25
static const float DISCHARGE_V_PER_A = INA180_GAIN * DISCHARGE_SHUNT_OHM;  // 0.5
static const float I_DEADBAND_A      = 0.05f;  // 小于此记 0（零点噪声死区）

// ---------- 状态 ----------
struct Measurements {
  float bat[PACK_COUNT];   // BAT1-BAT5 电压
  float adapterV;          // 适配器输入电压
  float loadBusV;          // LOAD_BUS
  float chargeBusV;        // CHARGE_BUS
  float chargeA;           // 充电电流
  float dischargeA;        // 放电电流
};
static Measurements g_m = {};

static bool     g_adapterOn      = true;   // 冷启动默认导通，setup 里先移出安全态
static int      g_chargingPack   = 0;      // 0=没在充，1-5=正在充的组号
static int      g_pendingPack    = -1;     // 死区等待中要吸合的组（-1=无）
static uint32_t g_pendingAtMs    = 0;      // 到点吸合 pending 组
static uint32_t g_relayOnSinceMs = 0;      // 当前继电器吸合时刻
static uint32_t g_chargeStartMs  = 0;      // 当前充电组开始时刻（dwell 计时）
static uint32_t g_lowSinceMs     = 0;      // 最高组 <10.5V 起始（0=未计时）
static uint32_t g_highSinceMs    = 0;      // 任一组 >11.4V 起始
static uint32_t g_lowCurrentSinceMs = 0;   // 充电电流 <0.5A 起始
static uint32_t g_chargeInhibitUntilMs = 0; // 低电流退出后的冷却截止
static bool     g_bootDecided    = false;  // 开机首次适配器决策已做

static EnergyStats g_energy;   // 电量统计（日/周/月/年，NVS 持久化）
static PackHealth  g_health;   // 电池报废预警（计次/待报废标记，NVS 持久化）
static SettingsStore g_settingsStore;  // 设置（NVS，优先于 config.h 出厂默认）
static BleService g_ble;               // BLE 配网 + 近场控制
static HttpApi g_http;                 // 局域网 HTTP API
static String g_bleName;               // BatterySwitch-XXXX
static bool g_wifiWasConnected = false;
static bool g_httpStarted = false;
static bool g_bleWasConnected = false;
static const Settings& cfg() { return g_settingsStore.get(); }

// ---------- 74HC595 输出（单颗，v3.1 两颗 LED） ----------
// bit0-4 = K1-K5 线圈（经 ULN2803，高=吸合），bit5 = 适配器 LED（高=亮），
// bit6 = 充电 LED（高=亮），bit7 = 适配器 CTL（1=关，0=开）。
// 每次移位 8 位、STCP 锁存，继电器与 LED 同一帧更新，锁存前输出保持旧值，
// 不抖继电器。
static uint8_t g_595Byte = 0x00;  // 全 0 = 继电器全断、LED 全灭、适配器开（安全态）
static bool g_outputsValid = false;  // 上电首次 applyOutputs 前为 false

static float highestVoltage();  // 前向声明（定义在电池组判断段）

// 适配器是否实际在供电：使能且电压明显高于最高电池组（理想二极管由它导通）。
// 与电量统计的归属判据一致（energy update 用同一个函数）。
static bool adapterSupplying() {
  return g_adapterOn && g_m.adapterV > highestVoltage() + 0.2f;
}

// LED 逻辑（v3.1 仅 2 颗）：
//   适配器 LED（Q5）：适配器实际供电时亮（仅使能但电池电压更高时不亮，
//                     此时实际是电池组在供）。
//   充电 LED（Q6）：任一组充电继电器吸合时亮；跟继电器触点实况，
//                   换组先断后合的 100ms 死区内灭。
static uint8_t computeOutputs() {
  uint8_t b = 0;
  if (g_chargingPack >= 1 && g_chargingPack <= PACK_COUNT) {
    b |= (uint8_t)(1u << (g_chargingPack - 1));  // 继电器线圈
    b |= 0x40;                                   // Q6 充电 LED
  }
  if (adapterSupplying()) b |= 0x20;  // Q5 适配器 LED
  if (!g_adapterOn) b |= 0x80;        // Q7 高 = 适配器关；低 = 开
  return b;
}

// 统一生成并锁存全部输出（继电器 + 2 颗 LED），保证绝不同时吸合两颗继电器。
// 继电器/适配器状态变化时调用（强制移位）；LED 变化走 serviceOutputs 按需调用。
static void applyOutputs() {
  uint8_t b = computeOutputs();
  // 互锁断言：继电器位至多一个为 1
  uint8_t relayBits = b & 0x1F;
  assert((relayBits & (relayBits - 1)) == 0);
  g_595Byte = b;
  g_outputsValid = true;
  digitalWrite(PIN_595_STCP, LOW);
  shiftOut(PIN_595_DS, PIN_595_SHCP, MSBFIRST, b);
  digitalWrite(PIN_595_STCP, HIGH);
}

// 主循环每轮调用：期望输出与已输出不一致时才移位（采样后适配器供电状态
// 变化等在这里生效），状态没变不打扰 595。
static void serviceOutputs() {
  if (!g_outputsValid || computeOutputs() != g_595Byte) applyOutputs();
}

// ---------- 采样 ----------
// 4051 切通道 → 等 10ms → 丢首采 → 10 次平均（分压输出阻抗约 16.7kΩ，不等稳读数乱跳）
static float readMuxVoltage(int channel) {
  digitalWrite(PIN_MUX_S0, (channel & 0x1) ? HIGH : LOW);
  digitalWrite(PIN_MUX_S1, (channel & 0x2) ? HIGH : LOW);
  digitalWrite(PIN_MUX_S2, (channel & 0x4) ? HIGH : LOW);
  delay(10);
  (void)analogReadMilliVolts(PIN_V_BAT_ADC);  // 丢弃第一次
  uint32_t sumMv = 0;
  for (int i = 0; i < 10; i++) sumMv += analogReadMilliVolts(PIN_V_BAT_ADC);
  float vadc = (sumMv / 10.0f) / 1000.0f;
  return vadc * DIVIDER_RATIO;
}

// INA180A2 单向输出：0A→0V，I = V / (V/A)；负值不可能出现（钳到 0），
// 小于死区记 0（零点噪声/失调）。
static float readCurrent(int pin, float vPerA) {
  uint32_t sumMv = 0;
  for (int i = 0; i < 20; i++) sumMv += analogReadMilliVolts(pin);
  float v = (sumMv / 20.0f) / 1000.0f;
  float a = v / vPerA;
  return a < I_DEADBAND_A ? 0.0f : a;
}

static void sampleAll() {
  for (int i = 0; i < PACK_COUNT; i++) g_m.bat[i] = readMuxVoltage(i);  // A0-A4
  g_m.adapterV   = readMuxVoltage(5);  // A5
  g_m.loadBusV   = readMuxVoltage(6);  // A6
  g_m.chargeBusV = readMuxVoltage(7);  // A7
  g_m.chargeA    = readCurrent(PIN_A_CHARGE, CHARGE_V_PER_A);
  g_m.dischargeA = readCurrent(PIN_A_DISCHARGE, DISCHARGE_V_PER_A);
}

// ---------- 电池组判断 ----------
static bool packConnected(int i) { return g_m.bat[i] >= V_EMPTY && g_m.bat[i] <= 13.5f; }  // >13.5V=接线异常/误接适配器，不参与判断
static bool packFault(int i)     { return packConnected(i) && g_m.bat[i] < cfg().chargeMinV; }
// 待报废的组退出充电选择（不再继续"煮"坏电池；放电是硬件行为，不受影响）
static bool packEligible(int i)  { return g_m.bat[i] >= cfg().chargeMinV && g_m.bat[i] < cfg().fullV && !g_health.isScrap(i); }

static int highestPack() {  // 放电实际由理想二极管自动选最高组，这里只用于上报/适配器逻辑
  int best = 0;
  float bestV = -1;
  for (int i = 0; i < PACK_COUNT; i++) {
    if (packConnected(i) && g_m.bat[i] > bestV) { bestV = g_m.bat[i]; best = i + 1; }
  }
  return best;
}

static float highestVoltage() {
  int p = highestPack();
  return p ? g_m.bat[p - 1] : 0.0f;
}

// 最低且可充的组（excludePack 为要排除的组号，0=不排除）；无则返回 0
static int lowestEligiblePack(int excludePack) {
  int best = 0;
  float bestV = 1e9f;
  for (int i = 0; i < PACK_COUNT; i++) {
    if (i + 1 == excludePack) continue;
    if (packEligible(i) && g_m.bat[i] < bestV) { bestV = g_m.bat[i]; best = i + 1; }
  }
  return best;
}

// 第二低的可充组电压（判断充电组是否已追上）；没有第二组返回大数
static float secondLowestEligibleVoltage(int excludePack) {
  float bestV = 1e9f;
  for (int i = 0; i < PACK_COUNT; i++) {
    if (i + 1 == excludePack) continue;
    if (packEligible(i) && g_m.bat[i] < bestV) bestV = g_m.bat[i];
  }
  return bestV;
}

// ---------- 充电继电器切换（先断、死区 100ms、再合，非阻塞） ----------
static void requestChargePack(int pack, uint32_t now) {
  if (pack == g_chargingPack && g_pendingPack < 0) return;
  if (g_chargingPack > 0) {
    int cur = g_chargingPack - 1;
    g_health.onChargeEnd(cur, g_m.bat[cur] >= cfg().fullV, g_m.bat);
  }
  g_chargingPack = 0;               // 先全部断开
  g_pendingPack = pack;             // 0 表示只断不开
  g_pendingAtMs = now + T_RELAY_DEAD_MS;
  applyOutputs();
}

static void servicePendingRelay(uint32_t now) {
  if (g_pendingPack < 0) return;
  if ((int32_t)(now - g_pendingAtMs) < 0) return;
  g_chargingPack = g_pendingPack;
  g_pendingPack = -1;
  if (g_chargingPack > 0) {
    g_relayOnSinceMs = now;
    g_chargeStartMs = now;
    g_lowCurrentSinceMs = 0;
    g_health.onChargeStart(g_chargingPack - 1, g_m.bat[g_chargingPack - 1]);
  }
  applyOutputs();
}

// ---------- 适配器逻辑（迟滞 + 持续时间） ----------
static void adapterLogic(uint32_t now) {
  float hi = highestVoltage();
  bool anyHigh = false;
  for (int i = 0; i < PACK_COUNT; i++) if (packConnected(i) && g_m.bat[i] > cfg().adapterOffV) anyHigh = true;

  if (!g_bootDecided) {
    // 开机首次决策：已读完全部电压。电池健康（最高组 >11.4V）立即关适配器，
    // 否则保持冷启动默认导通，之后走迟滞计时。
    g_bootDecided = true;
    g_adapterOn = !(hi > cfg().adapterOffV);
    applyOutputs();
    return;
  }

  if (!g_adapterOn) {
    if (hi < cfg().adapterOnV) {
      if (g_lowSinceMs == 0) g_lowSinceMs = now;
      if (now - g_lowSinceMs >= T_ADAPTER_ON_MS) {
        g_adapterOn = true;
        g_lowSinceMs = 0;
        applyOutputs();
      }
    } else {
      g_lowSinceMs = 0;
    }
  } else {
    if (anyHigh) {
      if (g_highSinceMs == 0) g_highSinceMs = now;
      if (now - g_highSinceMs >= T_ADAPTER_OFF_MS) {
        g_adapterOn = false;
        g_highSinceMs = 0;
        applyOutputs();
      }
    } else {
      g_highSinceMs = 0;
    }
  }
}

// ---------- 充电逻辑 ----------
static void chargeLogic(uint32_t now) {
  // 太阳能判据修正（2027-01-02 实机：夜间继电器吸合后充电母线被电池电压顶住，
  // 母线11.32V>10.5V误判有太阳能、电流-0.16A仍循环吸合）。
  // 进入充电要求母线高于目标组+0.3V；充电中以电流为准，无电流/负电流退出。
  bool solarPresent = g_m.chargeBusV > V_SOLAR_PRESENT;
  if (g_chargingPack == 0 && solarPresent) {
    int t = lowestEligiblePack(0);
    if (t > 0 && g_m.chargeBusV < g_m.bat[t - 1] + 0.3f) solarPresent = false;
  }

  if (g_chargingPack == 0 && g_pendingPack < 0) {
    // 没在充：有太阳能、过了冷却期、且有可充的组 → 选最低组开充
    if (solarPresent && (int32_t)(now - g_chargeInhibitUntilMs) >= 0) {
      int target = lowestEligiblePack(0);
      if (target > 0) requestChargePack(target, now);
    }
    return;
  }
  if (g_chargingPack == 0) return;  // 死区等待中

  int cur = g_chargingPack - 1;
  uint32_t dwell = now - g_chargeStartMs;

  // 当前组故障（<9.0V 或被拔掉）：立即停充该组，换别的组或全停
  if (!packConnected(cur) || packFault(cur)) {
    int next = lowestEligiblePack(g_chargingPack);
    requestChargePack(next, now);
    return;
  }
  // 充满：换下一组（不受 dwell 限制）
  if (g_m.bat[cur] >= cfg().fullV) {
    int next = lowestEligiblePack(g_chargingPack);
    requestChargePack(next, now);
    return;
  }
  // 太阳能没了（母线电压塌了）：全停
  if (!solarPresent) {
    requestChargePack(0, now);
    return;
  }
  // 负电流（电池往控制器倒灌）立即退出；电流太小持续3分钟退出并冷却
  if (now - g_relayOnSinceMs >= T_RELAY_SETTLE_MS && g_m.chargeA < -0.05f) {
    requestChargePack(0, now);
    g_chargeInhibitUntilMs = now + T_REENTRY_WAIT_MS;
    return;
  }
  if (now - g_relayOnSinceMs >= T_RELAY_SETTLE_MS) {
    if (g_m.chargeA < 0.2f) {
      if (g_lowCurrentSinceMs == 0) g_lowCurrentSinceMs = now;
      if (now - g_lowCurrentSinceMs >= T_LOW_CURRENT_MS) {
        requestChargePack(0, now);
        g_chargeInhibitUntilMs = now + T_REENTRY_WAIT_MS;
        g_lowCurrentSinceMs = 0;
        return;
      }
    } else {
      g_lowCurrentSinceMs = 0;
    }
  }
  // 保持满 15 分钟且已追上第二低组 +0.5V：提前换组，让电量更均衡
  if (dwell >= (uint32_t)cfg().dwellMin * 60UL * 1000UL) {
    float second = secondLowestEligibleVoltage(g_chargingPack);
    if (second < 1e8f && g_m.bat[cur] >= second + V_SWITCH_LEAD) {
      int next = lowestEligiblePack(g_chargingPack);
      if (next > 0) requestChargePack(next, now);
    }
  }
}

static const char* modeString();  // 前向声明（定义在上报段）

// ---------- JSON 构建 / 设置与命令处理（BLE、HTTP、MQTT 共用，协议见 docs/PROTOCOL.md） ----------
static String macString() {
  uint64_t mac = ESP.getEfuseMac();
  char buf[18];
  snprintf(buf, sizeof(buf), "%02X:%02X:%02X:%02X:%02X:%02X",
           (unsigned)(mac >> 40) & 0xFF, (unsigned)(mac >> 32) & 0xFF,
           (unsigned)(mac >> 24) & 0xFF, (unsigned)(mac >> 16) & 0xFF,
           (unsigned)(mac >> 8) & 0xFF, (unsigned)mac & 0xFF);
  return String(buf);
}

// 云端设备身份：device_id = "bat-" + MAC 12 位十六进制；secret 见 settings（NVS）
static String deviceId() {
  String mac = macString();
  mac.replace(":", "");
  mac.toLowerCase();
  return "bat-" + mac;
}

static bool wifiConfigured() { return cfg().wifiSsid.length() > 0; }
static bool mqttConfigured() { return cfg().mqttEnabled && cfg().mqttHost.length() > 0; }

static String buildInfoJson() {
  JsonDocument doc;
  doc["fw"] = kFwVersion;
  doc["device_id"] = deviceId();
  doc["device_secret"] = cfg().deviceSecret;  // 仅局域网/BLE 暴露；云端上报时后端忽略
  // 本地日期（云端按日存历史用）；NTP 未同步为 null，后端跳过历史记录
  time_t nowT = time(nullptr);
  if (nowT > 1700000000) {
    struct tm tmv;
    localtime_r(&nowT, &tmv);
    char dateBuf[11];
    strftime(dateBuf, sizeof(dateBuf), "%Y-%m-%d", &tmv);
    doc["date"] = dateBuf;
  } else {
    doc["date"] = nullptr;
  }
  doc["mac"] = macString();
  bool wifi = WiFi.status() == WL_CONNECTED;
  doc["wifi"] = wifi;
  doc["ip"] = wifi ? WiFi.localIP().toString() : String("");
  doc["ssid"] = cfg().wifiSsid;
  doc["name"] = cfg().deviceName;
  doc["device_id"] = deviceId();
  doc["device_secret"] = cfg().deviceSecret;  // 仅 BLE 近场暴露，App 认领云端账号用
  String out;
  serializeJson(doc, out);
  return out;
}

// BLE 紧凑状态（<450 字节，5 秒 notify 一次）
static String buildBleStateJson() {
  JsonDocument doc;
  JsonArray bat = doc["bat"].to<JsonArray>();
  for (int i = 0; i < PACK_COUNT; i++) bat.add(roundf(g_m.bat[i] * 100) / 100.0f);
  doc["adapter_v"] = roundf(g_m.adapterV * 100) / 100.0f;
  doc["adapter_on"] = g_adapterOn;
  doc["charging"] = g_chargingPack;
  doc["highest"] = highestPack();
  doc["charge_a"] = roundf(g_m.chargeA * 100) / 100.0f;
  doc["discharge_a"] = roundf(g_m.dischargeA * 100) / 100.0f;
  doc["load_v"] = roundf(g_m.loadBusV * 100) / 100.0f;
  doc["charge_v"] = roundf(g_m.chargeBusV * 100) / 100.0f;
  doc["mode"] = modeString();
  const EnergySnapshot& e = g_energy.snapshot();
  doc["solar_today_wh"] = roundf(e.day.solarWh * 10) / 10.0f;
  doc["load_today_wh"] = roundf(e.day.loadWh * 10) / 10.0f;
  JsonArray scrap = doc["scrap"].to<JsonArray>();
  for (int i = 0; i < PACK_COUNT; i++) scrap.add(g_health.isScrap(i));
  String out;
  serializeJson(doc, out);
  return out;
}

static void addPeriod(JsonObject obj, const PeriodAgg& p) {
  obj["solar_wh"] = round(p.solarWh * 10) / 10.0;
  obj["load_wh"] = round(p.loadWh * 10) / 10.0;
  obj["adapter_wh"] = round(p.adapterWh * 10) / 10.0;
  obj["battery_wh"] = round(p.batteryWh * 10) / 10.0;
  obj["solar_share_pct"] = roundf(EnergyStats::solarSharePct(p) * 10) / 10.0f;
  obj["adapter_share_pct"] = roundf(EnergyStats::adapterSharePct(p) * 10) / 10.0f;
}

// 完整状态：MQTT 上报与 GET /api/state 共用（扁平字段供 HA 模板，energy 嵌套供 App）
static String buildFullStateJson() {
  JsonDocument doc;
  for (int i = 0; i < PACK_COUNT; i++) {
    char key[10];
    snprintf(key, sizeof(key), "bat%d_v", i + 1);
    doc[key] = roundf(g_m.bat[i] * 100) / 100.0f;
    snprintf(key, sizeof(key), "scrap%d", i + 1);
    doc[key] = g_health.isScrap(i) ? "true" : "false";  // HA binary_sensor 模板按字符串匹配
  }
  doc["adapter_v"] = roundf(g_m.adapterV * 100) / 100.0f;
  doc["adapter_on"] = g_adapterOn;
  doc["charging_pack"] = g_chargingPack;
  doc["highest_pack"] = highestPack();
  doc["charge_a"] = roundf(g_m.chargeA * 100) / 100.0f;
  doc["discharge_a"] = roundf(g_m.dischargeA * 100) / 100.0f;
  doc["load_bus_v"] = roundf(g_m.loadBusV * 100) / 100.0f;
  doc["charge_bus_v"] = roundf(g_m.chargeBusV * 100) / 100.0f;
  doc["mode"] = modeString();
  // App 统一按 BLE 精简格式解析（bat 数组等），局域网/云端全量 JSON 补齐别名字段，
  // 否则 App 切到局域网通道时电池组显示"没有电池数据"（2027-01-02 实机复现）。
  JsonArray batArr = doc["bat"].to<JsonArray>();
  for (int i = 0; i < PACK_COUNT; i++) batArr.add(roundf(g_m.bat[i] * 100) / 100.0f);
  JsonArray scrapArr = doc["scrap"].to<JsonArray>();
  for (int i = 0; i < PACK_COUNT; i++) scrapArr.add(g_health.isScrap(i));
  doc["charging"] = g_chargingPack;
  doc["highest"] = highestPack();
  doc["load_v"] = roundf(g_m.loadBusV * 100) / 100.0f;
  doc["charge_v"] = roundf(g_m.chargeBusV * 100) / 100.0f;
  String faults;
  for (int i = 0; i < PACK_COUNT; i++) {
    if (packFault(i)) {
      if (faults.length()) faults += ",";
      faults += "BAT";
      faults += String(i + 1);
    }
  }
  doc["faults"] = faults;
  const EnergySnapshot& e = g_energy.snapshot();
  doc["time_source"] = e.timeValid ? "ntp" : "none";
  doc["fw"] = kFwVersion;
  doc["solar_total_kwh"] = round(e.solarTotalWh) / 1000.0;
  doc["load_total_kwh"] = round(e.loadTotalWh) / 1000.0;
  doc["adapter_total_kwh"] = round(e.adapterTotalWh) / 1000.0;
  doc["solar_today_wh"] = round(e.day.solarWh * 10) / 10.0;
  doc["load_today_wh"] = round(e.day.loadWh * 10) / 10.0;
  doc["adapter_today_wh"] = round(e.day.adapterWh * 10) / 10.0;
  doc["battery_today_wh"] = round(e.day.batteryWh * 10) / 10.0;
  doc["solar_yesterday_wh"] = round(e.lastDay.solarWh * 10) / 10.0;
  doc["load_yesterday_wh"] = round(e.lastDay.loadWh * 10) / 10.0;
  doc["solar_week_wh"] = round(e.week.solarWh * 10) / 10.0;
  doc["load_week_wh"] = round(e.week.loadWh * 10) / 10.0;
  doc["solar_month_wh"] = round(e.month.solarWh * 10) / 10.0;
  doc["load_month_wh"] = round(e.month.loadWh * 10) / 10.0;
  doc["solar_year_wh"] = round(e.year.solarWh * 10) / 10.0;
  doc["load_year_wh"] = round(e.year.loadWh * 10) / 10.0;
  doc["solar_share_day_pct"] = roundf(EnergyStats::solarSharePct(e.day) * 10) / 10.0f;
  doc["adapter_share_day_pct"] = roundf(EnergyStats::adapterSharePct(e.day) * 10) / 10.0f;
  doc["solar_share_week_pct"] = roundf(EnergyStats::solarSharePct(e.week) * 10) / 10.0f;
  doc["adapter_share_week_pct"] = roundf(EnergyStats::adapterSharePct(e.week) * 10) / 10.0f;
  doc["solar_share_month_pct"] = roundf(EnergyStats::solarSharePct(e.month) * 10) / 10.0f;
  doc["adapter_share_month_pct"] = roundf(EnergyStats::adapterSharePct(e.month) * 10) / 10.0f;
  doc["solar_share_year_pct"] = roundf(EnergyStats::solarSharePct(e.year) * 10) / 10.0f;
  doc["adapter_share_year_pct"] = roundf(EnergyStats::adapterSharePct(e.year) * 10) / 10.0f;
  JsonObject energy = doc["energy"].to<JsonObject>();
  addPeriod(energy["day"].to<JsonObject>(), e.day);
  addPeriod(energy["last_day"].to<JsonObject>(), e.lastDay);
  addPeriod(energy["week"].to<JsonObject>(), e.week);
  addPeriod(energy["last_week"].to<JsonObject>(), e.lastWeek);
  addPeriod(energy["month"].to<JsonObject>(), e.month);
  addPeriod(energy["last_month"].to<JsonObject>(), e.lastMonth);
  addPeriod(energy["year"].to<JsonObject>(), e.year);
  addPeriod(energy["last_year"].to<JsonObject>(), e.lastYear);
  JsonArray health = doc["health"].to<JsonArray>();
  for (int i = 0; i < PACK_COUNT; i++) {
    const PackHealthInfo& h = g_health.info(i);
    JsonObject o = health.add<JsonObject>();
    o["pack"] = i + 1;
    o["strikes"] = h.strikes;
    o["scrap"] = h.scrap;
    o["faults"] = h.faultCount;
    o["reason"] = h.reason;
  }
  String out;
  serializeJson(doc, out);
  return out;
}

// 设置 JSON（读）：密码永不回传，只给 pass_set 标记
static String buildSettingsJson() {
  JsonDocument doc;
  doc["ssid"] = cfg().wifiSsid;
  doc["pass_set"] = cfg().wifiPass.length() > 0;
  doc["mqtt_host"] = cfg().mqttHost;
  doc["mqtt_port"] = cfg().mqttPort;
  doc["mqtt_user"] = cfg().mqttUser;
  doc["mqtt_pass_set"] = cfg().mqttPass.length() > 0;
  doc["mqtt_enabled"] = cfg().mqttEnabled;
  doc["device_name"] = cfg().deviceName;
  doc["adapter_on_v"] = cfg().adapterOnV;
  doc["adapter_off_v"] = cfg().adapterOffV;
  doc["full_v"] = cfg().fullV;
  doc["charge_min_v"] = cfg().chargeMinV;
  doc["dwell_min"] = cfg().dwellMin;
  doc["cloud_enabled"] = cfg().cloudEnabled;
  doc["cloud_url"] = cfg().cloudUrl;
  String out;
  serializeJson(doc, out);
  return out;
}

static void startWifi();  // 前向声明（定义在网络服务段）

// 应用设置 JSON（BLE 设置特征 / HTTP POST /api/settings / BLE 配网共用）。
// 字段全部可选，只更新出现的；阈值做合理范围钳制。isProvision 时 ssid 必填。
static bool applySettingsJson(const String& body, String& err, bool isProvision) {
  JsonDocument doc;
  if (deserializeJson(doc, body) != DeserializationError::Ok || !doc.is<JsonObject>()) {
    err = "invalid json";
    return false;
  }
  Settings& s = g_settingsStore.get();
  bool wifiChanged = false;
  bool nameChanged = false;
  if (doc["ssid"].is<const char*>()) {
    s.wifiSsid = doc["ssid"].as<String>();
    wifiChanged = true;
  } else if (isProvision) {
    err = "ssid required";
    return false;
  }
  if (doc["pass"].is<const char*>()) { s.wifiPass = doc["pass"].as<String>(); wifiChanged = true; }
  if (doc["mqtt_host"].is<const char*>()) s.mqttHost = doc["mqtt_host"].as<String>();
  if (doc["mqtt_port"].is<int>()) {
    int p = doc["mqtt_port"].as<int>();
    if (p > 0 && p < 65536) s.mqttPort = (uint16_t)p;
  }
  if (doc["mqtt_user"].is<const char*>()) s.mqttUser = doc["mqtt_user"].as<String>();
  if (doc["mqtt_pass"].is<const char*>()) s.mqttPass = doc["mqtt_pass"].as<String>();
  if (doc["mqtt_enabled"].is<bool>()) s.mqttEnabled = doc["mqtt_enabled"].as<bool>();
  if (doc["device_name"].is<const char*>()) {
    String n = sanitizeDeviceName(doc["device_name"].as<String>());
    if (n != s.deviceName) { s.deviceName = n; nameChanged = true; }
  }
  auto clampF = [](float v, float lo, float hi) { return v < lo ? lo : (v > hi ? hi : v); };
  if (doc["adapter_on_v"].is<float>()) s.adapterOnV = clampF(doc["adapter_on_v"].as<float>(), 9.0f, 12.0f);
  if (doc["adapter_off_v"].is<float>()) s.adapterOffV = clampF(doc["adapter_off_v"].as<float>(), 10.0f, 13.0f);
  if (s.adapterOffV <= s.adapterOnV) s.adapterOffV = s.adapterOnV + 0.5f;  // 迟滞必须成立
  if (doc["full_v"].is<float>()) s.fullV = clampF(doc["full_v"].as<float>(), 11.0f, 13.0f);
  if (doc["charge_min_v"].is<float>()) s.chargeMinV = clampF(doc["charge_min_v"].as<float>(), 8.0f, 11.0f);
  if (doc["dwell_min"].is<int>()) {
    int d = doc["dwell_min"].as<int>();
    s.dwellMin = (uint16_t)(d < 1 ? 1 : (d > 120 ? 120 : d));
  }
  if (doc["cloud_enabled"].is<bool>()) s.cloudEnabled = doc["cloud_enabled"].as<bool>();
  if (doc["cloud_url"].is<const char*>()) {
    String u = doc["cloud_url"].as<String>();
    while (u.endsWith("/")) u.remove(u.length() - 1);
    if (u.startsWith("http")) s.cloudUrl = u;
  }
  g_settingsStore.save();
  g_health.setThresholds(s.fullV, s.chargeMinV);
  Serial.printf("[settings] applied (provision=%d wifiChanged=%d nameChanged=%d)\n",
                isProvision, wifiChanged, nameChanged);
  if (wifiChanged || isProvision) startWifi();  // 重新连 WiFi（新凭证/新网络）
  if (nameChanged && WiFi.status() == WL_CONNECTED) {
    MDNS.end();
    MDNS.begin(s.deviceName.c_str());
  }
  g_ble.setSettingsValue(buildSettingsJson());
  g_ble.notifyInfo(buildInfoJson());
  return true;
}

// 命令 JSON（BLE 命令特征 / HTTP POST /api/cmd 共用）
static bool applyCommandJson(const String& body, String& err) {
  JsonDocument doc;
  if (deserializeJson(doc, body) != DeserializationError::Ok) {
    err = "invalid json";
    return false;
  }
  String cmd = doc["cmd"].as<String>();
  Serial.printf("[cmd] %s\n", cmd.c_str());
  if (cmd == "clear_scrap") {
    int pack = doc["pack"].as<int>();
    if (pack < 1 || pack > PACK_COUNT) { err = "pack 1-5"; return false; }
    g_health.clearScrap(pack - 1);
    return true;
  }
  if (cmd == "clear_scrap_all") {
    g_health.clearScrap(-1);
    return true;
  }
  if (cmd == "reboot") {
    delay(200);
    ESP.restart();
    return true;
  }
  if (cmd == "factory_reset") {
    // 清设置 + 电量 + 健康，重启进配网模式
    g_settingsStore.factoryReset();
    const char* namespaces[] = {"energy", "health"};
    for (const char* ns : namespaces) {
      Preferences prefs;
      if (prefs.begin(ns, false)) { prefs.clear(); prefs.end(); }
    }
    delay(200);
    ESP.restart();
    return true;
  }
  err = "unknown cmd";
  return false;
}

// 简单中文状态页（浏览器打开 http://<device_name>.local/）
static String buildStatusPage() {
  const EnergySnapshot& e = g_energy.snapshot();
  String h = "<!DOCTYPE html><html lang=\"zh\"><head><meta charset=\"utf-8\">"
             "<meta name=\"viewport\" content=\"width=device-width,initial-scale=1\">"
             "<meta http-equiv=\"refresh\" content=\"10\"><title>电池切换板</title>"
             "<style>body{font-family:sans-serif;margin:16px;line-height:1.7}"
             "table{border-collapse:collapse}td,th{border:1px solid #ccc;padding:4px 10px}"
             ".bad{color:#c00;font-weight:bold}</style></head><body>";
  h += "<h2>多路电池切换板</h2><p>模式：" + String(modeString()) +
       "　适配器：" + (g_adapterOn ? "开" : "关") +
       "　充电组：" + (g_chargingPack ? String(g_chargingPack) : String("无")) +
       "　最高组：" + String(highestPack()) + "</p>";
  h += "<table><tr><th>电池组</th><th>电压</th><th>状态</th></tr>";
  for (int i = 0; i < PACK_COUNT; i++) {
    h += "<tr><td>BAT" + String(i + 1) + "</td><td>" + String(g_m.bat[i], 2) + " V</td><td>";
    if (g_health.isScrap(i)) h += "<span class=\"bad\">待报废</span>";
    else if (packFault(i)) h += "<span class=\"bad\">故障（电压过低）</span>";
    else if (g_chargingPack == i + 1) h += "充电中";
    else h += "正常";
    h += "</td></tr>";
  }
  h += "</table><p>负载母线 " + String(g_m.loadBusV, 2) + " V，放电 " +
       String(g_m.dischargeA, 2) + " A<br>充电母线 " + String(g_m.chargeBusV, 2) +
       " V，充电 " + String(g_m.chargeA, 2) + " A<br>今日发电 " +
       String(e.day.solarWh, 0) + " Wh，今日用电 " + String(e.day.loadWh, 0) +
       " Wh，适配器占比 " + String(EnergyStats::adapterSharePct(e.day), 0) +
       "%</p><p>固件 v" + String(kFwVersion) + "，设备名 " + cfg().deviceName +
       "（" + cfg().deviceName + ".local）</p>"
       "<h3>配网 / 设置</h3>"
       "<p>WiFi 名称 <input id=ssid size=24><br>WiFi 密码 <input id=pass type=password size=24><br>"
       "MQTT 服务器 <input id=mhost size=24 placeholder=可选><br>"
       "MQTT 用户 <input id=muser size=24 placeholder=可选> 密码 <input id=mpass type=password size=16 placeholder=可选><br>"
       "<button onclick=save()>保存并连接</button> <span id=msg></span></p>"
       "<script>function save(){var b={ssid:ssid.value,pass:pass.value};"
       "if(mhost.value){b.mqtt_host=mhost.value;b.mqtt_user=muser.value;b.mqtt_pass=mpass.value;b.mqtt_enabled=true;}"
       "fetch('/api/settings',{method:'POST',body:JSON.stringify(b)}).then(r=>r.text())"
       ".then(t=>msg.textContent='已保存，设备正在连接 WiFi，热点即将消失：'+t)"
       ".catch(e=>msg.textContent='提交失败 '+e);}</script>"
       "</body></html>";
  return h;
}

// ---------- 上报 ----------
static const char* modeString() {
  if (g_chargingPack > 0) return g_adapterOn ? "charging+adapter" : "charging";
  return g_adapterOn ? "adapter" : "battery";
}

static void logSerial() {
  Serial.printf("[%s] BAT", modeString());
  for (int i = 0; i < PACK_COUNT; i++) Serial.printf(" %.2f", g_m.bat[i]);
  Serial.printf(" | ADP %.2f %s | LOAD %.2f | CHG_BUS %.2f | Ichg %.2fA Idis %.2fA | charge_pack %d highest %d",
                g_m.adapterV, g_adapterOn ? "ON" : "OFF",
                g_m.loadBusV, g_m.chargeBusV, g_m.chargeA, g_m.dischargeA,
                g_chargingPack, highestPack());
  for (int i = 0; i < PACK_COUNT; i++) {
    if (packFault(i)) Serial.printf(" FAULT:BAT%d", i + 1);
    if (g_health.isScrap(i)) Serial.printf(" SCRAP:BAT%d", i + 1);
  }
  const EnergySnapshot& e = g_energy.snapshot();
  Serial.printf(" | today solar %.0fWh load %.0fWh (adapter %.0f%%)",
                e.day.solarWh, e.day.loadWh, EnergyStats::adapterSharePct(e.day));
  Serial.println();
}

static WiFiClient g_wifiClient;
static PubSubClient g_mqtt(g_wifiClient);
static uint32_t g_lastMqttRetryMs = 0;
static bool g_discoverySent = false;


static void publishDiscovery() {
  // Home Assistant MQTT 自动发现：几个主要传感器，指向同一状态主题
  struct Ent { const char* id; const char* name; const char* tmpl; const char* unit; const char* devClass; };
  static const Ent ents[] = {
    {"bat1_v", "BAT1 voltage", "{{ value_json.bat1_v }}", "V", "voltage"},
    {"bat2_v", "BAT2 voltage", "{{ value_json.bat2_v }}", "V", "voltage"},
    {"bat3_v", "BAT3 voltage", "{{ value_json.bat3_v }}", "V", "voltage"},
    {"bat4_v", "BAT4 voltage", "{{ value_json.bat4_v }}", "V", "voltage"},
    {"bat5_v", "BAT5 voltage", "{{ value_json.bat5_v }}", "V", "voltage"},
    {"adapter_v", "Adapter voltage", "{{ value_json.adapter_v }}", "V", "voltage"},
    {"load_bus_v", "Load bus voltage", "{{ value_json.load_bus_v }}", "V", "voltage"},
    {"charge_bus_v", "Charge bus voltage", "{{ value_json.charge_bus_v }}", "V", "voltage"},
    {"charge_a", "Charge current", "{{ value_json.charge_a }}", "A", "current"},
    {"discharge_a", "Discharge current", "{{ value_json.discharge_a }}", "A", "current"},
    {"charging_pack", "Charging pack", "{{ value_json.charging_pack }}", "", ""},
    {"highest_pack", "Highest pack", "{{ value_json.highest_pack }}", "", ""},
    {"adapter_on", "Adapter on", "{{ value_json.adapter_on }}", "", ""},
    {"mode", "Mode", "{{ value_json.mode }}", "", ""},
    // 电量：累计值 total_increasing 给 HA 能源面板/折线图；分期值 Wh
    {"solar_total_kwh", "Solar total", "{{ value_json.solar_total_kwh }}", "kWh", "energy"},
    {"load_total_kwh", "Load total", "{{ value_json.load_total_kwh }}", "kWh", "energy"},
    {"adapter_total_kwh", "Adapter total", "{{ value_json.adapter_total_kwh }}", "kWh", "energy"},
    {"solar_today_wh", "Solar today", "{{ value_json.solar_today_wh }}", "Wh", "energy"},
    {"load_today_wh", "Load today", "{{ value_json.load_today_wh }}", "Wh", "energy"},
    {"solar_yesterday_wh", "Solar yesterday", "{{ value_json.solar_yesterday_wh }}", "Wh", "energy"},
    {"load_yesterday_wh", "Load yesterday", "{{ value_json.load_yesterday_wh }}", "Wh", "energy"},
    {"solar_week_wh", "Solar this week", "{{ value_json.solar_week_wh }}", "Wh", "energy"},
    {"load_week_wh", "Load this week", "{{ value_json.load_week_wh }}", "Wh", "energy"},
    {"solar_month_wh", "Solar this month", "{{ value_json.solar_month_wh }}", "Wh", "energy"},
    {"load_month_wh", "Load this month", "{{ value_json.load_month_wh }}", "Wh", "energy"},
    {"solar_year_wh", "Solar this year", "{{ value_json.solar_year_wh }}", "Wh", "energy"},
    {"load_year_wh", "Load this year", "{{ value_json.load_year_wh }}", "Wh", "energy"},
    {"solar_share_day_pct", "Solar share today", "{{ value_json.solar_share_day_pct }}", "%", ""},
    {"adapter_share_day_pct", "Adapter share today", "{{ value_json.adapter_share_day_pct }}", "%", ""},
    {"solar_share_month_pct", "Solar share this month", "{{ value_json.solar_share_month_pct }}", "%", ""},
    {"adapter_share_month_pct", "Adapter share this month", "{{ value_json.adapter_share_month_pct }}", "%", ""},
  };
  for (const Ent& e : ents) {
    char topic[96];
    snprintf(topic, sizeof(topic), "homeassistant/sensor/battery_switch/%s/config", e.id);
    char payload[448];
    bool isTotal = strstr(e.id, "_total_") != nullptr;
    if (strlen(e.unit) > 0) {
      snprintf(payload, sizeof(payload),
               "{\"name\":\"%s\",\"uniq_id\":\"battery_switch_%s\",\"stat_t\":\"%s\","
               "\"val_tpl\":\"%s\",\"unit_of_meas\":\"%s\",\"dev_cla\":\"%s\","
               "\"stat_cla\":\"%s\","
               "\"dev\":{\"ids\":[\"battery_switch\"],\"name\":\"Battery Switch v3\"}}",
               e.name, e.id, MQTT_TOPIC, e.tmpl, e.unit, e.devClass,
               isTotal ? "total_increasing" : "total");
    } else {
      snprintf(payload, sizeof(payload),
               "{\"name\":\"%s\",\"uniq_id\":\"battery_switch_%s\",\"stat_t\":\"%s\","
               "\"val_tpl\":\"%s\","
               "\"dev\":{\"ids\":[\"battery_switch\"],\"name\":\"Battery Switch v3\"}}",
               e.name, e.id, MQTT_TOPIC, e.tmpl);
    }
    g_mqtt.publish(topic, payload, true);
  }
  // 待报废告警：每组一个 binary_sensor（problem 类）
  for (int i = 0; i < PACK_COUNT; i++) {
    char topic[96];
    snprintf(topic, sizeof(topic),
             "homeassistant/binary_sensor/battery_switch/bat%d_scrap/config", i + 1);
    char payload[384];
    snprintf(payload, sizeof(payload),
             "{\"name\":\"BAT%d pending scrap\",\"uniq_id\":\"battery_switch_bat%d_scrap\","
             "\"stat_t\":\"%s\",\"val_tpl\":\"{{ value_json.scrap%d }}\","
             "\"pl_on\":\"true\",\"pl_off\":\"false\",\"dev_cla\":\"problem\","
             "\"dev\":{\"ids\":[\"battery_switch\"],\"name\":\"Battery Switch v3\"}}",
             i + 1, i + 1, MQTT_TOPIC, i + 1);
    g_mqtt.publish(topic, payload, true);
  }
  g_discoverySent = true;
}

static void publishState() {
  String payload = buildFullStateJson();
  g_mqtt.publish(MQTT_TOPIC, payload.c_str(), true);
}

// MQTT 命令：clear_scrap:N（N=1-5）/ clear_scrap:all 清除待报废标记
static void mqttCallback(char* topic, byte* payload, unsigned int length) {
  char msg[32];
  unsigned int n = length < sizeof(msg) - 1 ? length : sizeof(msg) - 1;
  memcpy(msg, payload, n);
  msg[n] = '\0';
  Serial.printf("[mqtt] cmd %s: %s\n", topic, msg);
  if (strcmp(msg, "clear_scrap:all") == 0) {
    g_health.clearScrap(-1);
  } else if (strncmp(msg, "clear_scrap:", 12) == 0) {
    int pack = atoi(msg + 12);
    if (pack >= 1 && pack <= PACK_COUNT) g_health.clearScrap(pack - 1);
  }
}

// 按当前设置（重）连 WiFi；无 SSID 时保持配网模式（BLE 广播，逻辑独立运行）
static void startHttp() {
  if (g_httpStarted) return;
  g_httpStarted = true;
  g_http.begin(
      []() { return buildFullStateJson(); },
      []() { return buildSettingsJson(); },
      [](const String& body, String& err) { return applySettingsJson(body, err, false); },
      [](const String& body, String& err) { return applyCommandJson(body, err); },
      []() { return buildStatusPage(); });
  Serial.println("[http] lan api started");
}

// 无 SSID 时开热点配网：手机连 BatterySwitch-Setup，浏览器开 192.168.4.1 填表。
// BLE 配网同时保留。注意顺序：先 WiFi.mode 初始化网络栈，再 startHttp，
// 反过来 WebServer.begin() 会在 lwIP 空队列断言重启（2027-01-02 实机复现）。
static void startProvisioningAp() {
  WiFi.mode(WIFI_AP);
  WiFi.softAP("BatterySwitch-Setup");
  Serial.printf("[wifi] no ssid configured, provisioning AP BatterySwitch-Setup, http://%s/\n",
                WiFi.softAPIP().toString().c_str());
  startHttp();
}

static void startWifi() {
  if (!wifiConfigured()) {
    startProvisioningAp();
    return;
  }
  WiFi.mode(WIFI_STA);
  WiFi.persistent(false);  // 凭证只存我们的 NVS 设置，不存 WiFi 栈
  WiFi.begin(cfg().wifiSsid.c_str(), cfg().wifiPass.c_str());
  Serial.printf("[wifi] connecting to %s\n", cfg().wifiSsid.c_str());
}

static void serviceNetwork(uint32_t now) {
  bool connected = WiFi.status() == WL_CONNECTED;
  if (connected && !g_wifiWasConnected) {
    Serial.printf("[wifi] connected, ip %s\n", WiFi.localIP().toString().c_str());
    configTime(TZ_OFFSET_SEC, 0, NTP_SERVER);  // 电量分期靠本地时间
    MDNS.end();
    if (MDNS.begin(cfg().deviceName.c_str())) {
      MDNS.addService("http", "tcp", 80);
      Serial.printf("[mdns] http://%s.local/\n", cfg().deviceName.c_str());
    }
    g_ble.notifyInfo(buildInfoJson());
    startHttp();
  }
  g_wifiWasConnected = connected;

  if (!wifiConfigured()) return;
  if (!connected) {
    if (now - g_lastMqttRetryMs >= 5000) {
      g_lastMqttRetryMs = now;
      startWifi();
    }
    return;
  }
  if (!mqttConfigured()) return;  // 无 HA 家庭：只走 BLE + 局域网 API
  if (!g_mqtt.connected()) {
    if (now - g_lastMqttRetryMs >= 5000) {
      g_lastMqttRetryMs = now;
      g_mqtt.setServer(cfg().mqttHost.c_str(), cfg().mqttPort);
      g_mqtt.setBufferSize(4096);  // 完整状态 JSON 约 2KB
      g_mqtt.setCallback(mqttCallback);
      String clientId = cfg().deviceName + "-" + g_bleName.substring(g_bleName.length() - 4);
      bool ok = cfg().mqttUser.length() > 0
                    ? g_mqtt.connect(clientId.c_str(), cfg().mqttUser.c_str(), cfg().mqttPass.c_str())
                    : g_mqtt.connect(clientId.c_str());
      if (ok) {
        g_mqtt.subscribe(MQTT_CMD_TOPIC);
        if (!g_discoverySent) publishDiscovery();
      }
    }
    return;
  }
  g_mqtt.loop();
}

// BOOT 键长按 3 秒：清 WiFi 凭证，重启进蓝牙配网（其余设置保留）
static void serviceBootButton(uint32_t now) {
  static uint32_t pressStartMs = 0;
  if (digitalRead(PIN_BOOT_BUTTON) == LOW) {
    if (pressStartMs == 0) pressStartMs = now;
    if (now - pressStartMs >= 3000) {
      Serial.println("[boot] long press: clear wifi, reboot to provisioning");
      g_settingsStore.clearWifi();
      delay(200);
      ESP.restart();
    }
  } else {
    pressStartMs = 0;
  }
}

// BLE 写请求处理（配网/设置/命令）+ 连接边沿推送 info/settings
static void serviceBle() {
  bool connected = g_ble.connected();
  if (connected && !g_bleWasConnected) {
    g_ble.notifyInfo(buildInfoJson());
    g_ble.setSettingsValue(buildSettingsJson());
    g_ble.notifyState(buildBleStateJson());
  }
  g_bleWasConnected = connected;
  String body, err;
  if (g_ble.takeProvision(body)) {
    if (!applySettingsJson(body, err, true)) Serial.printf("[ble] provision rejected: %s\n", err.c_str());
  }
  if (g_ble.takeSettings(body)) {
    if (!applySettingsJson(body, err, false)) Serial.printf("[ble] settings rejected: %s\n", err.c_str());
  }
  if (g_ble.takeCommand(body)) {
    if (!applyCommandJson(body, err)) Serial.printf("[ble] cmd rejected: %s\n", err.c_str());
  }
}

// ---------- 云端远程访问（Cloudflare 后端，默认 https://bat.250886.xyz） ----------
// 手机不在局域网也能看状态/改设置：设备每 60 秒上报完整状态、每 20 秒拉指令。
// 认领流程：App 经 BLE/局域网读到 device_id + device_secret 后绑定到云端账号；
// 未认领时后端回 403，设备安静重试（不快速循环），串口打日志。
// 本地模式（BLE/局域网/MQTT）不依赖云端，cloud_enabled 可关。
// TODO：TLS 目前 setInsecure() 不校验证书，后续做证书固定（pinning）。
static uint32_t g_lastCloudStateMs = 0;
static uint32_t g_lastCloudCmdMs = 0;
static bool g_cloudUnclaimed = false;

static int cloudRequest(const String& method, const String& path, const String& body,
                        String* response) {
  WiFiClientSecure client;
  client.setInsecure();  // TODO 证书固定
  client.setTimeout(5);
  HTTPClient http;
  http.setTimeout(3000);  // 短超时，绝不长时间堵主循环（充放电逻辑优先）
  if (!http.begin(client, cfg().cloudUrl + path)) return -1;
  http.addHeader("X-Device-Id", deviceId());
  http.addHeader("X-Device-Secret", cfg().deviceSecret);
  int code;
  if (method == "POST") {
    http.addHeader("Content-Type", "application/json");
    code = http.POST(body);
  } else {
    code = http.GET();
  }
  if (response && code > 0) *response = http.getString();
  http.end();
  return code;
}

static void serviceCloud(uint32_t now) {
  if (!cfg().cloudEnabled || WiFi.status() != WL_CONNECTED) return;

  // 状态上报 60 秒一帧（与局域网 /api/state 同一 JSON，含 date 与今日电量）
  if (now - g_lastCloudStateMs >= 60UL * 1000) {
    g_lastCloudStateMs = now;
    int code = cloudRequest("POST", "/api/device/state", buildFullStateJson(), nullptr);
    if (code == 403) {
      if (!g_cloudUnclaimed) Serial.println("[cloud] 403 unclaimed, waiting for app claim");
      g_cloudUnclaimed = true;
    } else if (code >= 200 && code < 300) {
      g_cloudUnclaimed = false;
    } else {
      Serial.printf("[cloud] state post failed: %d\n", code);
    }
    return;  // 一次只发一个请求，指令下轮再拉
  }

  // 指令拉取 20 秒一次；未认领时降到 60 秒，安静等认领
  uint32_t cmdInterval = g_cloudUnclaimed ? 60UL * 1000 : 20UL * 1000;
  if (now - g_lastCloudCmdMs < cmdInterval) return;
  g_lastCloudCmdMs = now;
  String resp;
  int code = cloudRequest("GET", "/api/device/commands", "", &resp);
  if (code == 403) {
    if (!g_cloudUnclaimed) Serial.println("[cloud] 403 unclaimed, waiting for app claim");
    g_cloudUnclaimed = true;
    return;
  }
  if (code < 200 || code >= 300) {
    if (code > 0 || code < 0) Serial.printf("[cloud] commands get failed: %d\n", code);
    return;
  }
  g_cloudUnclaimed = false;
  JsonDocument doc;
  if (deserializeJson(doc, resp) != DeserializationError::Ok) return;
  JsonArray cmds = doc["commands"].as<JsonArray>();
  if (cmds.isNull() || cmds.size() == 0) return;

  JsonDocument ackDoc;
  JsonArray ids = ackDoc["ids"].to<JsonArray>();
  for (JsonObject c : cmds) {
    String cmd = c["cmd"].as<String>();
    String err;
    bool ok = false;
    if (cmd == "set_settings") {
      String payload;
      serializeJson(c["payload"], payload);
      ok = applySettingsJson(payload, err, false);
    } else {
      // clear_scrap{pack} / clear_scrap_all / reboot / factory_reset 与本地命令同构
      String payload;
      serializeJson(c, payload);
      ok = applyCommandJson(payload, err);
    }
    Serial.printf("[cloud] cmd %s -> %s\n", cmd.c_str(), ok ? "ok" : err.c_str());
    if (!c["id"].isNull()) ids.add(c["id"]);
  }
  String ack;
  serializeJson(ackDoc, ack);
  cloudRequest("POST", "/api/device/ack", ack, nullptr);
}

// ---------- 主程序 ----------
void setup() {
  Serial.begin(115200);

  pinMode(PIN_595_DS, OUTPUT);
  pinMode(PIN_595_SHCP, OUTPUT);
  pinMode(PIN_595_STCP, OUTPUT);
  pinMode(PIN_MUX_S0, OUTPUT);
  pinMode(PIN_MUX_S1, OUTPUT);
  pinMode(PIN_MUX_S2, OUTPUT);
  pinMode(PIN_BOOT_BUTTON, INPUT_PULLUP);

  // 上电第一件事：移出安全态（继电器全断、适配器保持导通），再做任何决策
  g_chargingPack = 0;
  g_adapterOn = true;
  applyOutputs();

  // ADC 量程：分压后最大约 2.5V（15V 输入），11dB 衰减量程约 3.1V，够用且分辨率好
  analogSetPinAttenuation(PIN_V_BAT_ADC, ADC_11db);
  analogSetPinAttenuation(PIN_A_CHARGE, ADC_11db);
  analogSetPinAttenuation(PIN_A_DISCHARGE, ADC_11db);
  analogReadResolution(12);

  // 设置先行（NVS 优先于 config.h 出厂默认），阈值立即按设置走
  g_settingsStore.begin();
  g_energy.begin();
  g_health.begin();
  g_health.setThresholds(cfg().fullV, cfg().chargeMinV);

  // 先读完全部电压，再进主循环做适配器/充电决策；采样后立即刷 LED，
  // 不用等第一个 5 秒周期才亮适配器灯
  sampleAll();
  applyOutputs();
  Serial.printf("battery-switch-v3 fw %s boot, device %s\n", kFwVersion, cfg().deviceName.c_str());
  logSerial();

  // BLE 常开广播：配网 + 近场控制（与 WiFi 共存）
  String mac = macString();
  g_bleName = "BatterySwitch-" + mac.substring(mac.length() - 5, mac.length() - 3) +
              mac.substring(mac.length() - 2);
  g_ble.begin(g_bleName);
  g_ble.setSettingsValue(buildSettingsJson());
  g_ble.notifyInfo(buildInfoJson());

  // 局域网 HTTP API 在 WiFi 首次连上时才启动（见 serviceNetwork）。
  // 注意：网络栈未初始化时调 WebServer.begin() 会在 lwIP 空队列上
  // 断言重启（xQueueSemaphoreTake，2027-01-02 实机复现），setup 里不能提前开。
  startWifi();  // 无 SSID 时进配网模式，充放电逻辑照常独立运行
}

void loop() {
  static uint32_t lastCycleMs = 0;
  static uint32_t lastPublishMs = 0;
  uint32_t now = millis();

  servicePendingRelay(now);
  serviceNetwork(now);
  serviceBle();
  serviceBootButton(now);
  g_http.loop();
  serviceCloud(now);

  if (now - lastCycleMs >= T_CYCLE_MS) {
    float dtSec = lastCycleMs ? (now - lastCycleMs) / 1000.0f : 0;
    lastCycleMs = now;
    sampleAll();
    adapterLogic(now);
    chargeLogic(now);
    // 电量积分：适配器实际在供电时负载电量归它（判据与适配器 LED 共用）
    g_energy.update(dtSec, g_m.chargeBusV, g_m.chargeA, g_chargingPack > 0,
                    g_m.loadBusV, g_m.dischargeA, adapterSupplying());
    g_health.update(dtSec, g_m.bat, g_chargingPack, g_m.chargeA,
                    g_m.chargeBusV > V_SOLAR_PRESENT);
    logSerial();
    if (g_ble.connected()) g_ble.notifyState(buildBleStateJson());  // 5 秒一帧
  }

  if (mqttConfigured() && g_mqtt.connected() && now - lastPublishMs >= T_MQTT_PUBLISH_MS) {
    lastPublishMs = now;
    publishState();
  }

  serviceOutputs();  // LED 状态变化（变化时才移位）
  delay(10);
}
