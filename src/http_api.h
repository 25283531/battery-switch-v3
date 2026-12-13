#pragma once
// 局域网 HTTP API（无 HA 家庭用安卓 App / 浏览器访问，协议见 docs/PROTOCOL.md）。
//   GET  /api/state     完整状态 JSON（电量分期、供电占比、健康计次）
//   GET  /api/settings  设置 JSON（密码不回传，只给 pass_set）
//   POST /api/settings  写设置（JSON body），立即生效并存 NVS
//   POST /api/cmd       命令 JSON（clear_scrap / reboot / factory_reset）
//   GET  /              简单中文状态页
// mDNS：<device_name>.local（默认 battery-switch.local），由主程序在 WiFi 连上后启动。

#include <Arduino.h>
#include <functional>

class HttpApi {
 public:
  using JsonProvider = std::function<String()>;
  // 返回 true 表示已接受；err 填错误信息
  using JsonHandler = std::function<bool(const String& body, String& err)>;

  void begin(JsonProvider stateJson, JsonProvider settingsJson,
             JsonHandler applySettings, JsonHandler applyCommand,
             JsonProvider statusPageHtml);
  void loop();  // 主循环里调用（WiFi 未连时内部直接返回也无妨）

 private:
  struct Impl;
  Impl* impl_ = nullptr;
};
