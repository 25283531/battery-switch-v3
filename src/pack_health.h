#pragma once
// 电池报废预警：逐组跟踪健康异常，计次（strike），满 3 次标记"待报废"。
//
// 异常判定（启发式阈值，退役电池个体差异大，宁可多观察、不要误杀）：
//   (a) fast_fall   充满（≥12.6V）后 2 小时内电压跌得明显比同伴快
//                   （跌幅 >1.0V 且比同伴中位跌幅多 0.6V 以上）→ 容量/内阻不行
//   (b) no_full     长时间充电充不满：单次充电会话充入电量远超该组历史典型满充
//                   电量（>2 倍且多 5Ah 以上），或充 6 小时电压涨幅 <0.3V
//   (c) low_vs_peers 静置电压长期明显低于同伴中位数（低 0.8V 以上，连续 3 次
//                   小时检查成立）→ 自放电大或单节损坏
//   (d) undervoltage 电压跌破 9.0V 故障（每次故障事件计 1 次，恢复后才再计）
//
// 满 3 次 → 待报废：退出充电选择（不再继续"煮"坏电池），放电是理想二极管
// 硬件行为、不受影响，电压照常监测上报。HA 侧 binary_sensor 告警。
// 清除标记：往 MQTT 命令主题发 clear_scrap:N（N=1-5）或 clear_scrap:all。
// 计次/标记/典型满充电量都存 NVS，重启不丢。

#include <Arduino.h>

static const int kHealthPackCount = 5;
static const uint8_t kScrapStrikeLimit = 3;

struct PackHealthInfo {
  uint8_t strikes = 0;
  bool scrap = false;          // 待报废标记
  uint16_t faultCount = 0;     // <9.0V 故障事件次数
  char reason[24] = "";        // 最近一次计次原因
};

class PackHealth {
 public:
  void begin();
  // 阈值跟随设置（full_v / charge_min_v），App 改完立即生效
  void setThresholds(float fullV, float faultV) { fullV_ = fullV; faultV_ = faultV; }
  bool isScrap(int packIdx) const { return info_[packIdx].scrap; }
  const PackHealthInfo& info(int packIdx) const { return info_[packIdx]; }

  // 充电会话起止（主逻辑在继电器吸合/断开时调用）
  void onChargeStart(int packIdx, float voltage);
  void onChargeEnd(int packIdx, bool reachedFull, const float voltages[kHealthPackCount]);

  // 每采样周期调用。chargingPack 0=没在充，1-5=组号。
  void update(float dtSec, const float voltages[kHealthPackCount],
              int chargingPack, float chargeA, bool solarPresent);

  void clearScrap(int packIdx);  // -1 = 全部清除（计次清零）

 private:
  struct Persisted {
    uint32_t magic;
    uint32_t version;
    PackHealthInfo info[kHealthPackCount];
    float typicalFullAh[kHealthPackCount];  // 历史典型满充电量（Ah，0=无样本）
  };
  Persisted data_{};
  PackHealthInfo info_[kHealthPackCount];  // 与 data_.info 同步的工作副本
  float fullV_ = 12.6f;
  float faultV_ = 9.0f;

  // 充电会话（RAM，重启丢失可接受）
  int sessionPack_ = -1;
  uint32_t sessionStartMs_ = 0;
  float sessionStartV_ = 0;
  double sessionAh_ = 0;
  bool sessionStrikeGiven_ = false;

  // 充满后跌幅观察（RAM）
  bool fullCheckActive_ = false;
  int fullCheckPack_ = -1;
  uint32_t fullCheckAtMs_ = 0;
  float fullCheckV_[kHealthPackCount] = {};

  // 静置低压检查（RAM）
  uint32_t lastPeerCheckMs_ = 0;
  uint8_t lowStreak_[kHealthPackCount] = {};
  uint32_t lowStrikeCooldownUntilMs_[kHealthPackCount] = {};

  // 欠压事件边沿（RAM）
  bool inFault_[kHealthPackCount] = {};

  void load();
  void save();
  void addStrike(int packIdx, const char* reason);
};
