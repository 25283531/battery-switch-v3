#pragma once
// 设置模块：WiFi/MQTT/设备名/阈值，存 NVS（命名空间 "settings"）。
// 优先级：NVS（App 蓝牙配网/局域网 API 写入）> include/config.h（出厂默认）> 内置默认。
// 没有 config.h、NVS 也没配过时 WiFi 为空 → 纯蓝牙配网模式，充放电逻辑照常独立运行。

#include <Arduino.h>

// 本地出厂默认凭证（include/config.h，已 gitignore）；没有该文件时用下面的空默认
#if __has_include("config.h")
#include "config.h"
#endif
#ifndef WIFI_SSID
#define WIFI_SSID ""
#endif
#ifndef WIFI_PASSWORD
#define WIFI_PASSWORD ""
#endif
#ifndef MQTT_HOST
#define MQTT_HOST ""
#endif
#ifndef MQTT_PORT
#define MQTT_PORT 1883
#endif
#ifndef MQTT_USER
#define MQTT_USER ""
#endif
#ifndef MQTT_PASSWORD
#define MQTT_PASSWORD ""
#endif
#ifndef MQTT_TOPIC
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

struct Settings {
  String wifiSsid;
  String wifiPass;
  String mqttHost;
  uint16_t mqttPort = 1883;
  String mqttUser;
  String mqttPass;
  bool mqttEnabled = true;
  bool cloudEnabled = true;  // 云端远程访问（bat.250886.xyz），App 可关
  String cloudUrl = "https://bat.250886.xyz";
  String deviceSecret;       // 首次开机随机生成存 NVS，App 认领设备用（只经 BLE/局域网暴露）
  String deviceName = "battery-switch";  // mDNS 名：<deviceName>.local
  // 阈值（DESIGN-v3.md §7 默认值，App 可改，改完立即生效）
  float adapterOnV = 10.5f;   // 最高组低于此持续 60s → 开适配器
  float adapterOffV = 11.4f;  // 任一组高于此持续 5min → 关适配器
  float fullV = 12.6f;        // 充满，换下一组
  float chargeMinV = 9.0f;    // 低于此不充、报故障
  uint16_t dwellMin = 15;     // 每组充电最短保持分钟数
};

class SettingsStore {
 public:
  void begin();              // 读 NVS；无记录则用 config.h 出厂默认
  void save() const;         // 写 NVS
  void clearWifi();          // 清 WiFi 凭证（BOOT 长按），其余设置保留
  void factoryReset();       // 清空全部设置命名空间
  Settings& get() { return s_; }
  const Settings& get() const { return s_; }

 private:
  Settings s_;
};

// device_name 清洗成 mDNS 合法名：小写字母/数字/连字符，空则回退默认
String sanitizeDeviceName(const String& name);
