#pragma once
// BLE 服务（NimBLE）：常开广播 "BatterySwitch-XXXX"，供安卓 App 蓝牙配网 + 近场控制。
// 协议见 docs/PROTOCOL.md。收到写请求只入队，由主循环取走处理（不在 BLE 回调里
// 做 NVS/WiFi 等耗时操作）。

#include <Arduino.h>

class BleService {
 public:
  struct Impl;  // 定义在 ble_service.cpp

  // name 形如 "BatterySwitch-A1B2"
  void begin(const String& name);
  bool connected() const;

  // 主循环轮询取待处理写请求；有则填入 out 并返回 true
  bool takeProvision(String& out);
  bool takeSettings(String& out);
  bool takeCommand(String& out);

  // 更新特征值并在连接时 notify
  void notifyState(const String& json);
  void notifyInfo(const String& json);
  void setSettingsValue(const String& json);  // 只更新可读值，不 notify

 private:
  Impl* impl_ = nullptr;
};
