// battery-switch-v3 固件（ESP32-S3 Super Mini）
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
//   GPIO2  A_CHARGE   ACS712-30A 充电电流（ADC1）
//   GPIO4  A_DISCHARGE ACS712-05B 放电电流（ADC1）
//   GPIO5/6/7         74HC595 DS / SHCP / STCP
//   GPIO8/9/10        CD74HC4051 S0 / S1 / S2
//   GPIO3 strapping 脚不用；GPIO11-13 空闲；GPIO48 板载 RGB 灯不碰；B+ 不接。
// 4051 通道：A0-A4 = BAT1-BAT5，A5 = 适配器电压，A6 = LOAD_BUS，A7 = CHARGE_BUS。
// 595 输出：Q0-Q4 = 继电器 K1-K5 线圈（经 ULN2803，高=吸合），Q5/Q6 空闲，
//           Q7 = 适配器 CTL（直连，高=关、低=开）。

#include <Arduino.h>
#include <WiFi.h>
#include <PubSubClient.h>
#include <time.h>

#include "energy_stats.h"
#include "pack_health.h"

// 本地凭证（include/config.h，已 gitignore）；没有该文件时 WiFi/MQTT 禁用，照常编译运行
#if __has_include("config.h")
#include "config.h"
#endif
#ifndef WIFI_SSID
#define WIFI_SSID ""
#define WIFI_PASSWORD ""
#define MQTT_HOST ""
#define MQTT_PORT 1883
#define MQTT_USER ""
#define MQTT_PASSWORD ""
#define MQTT_TOPIC "battery_switch/state"
#endif
#ifndef MQTT_CMD_TOPIC
#define MQTT_CMD_TOPIC "battery_switch/cmd"
#endif
#ifndef NTP_SERVER
#define NTP_SERVER "pool.ntp.org"
#endif
#ifndef TZ_OFFSET_SEC
#define TZ_OFFSET_SEC (8 * 3600)  // 中国时区 UTC+8，无夏令时
#endif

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

static const int PACK_COUNT = 5;

// ---------- 阈值（DESIGN-v3.md §7，3 串三元锂） ----------
static const float V_FULL          = 12.6f;  // 充满，换下一组
static const float V_FAULT_LOW     = 9.0f;   // 低于此不充、报故障（单节 <3.0V）
static const float V_EMPTY         = 2.0f;   // 低于此视为该路没接电池
static const float V_ADAPTER_ON    = 10.5f;  // 最高组低于此持续 60s → 开适配器
static const float V_ADAPTER_OFF   = 11.4f;  // 任一组高于此持续 5min → 关适配器
static const float V_SOLAR_PRESENT = 10.5f;  // CHARGE_BUS 高于此视为有太阳能
static const float I_CHARGE_OK     = 1.0f;   // 充电电流 >1A 视为真在充
static const float I_CHARGE_MIN    = 0.5f;   // <0.5A 持续 10min 退出充电
static const float V_SWITCH_LEAD   = 0.5f;   // 充电组追上第二低组 +0.5V 可提前换组

static const uint32_t T_ADAPTER_ON_MS   = 60UL * 1000;        // 60 秒
static const uint32_t T_ADAPTER_OFF_MS  = 5UL * 60 * 1000;    // 5 分钟
static const uint32_t T_CHARGE_DWELL_MS = 15UL * 60 * 1000;   // 每组最短保持 15 分钟
static const uint32_t T_LOW_CURRENT_MS  = 10UL * 60 * 1000;   // 低电流退出 10 分钟
static const uint32_t T_REENTRY_WAIT_MS = 10UL * 60 * 1000;   // 低电流退出后冷却 10 分钟再试
static const uint32_t T_RELAY_DEAD_MS   = 100;                // 换组死区：先断后合
static const uint32_t T_RELAY_SETTLE_MS = 200;                // 吸合后等触点稳再信电流读数
static const uint32_t T_CYCLE_MS        = 5000;               // 采样/决策周期
static const uint32_t T_MQTT_PUBLISH_MS = 60UL * 1000;        // MQTT 上报周期

