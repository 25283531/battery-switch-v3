#pragma once
// 电量统计：功率积分 → 日/周/月/年发电量、用电量、供电来源归属，NVS 持久化。
//
// - 发电量 solarWh = ∫ CHARGE_BUS 电压 × 充电电流 dt（仅充电继电器吸合且电流为正时积分）
// - 用电量 loadWh  = ∫ LOAD_BUS 电压 × 放电电流 dt
// - 适配器那路没有电流传感器，负载电量按供电状态归属：适配器开着且其电压明显高于
//   最高电池组（实际在供电）时记 adapterWh，否则记 batteryWh。
// - 周期：本地时间（NTP，UTC+8），日 = 自然日，周 = ISO 周（周一至周日），
//   月 = 自然月，年 = 自然年。每个周期保存"当前期"和"上一个完整期"两份。
// - NTP 不可用时不做周期翻转，继续累加，timeValid=false 上报，数据不丢。
// - 每 5 分钟存一次 NVS，周期翻转时立即存；重启不丢总量。

#include <Arduino.h>

struct PeriodAgg {
  double solarWh = 0;    // 太阳能发电量
  double loadWh = 0;     // 负载用电量
  double adapterWh = 0;  // 其中由适配器供的
  double batteryWh = 0;  // 其中由电池供的（太阳能经电池转手也在里面）
};

struct EnergySnapshot {
  PeriodAgg day, week, month, year;          // 当前期
  PeriodAgg lastDay, lastWeek, lastMonth, lastYear;  // 上一个完整期
  double solarTotalWh = 0;    // 累计发电量（HA total_increasing 用）
  double loadTotalWh = 0;     // 累计用电量
  double adapterTotalWh = 0;  // 累计适配器供电量
  bool timeValid = false;     // NTP 是否已同步
};

class EnergyStats {
 public:
  void begin();
  // 每采样周期调用一次。dtSec 为距上次调用的秒数。
  // charging = 充电继电器已吸合；adapterSupplying = 适配器开着且实际在供电。
  void update(float dtSec, float chargeBusV, float chargeA, bool charging,
              float loadBusV, float dischargeA, bool adapterSupplying);
  const EnergySnapshot& snapshot() const { return snap_; }
  void save();  // 立即持久化

  // 供电占比：分母 = 发电量 + 适配器供电量（见 README 说明）
  static float solarSharePct(const PeriodAgg& p) {
    double denom = p.solarWh + p.adapterWh;
    return denom > 0.01 ? (float)(p.solarWh / denom * 100.0) : 0.0f;
  }
  static float adapterSharePct(const PeriodAgg& p) {
    double denom = p.solarWh + p.adapterWh;
    return denom > 0.01 ? (float)(p.adapterWh / denom * 100.0) : 0.0f;
  }

 private:
  struct Persisted {
    uint32_t magic;
    uint32_t version;
    int32_t dayKey, weekKey, monthKey, yearKey;  // 0 = 尚未对过时
    PeriodAgg day, week, month, year;
    PeriodAgg lastDay, lastWeek, lastMonth, lastYear;
    double solarTotalWh, loadTotalWh, adapterTotalWh;
  };
  Persisted data_{};
  EnergySnapshot snap_{};
  uint32_t lastSaveMs_ = 0;

  void load();
  void checkRollover();
  void refreshSnapshot();
};
