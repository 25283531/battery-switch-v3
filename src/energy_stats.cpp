#include "energy_stats.h"

#include <Preferences.h>
#include <time.h>

static const uint32_t kMagic = 0x42535733;  // "BSW3"
static const uint32_t kVersion = 1;
static const uint32_t kSaveIntervalMs = 5UL * 60 * 1000;

void EnergyStats::begin() {
  load();
  refreshSnapshot();
}

void EnergyStats::load() {
  Preferences prefs;
  prefs.begin("energy", true);
  size_t len = prefs.getBytesLength("agg");
  if (len == sizeof(Persisted)) {
    prefs.getBytes("agg", &data_, sizeof(Persisted));
    if (data_.magic != kMagic || data_.version != kVersion) {
      data_ = Persisted{};
    }
  } else {
    data_ = Persisted{};
  }
  prefs.end();
  data_.magic = kMagic;
  data_.version = kVersion;
}

void EnergyStats::save() {
  Preferences prefs;
  prefs.begin("energy", false);
  prefs.putBytes("agg", &data_, sizeof(Persisted));
  prefs.end();
  lastSaveMs_ = millis();
}

static bool localTime(struct tm& out) {
  time_t now = time(nullptr);
  if (now < 1704067200) return false;  // 2024-01-01 之前视为未同步
  localtime_r(&now, &out);
  return true;
}

void EnergyStats::checkRollover() {
  struct tm t;
  if (!localTime(t)) {
    snap_.timeValid = false;
    return;  // 没对时就不翻转，继续累加，数据不丢
  }
  snap_.timeValid = true;

  int32_t dayKey = (t.tm_year + 1900) * 10000 + (t.tm_mon + 1) * 100 + t.tm_mday;
  char weekBuf[8];
  strftime(weekBuf, sizeof(weekBuf), "%G%V", &t);  // ISO 年+周（周一至周日）
  int32_t weekKey = atoi(weekBuf);
  int32_t monthKey = (t.tm_year + 1900) * 100 + (t.tm_mon + 1);
  int32_t yearKey = t.tm_year + 1900;

  bool changed = false;
  // 首次对时（key=0）：只记下当前周期，已累加的数据保留在本期，不清零
  if (data_.dayKey == 0) {
    data_.dayKey = dayKey;
    data_.weekKey = weekKey;
    data_.monthKey = monthKey;
    data_.yearKey = yearKey;
    changed = true;
  } else {
    if (dayKey != data_.dayKey) {
      data_.lastDay = data_.day;
      data_.day = PeriodAgg{};
      data_.dayKey = dayKey;
      changed = true;
    }
    if (weekKey != data_.weekKey) {
      data_.lastWeek = data_.week;
      data_.week = PeriodAgg{};
      data_.weekKey = weekKey;
      changed = true;
    }
    if (monthKey != data_.monthKey) {
      data_.lastMonth = data_.month;
      data_.month = PeriodAgg{};
      data_.monthKey = monthKey;
      changed = true;
    }
    if (yearKey != data_.yearKey) {
      data_.lastYear = data_.year;
      data_.year = PeriodAgg{};
      data_.yearKey = yearKey;
      changed = true;
    }
  }
  if (changed) save();
}

void EnergyStats::update(float dtSec, float chargeBusV, float chargeA, bool charging,
                         float loadBusV, float dischargeA, bool adapterSupplying) {
  if (dtSec <= 0 || dtSec > 3600) dtSec = 0;  // 时钟异常时不积分，避免跳变

  double solarInc = 0, loadInc = 0;
  if (charging && chargeA > 0) {
    solarInc = (double)chargeBusV * chargeA * dtSec / 3600.0;
  }
  if (dischargeA > 0) {
    loadInc = (double)loadBusV * dischargeA * dtSec / 3600.0;
  }

  PeriodAgg* periods[4] = {&data_.day, &data_.week, &data_.month, &data_.year};
  for (PeriodAgg* p : periods) {
    p->solarWh += solarInc;
    p->loadWh += loadInc;
    if (adapterSupplying) p->adapterWh += loadInc;
    else p->batteryWh += loadInc;
  }
  data_.solarTotalWh += solarInc;
  data_.loadTotalWh += loadInc;
  if (adapterSupplying) data_.adapterTotalWh += loadInc;

  checkRollover();
  refreshSnapshot();

  if (millis() - lastSaveMs_ >= kSaveIntervalMs) save();
}

void EnergyStats::refreshSnapshot() {
  snap_.day = data_.day;
  snap_.week = data_.week;
  snap_.month = data_.month;
  snap_.year = data_.year;
  snap_.lastDay = data_.lastDay;
  snap_.lastWeek = data_.lastWeek;
  snap_.lastMonth = data_.lastMonth;
  snap_.lastYear = data_.lastYear;
  snap_.solarTotalWh = data_.solarTotalWh;
  snap_.loadTotalWh = data_.loadTotalWh;
  snap_.adapterTotalWh = data_.adapterTotalWh;
}
