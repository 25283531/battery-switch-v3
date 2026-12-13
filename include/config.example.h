#pragma once
// 复制本文件为 include/config.h 并填入自己的 WiFi / MQTT 信息。
// include/config.h 已被 .gitignore 忽略，不会提交到仓库。
// 不建 config.h 也能编译运行：WiFi/MQTT 自动禁用，只走串口日志（台架调试用）。

#define WIFI_SSID     "your-wifi-ssid"
#define WIFI_PASSWORD "your-wifi-password"

#define MQTT_HOST     "192.168.1.10"   // Home Assistant / MQTT broker 地址
#define MQTT_PORT     1883
#define MQTT_USER     ""               // 无账号密码就留空
#define MQTT_PASSWORD ""
#define MQTT_TOPIC    "battery_switch/state"
