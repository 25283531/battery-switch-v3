#include "settings.h"

#include <Preferences.h>
#include <esp_system.h>

static const char* kNs = "settings";

void SettingsStore::begin() {
  // 出厂默认（config.h 或空）
  s_.wifiSsid = WIFI_SSID;
  s_.wifiPass = WIFI_PASSWORD;
  s_.mqttHost = MQTT_HOST;
  s_.mqttPort = MQTT_PORT;
  s_.mqttUser = MQTT_USER;
  s_.mqttPass = MQTT_PASSWORD;
  s_.mqttEnabled = true;
  s_.deviceName = "battery-switch";
  s_.adapterOnV = 10.5f;
  s_.adapterOffV = 11.4f;
  s_.fullV = 12.6f;
  s_.chargeMinV = 9.0f;
  s_.dwellMin = 15;

  Preferences prefs;
  if (!prefs.begin(kNs, true)) return;
  if (prefs.isKey("wifi_ssid")) s_.wifiSsid = prefs.getString("wifi_ssid", s_.wifiSsid);
  if (prefs.isKey("wifi_pass")) s_.wifiPass = prefs.getString("wifi_pass", s_.wifiPass);
  if (prefs.isKey("mqtt_host")) s_.mqttHost = prefs.getString("mqtt_host", s_.mqttHost);
  if (prefs.isKey("mqtt_port")) s_.mqttPort = prefs.getUShort("mqtt_port", s_.mqttPort);
  if (prefs.isKey("mqtt_user")) s_.mqttUser = prefs.getString("mqtt_user", s_.mqttUser);
  if (prefs.isKey("mqtt_pass")) s_.mqttPass = prefs.getString("mqtt_pass", s_.mqttPass);
  if (prefs.isKey("mqtt_en")) s_.mqttEnabled = prefs.getBool("mqtt_en", s_.mqttEnabled);
  if (prefs.isKey("dev_name")) s_.deviceName = prefs.getString("dev_name", s_.deviceName);
  if (prefs.isKey("adp_on_v")) s_.adapterOnV = prefs.getFloat("adp_on_v", s_.adapterOnV);
  if (prefs.isKey("adp_off_v")) s_.adapterOffV = prefs.getFloat("adp_off_v", s_.adapterOffV);
  if (prefs.isKey("full_v")) s_.fullV = prefs.getFloat("full_v", s_.fullV);
  if (prefs.isKey("chg_min_v")) s_.chargeMinV = prefs.getFloat("chg_min_v", s_.chargeMinV);
  if (prefs.isKey("dwell_min")) s_.dwellMin = prefs.getUShort("dwell_min", s_.dwellMin);
  if (prefs.isKey("cloud_en")) s_.cloudEnabled = prefs.getBool("cloud_en", s_.cloudEnabled);
  if (prefs.isKey("cloud_url")) s_.cloudUrl = prefs.getString("cloud_url", s_.cloudUrl);
  if (prefs.isKey("dev_secret")) s_.deviceSecret = prefs.getString("dev_secret", "");
  if (s_.deviceSecret.length() != 32) {
    // 首次开机生成设备密钥（32 位十六进制），存 NVS，恢复出厂后重新生成
    char buf[33];
    for (int i = 0; i < 32; i++) buf[i] = "0123456789abcdef"[esp_random() & 0xF];
    buf[32] = '\0';
    s_.deviceSecret = buf;
    Preferences w;
    if (w.begin(kNs, false)) { w.putString("dev_secret", s_.deviceSecret); w.end(); }
  }
  prefs.end();
  s_.deviceName = sanitizeDeviceName(s_.deviceName);
}

void SettingsStore::save() const {
  Preferences prefs;
  if (!prefs.begin(kNs, false)) return;
  prefs.putString("wifi_ssid", s_.wifiSsid);
  prefs.putString("wifi_pass", s_.wifiPass);
  prefs.putString("mqtt_host", s_.mqttHost);
  prefs.putUShort("mqtt_port", s_.mqttPort);
  prefs.putString("mqtt_user", s_.mqttUser);
  prefs.putString("mqtt_pass", s_.mqttPass);
  prefs.putBool("mqtt_en", s_.mqttEnabled);
  prefs.putString("dev_name", s_.deviceName);
  prefs.putFloat("adp_on_v", s_.adapterOnV);
  prefs.putFloat("adp_off_v", s_.adapterOffV);
  prefs.putFloat("full_v", s_.fullV);
  prefs.putFloat("chg_min_v", s_.chargeMinV);
  prefs.putUShort("dwell_min", s_.dwellMin);
  prefs.putBool("cloud_en", s_.cloudEnabled);
  prefs.putString("cloud_url", s_.cloudUrl);
  prefs.putString("dev_secret", s_.deviceSecret);
  prefs.end();
}

void SettingsStore::clearWifi() {
  s_.wifiSsid = "";
  s_.wifiPass = "";
  save();
}

void SettingsStore::factoryReset() {
  Preferences prefs;
  if (prefs.begin(kNs, false)) {
    prefs.clear();
    prefs.end();
  }
}

String sanitizeDeviceName(const String& name) {
  String out;
  for (size_t i = 0; i < name.length() && out.length() < 32; i++) {
    char c = name[i];
    if (c >= 'A' && c <= 'Z') c = c - 'A' + 'a';
    if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-') out += c;
    else if (c == '_' || c == ' ') out += '-';
  }
  while (out.startsWith("-")) out.remove(0, 1);
  while (out.endsWith("-")) out.remove(out.length() - 1);
  return out.length() ? out : String("battery-switch");
}