// 分压 100k+20k，倍率 6.0（v2 是 5.7 且疑似没乘，这次别再错）
static const float DIVIDER_RATIO = 6.0f;
// ACS712 零电流输出标称 2.5V。放电回路开机时可能已有负载，不能开机自校零，
// 固定用 2.5V；个体偏差会带来约 ±0.1A 量级误差，够判断趋势（见 README）。
static const float ACS712_ZERO_V     = 2.5f;
static const float ACS712_30A_V_PER_A = 0.066f;  // 充电 ACS712-30A
static const float ACS712_05B_V_PER_A = 0.185f;  // 放电 ACS712-05B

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

// ---------- 74HC595 ----------
// 状态字节：bit0-4 = K1-K5 线圈，bit5/6 空闲恒 0，bit7 = 适配器 CTL（1=关，0=开）
static uint8_t g_595State = 0x00;  // 全 0 = 继电器全断、适配器开（安全态）

static void shift595() {
  digitalWrite(PIN_595_STCP, LOW);
  shiftOut(PIN_595_DS, PIN_595_SHCP, MSBFIRST, g_595State);
  digitalWrite(PIN_595_STCP, HIGH);
}

// 由 g_chargingPack / g_adapterOn 统一生成 595 状态，保证绝不同时吸合两颗继电器
static void applyOutputs() {
  uint8_t s = 0;
  if (g_chargingPack >= 1 && g_chargingPack <= PACK_COUNT) {
    s |= (uint8_t)(1u << (g_chargingPack - 1));
  }
  if (!g_adapterOn) s |= 0x80;  // Q7 高 = 适配器关；低 = 开
  // 互锁断言：继电器位至多一个为 1
  uint8_t relayBits = s & 0x1F;
  assert((relayBits & (relayBits - 1)) == 0);
  g_595State = s;
  shift595();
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

static float readCurrent(int pin, float vPerA) {
  uint32_t sumMv = 0;
  for (int i = 0; i < 20; i++) sumMv += analogReadMilliVolts(pin);
  float v = (sumMv / 20.0f) / 1000.0f;
  return (v - ACS712_ZERO_V) / vPerA;
}

static void sampleAll() {
  for (int i = 0; i < PACK_COUNT; i++) g_m.bat[i] = readMuxVoltage(i);  // A0-A4
  g_m.adapterV   = readMuxVoltage(5);  // A5
  g_m.loadBusV   = readMuxVoltage(6);  // A6
  g_m.chargeBusV = readMuxVoltage(7);  // A7
  g_m.chargeA    = readCurrent(PIN_A_CHARGE, ACS712_30A_V_PER_A);
  g_m.dischargeA = readCurrent(PIN_A_DISCHARGE, ACS712_05B_V_PER_A);
}

// ---------- 电池组判断 ----------
static bool packConnected(int i) { return g_m.bat[i] >= V_EMPTY; }
static bool packFault(int i)     { return packConnected(i) && g_m.bat[i] < V_FAULT_LOW; }
// 待报废的组退出充电选择（不再继续"煮"坏电池；放电是硬件行为，不受影响）
static bool packEligible(int i)  { return g_m.bat[i] >= V_FAULT_LOW && g_m.bat[i] < V_FULL && !g_health.isScrap(i); }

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
    g_health.onChargeEnd(cur, g_m.bat[cur] >= V_FULL, g_m.bat);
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
  for (int i = 0; i < PACK_COUNT; i++) if (packConnected(i) && g_m.bat[i] > V_ADAPTER_OFF) anyHigh = true;

  if (!g_bootDecided) {
    // 开机首次决策：已读完全部电压。电池健康（最高组 >11.4V）立即关适配器，
    // 否则保持冷启动默认导通，之后走迟滞计时。
    g_bootDecided = true;
    g_adapterOn = !(hi > V_ADAPTER_OFF);
    applyOutputs();
    return;
  }

  if (!g_adapterOn) {
    if (hi < V_ADAPTER_ON) {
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
  bool solarPresent = g_m.chargeBusV > V_SOLAR_PRESENT;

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
  if (g_m.bat[cur] >= V_FULL) {
    int next = lowestEligiblePack(g_chargingPack);
    requestChargePack(next, now);
    return;
  }
  // 太阳能没了（母线电压塌了）：全停
  if (!solarPresent) {
    requestChargePack(0, now);
    return;
  }
  // 电流太小持续 10 分钟（云遮/黄昏/控制器停充）：退出并冷却，防止反复吸合
  if (now - g_relayOnSinceMs >= T_RELAY_SETTLE_MS) {
    if (g_m.chargeA < I_CHARGE_MIN) {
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
  if (dwell >= T_CHARGE_DWELL_MS) {
    float second = secondLowestEligibleVoltage(g_chargingPack);
    if (second < 1e8f && g_m.bat[cur] >= second + V_SWITCH_LEAD) {
      int next = lowestEligiblePack(g_chargingPack);
      if (next > 0) requestChargePack(next, now);
    }
  }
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

static bool wifiConfigured() { return strlen(WIFI_SSID) > 0 && strlen(MQTT_HOST) > 0; }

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
  char faults[64] = "";
  size_t off = 0;
  for (int i = 0; i < PACK_COUNT; i++) {
    if (packFault(i)) off += snprintf(faults + off, sizeof(faults) - off, "%sBAT%d", off ? "," : "", i + 1);
  }
  const EnergySnapshot& e = g_energy.snapshot();
  char health[320] = "";
  off = 0;
  for (int i = 0; i < PACK_COUNT; i++) {
    const PackHealthInfo& h = g_health.info(i);
    off += snprintf(health + off, sizeof(health) - off,
                    "%s{\"pack\":%d,\"strikes\":%u,\"scrap\":%s,\"faults\":%u,\"reason\":\"%s\"}",
                    off ? "," : "", i + 1, h.strikes, h.scrap ? "true" : "false",
                    h.faultCount, h.reason);
  }
  char payload[1600];
  snprintf(payload, sizeof(payload),
           "{\"bat1_v\":%.2f,\"bat2_v\":%.2f,\"bat3_v\":%.2f,\"bat4_v\":%.2f,\"bat5_v\":%.2f,"
           "\"adapter_v\":%.2f,\"adapter_on\":%s,\"charging_pack\":%d,\"highest_pack\":%d,"
           "\"charge_a\":%.2f,\"discharge_a\":%.2f,\"load_bus_v\":%.2f,\"charge_bus_v\":%.2f,"
           "\"mode\":\"%s\",\"faults\":\"%s\",\"time_source\":\"%s\","
           "\"solar_total_kwh\":%.3f,\"load_total_kwh\":%.3f,\"adapter_total_kwh\":%.3f,"
           "\"solar_today_wh\":%.1f,\"load_today_wh\":%.1f,\"adapter_today_wh\":%.1f,\"battery_today_wh\":%.1f,"
           "\"solar_yesterday_wh\":%.1f,\"load_yesterday_wh\":%.1f,"
           "\"solar_week_wh\":%.1f,\"load_week_wh\":%.1f,"
           "\"solar_month_wh\":%.1f,\"load_month_wh\":%.1f,"
           "\"solar_year_wh\":%.1f,\"load_year_wh\":%.1f,"
           "\"solar_share_day_pct\":%.1f,\"adapter_share_day_pct\":%.1f,"
           "\"solar_share_week_pct\":%.1f,\"adapter_share_week_pct\":%.1f,"
           "\"solar_share_month_pct\":%.1f,\"adapter_share_month_pct\":%.1f,"
           "\"solar_share_year_pct\":%.1f,\"adapter_share_year_pct\":%.1f,"
           "\"scrap1\":%s,\"scrap2\":%s,\"scrap3\":%s,\"scrap4\":%s,\"scrap5\":%s,"
           "\"health\":[%s]}",
           g_m.bat[0], g_m.bat[1], g_m.bat[2], g_m.bat[3], g_m.bat[4],
           g_m.adapterV, g_adapterOn ? "true" : "false", g_chargingPack, highestPack(),
           g_m.chargeA, g_m.dischargeA, g_m.loadBusV, g_m.chargeBusV,
           modeString(), faults, e.timeValid ? "ntp" : "none",
           e.solarTotalWh / 1000.0, e.loadTotalWh / 1000.0, e.adapterTotalWh / 1000.0,
           e.day.solarWh, e.day.loadWh, e.day.adapterWh, e.day.batteryWh,
           e.lastDay.solarWh, e.lastDay.loadWh,
           e.week.solarWh, e.week.loadWh,
           e.month.solarWh, e.month.loadWh,
           e.year.solarWh, e.year.loadWh,
           EnergyStats::solarSharePct(e.day), EnergyStats::adapterSharePct(e.day),
           EnergyStats::solarSharePct(e.week), EnergyStats::adapterSharePct(e.week),
           EnergyStats::solarSharePct(e.month), EnergyStats::adapterSharePct(e.month),
           EnergyStats::solarSharePct(e.year), EnergyStats::adapterSharePct(e.year),
           g_health.isScrap(0) ? "true" : "false", g_health.isScrap(1) ? "true" : "false",
           g_health.isScrap(2) ? "true" : "false", g_health.isScrap(3) ? "true" : "false",
           g_health.isScrap(4) ? "true" : "false",
           health);
  g_mqtt.publish(MQTT_TOPIC, payload, true);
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

static void serviceMqtt(uint32_t now) {
  if (!wifiConfigured()) return;
  if (WiFi.status() != WL_CONNECTED) {
    if (now - g_lastMqttRetryMs >= 5000) {
      g_lastMqttRetryMs = now;
      WiFi.mode(WIFI_STA);
      WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
    }
    return;
  }
  if (!g_mqtt.connected()) {
    if (now - g_lastMqttRetryMs >= 5000) {
      g_lastMqttRetryMs = now;
      g_mqtt.setServer(MQTT_HOST, MQTT_PORT);
      g_mqtt.setBufferSize(1792);  // 默认 256 不够装发现/状态 JSON
      g_mqtt.setCallback(mqttCallback);
      bool ok = (strlen(MQTT_USER) > 0)
                    ? g_mqtt.connect("battery-switch-v3", MQTT_USER, MQTT_PASSWORD)
                    : g_mqtt.connect("battery-switch-v3");
      if (ok) {
        g_mqtt.subscribe(MQTT_CMD_TOPIC);
        if (!g_discoverySent) publishDiscovery();
      }
    }
    return;
  }
  g_mqtt.loop();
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

  // 上电第一件事：移出安全态（继电器全断、适配器保持导通），再做任何决策
  g_chargingPack = 0;
  g_adapterOn = true;
  applyOutputs();

  // ADC 量程：分压后最大约 2.5V（15V 输入），11dB 衰减量程约 3.1V，够用且分辨率好
  analogSetPinAttenuation(PIN_V_BAT_ADC, ADC_11db);
  analogSetPinAttenuation(PIN_A_CHARGE, ADC_11db);
  analogSetPinAttenuation(PIN_A_DISCHARGE, ADC_11db);
  analogReadResolution(12);

  // 先读完全部电压，再进主循环做适配器/充电决策
  g_energy.begin();
  g_health.begin();
  sampleAll();
  Serial.println("battery-switch-v3 boot");
  logSerial();

  if (wifiConfigured()) {
    WiFi.mode(WIFI_STA);
    WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
    configTime(TZ_OFFSET_SEC, 0, NTP_SERVER);  // 电量统计的周期翻转靠本地时间
  }
}

void loop() {
  static uint32_t lastCycleMs = 0;
  static uint32_t lastPublishMs = 0;
  uint32_t now = millis();

  servicePendingRelay(now);
  serviceMqtt(now);

  if (now - lastCycleMs >= T_CYCLE_MS) {
    float dtSec = lastCycleMs ? (now - lastCycleMs) / 1000.0f : 0;
    lastCycleMs = now;
    sampleAll();
    adapterLogic(now);
    chargeLogic(now);
    // 电量积分：适配器开着且电压明显高于最高组 = 实际在供电，负载电量归它
    bool adapterSupplying = g_adapterOn && g_m.adapterV > highestVoltage() + 0.2f;
    g_energy.update(dtSec, g_m.chargeBusV, g_m.chargeA, g_chargingPack > 0,
                    g_m.loadBusV, g_m.dischargeA, adapterSupplying);
    g_health.update(dtSec, g_m.bat, g_chargingPack, g_m.chargeA,
                    g_m.chargeBusV > V_SOLAR_PRESENT);
    logSerial();
  }

  if (wifiConfigured() && g_mqtt.connected() && now - lastPublishMs >= T_MQTT_PUBLISH_MS) {
    lastPublishMs = now;
    publishState();
  }

  delay(10);
}
