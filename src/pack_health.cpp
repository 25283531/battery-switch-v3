#include "pack_health.h"

#include <Preferences.h>
#include <string.h>

static const uint32_t kMagic = 0x42535748;  // "BSWH"
static const uint32_t kVersion = 1;

static const float kVFull = 12.6f;
static const float kVFault = 9.0f;
static const float kVEmpty = 2.0f;
static const uint32_t kFullCheckDelayMs = 2UL * 60 * 60 * 1000;   // 充满后 2 小时查跌幅
static const float kFastFallDropV = 1.0f;                          // 跌幅绝对门槛
static const float kFastFallPeerMarginV = 0.6f;                    // 比同伴多跌的门槛
static const uint32_t kNoFullSessionMs = 6UL * 60 * 60 * 1000;     // 充 6 小时还涨不动
static const float kNoFullRiseV = 0.3f;
static const float kLowVsPeersV = 0.8f;                            // 低于中位数 0.8V
static const uint32_t kPeerCheckIntervalMs = 60UL * 60 * 1000;     // 每小时查一次
static const uint32_t kLowStrikeCooldownMs = 24UL * 60 * 60 * 1000;

void PackHealth::begin() {
  load();
  for (int i = 0; i < kHealthPackCount; i++) {
    info_[i] = data_.info[i];
    if (info_[i].scrap) {
      Serial.printf("[health] BAT%d marked pending-scrap (strikes=%u, last=%s)\n",
                    i + 1, info_[i].strikes, info_[i].reason);
    }
  }
}

void PackHealth::load() {
  Preferences prefs;
  prefs.begin("health", true);
  if (prefs.getBytesLength("packs") == sizeof(Persisted)) {
    prefs.getBytes("packs", &data_, sizeof(Persisted));
    if (data_.magic != kMagic || data_.version != kVersion) data_ = Persisted{};
  } else {
    data_ = Persisted{};
  }
  prefs.end();
  data_.magic = kMagic;
  data_.version = kVersion;
}

void PackHealth::save() {
  for (int i = 0; i < kHealthPackCount; i++) data_.info[i] = info_[i];
  Preferences prefs;
  prefs.begin("health", false);
  prefs.putBytes("packs", &data_, sizeof(Persisted));
  prefs.end();
}

void PackHealth::addStrike(int packIdx, const char* reason) {
  PackHealthInfo& h = info_[packIdx];
  if (h.strikes < 255) h.strikes++;
  strncpy(h.reason, reason, sizeof(h.reason) - 1);
  h.reason[sizeof(h.reason) - 1] = '\0';
  if (h.strikes >= kScrapStrikeLimit) h.scrap = true;
  Serial.printf("[health] BAT%d strike %u/%u reason=%s%s\n", packIdx + 1,
                h.strikes, kScrapStrikeLimit, reason,
                h.scrap ? " -> PENDING SCRAP, excluded from charging" : "");
  save();
}

void PackHealth::clearScrap(int packIdx) {
  for (int i = 0; i < kHealthPackCount; i++) {
    if (packIdx >= 0 && i != packIdx) continue;
    info_[i].strikes = 0;
    info_[i].scrap = false;
    info_[i].reason[0] = '\0';
    Serial.printf("[health] BAT%d scrap mark cleared\n", i + 1);
  }
  save();
}

void PackHealth::onChargeStart(int packIdx, float voltage) {
  sessionPack_ = packIdx;
  sessionStartMs_ = millis();
  sessionStartV_ = voltage;
  sessionAh_ = 0;
  sessionStrikeGiven_ = false;
  // 新的充电开始，取消该组未完成的充满跌幅观察（电压轨迹已被充电改写）
  if (fullCheckActive_ && fullCheckPack_ == packIdx) fullCheckActive_ = false;
}

void PackHealth::onChargeEnd(int packIdx, bool reachedFull,
                             const float voltages[kHealthPackCount]) {
  if (sessionPack_ == packIdx) {
    // 从明显未满充到满的会话，记为该组典型满充电量样本（指数平均）
    if (reachedFull && sessionStartV_ < 11.8f && sessionAh_ > 0.5) {
      float& typical = data_.typicalFullAh[packIdx];
      typical = (typical <= 0) ? (float)sessionAh_
                               : typical * 0.7f + (float)sessionAh_ * 0.3f;
      save();
    }
    sessionPack_ = -1;
  }
  if (reachedFull) {
    // 安排 2 小时后查跌幅，快照当前各组电压作对照
    fullCheckActive_ = true;
    fullCheckPack_ = packIdx;
    fullCheckAtMs_ = millis() + kFullCheckDelayMs;
    for (int i = 0; i < kHealthPackCount; i++) fullCheckV_[i] = voltages[i];
  }
}

static float medianOf(const float* v, int n) {
  float tmp[kHealthPackCount];
  int m = 0;
  for (int i = 0; i < n; i++) if (v[i] >= kVEmpty) tmp[m++] = v[i];
  if (m == 0) return 0;
  for (int i = 0; i < m; i++)
    for (int j = i + 1; j < m; j++)
      if (tmp[j] < tmp[i]) { float t = tmp[i]; tmp[i] = tmp[j]; tmp[j] = t; }
  return (m % 2) ? tmp[m / 2] : (tmp[m / 2 - 1] + tmp[m / 2]) / 2.0f;
}

void PackHealth::update(float dtSec, const float voltages[kHealthPackCount],
                        int chargingPack, float chargeA, bool solarPresent) {
  uint32_t now = millis();

  // (d) 欠压故障事件：进入 <9.0V 计一次，恢复到 >9.5V 后才允许再计
  for (int i = 0; i < kHealthPackCount; i++) {
    bool connected = voltages[i] >= kVEmpty;
    if (connected && voltages[i] < kVFault && !inFault_[i]) {
      inFault_[i] = true;
      info_[i].faultCount++;
      addStrike(i, "undervoltage");
    } else if (voltages[i] > 9.5f) {
      inFault_[i] = false;
    }
  }

  // (b) 充不满：会话电量/时长异常
  if (sessionPack_ >= 0 && chargingPack == sessionPack_ + 1) {
    if (chargeA > 0) sessionAh_ += (double)chargeA * dtSec / 3600.0;
    if (!sessionStrikeGiven_ && voltages[sessionPack_] < 12.4f) {
      float typical = data_.typicalFullAh[sessionPack_];
      bool ahAnomaly = typical > 0 && sessionAh_ > 2.0 * typical &&
                       sessionAh_ > typical + 5.0;
      bool timeAnomaly = (now - sessionStartMs_ >= kNoFullSessionMs) &&
                         (voltages[sessionPack_] - sessionStartV_ < kNoFullRiseV);
      if (ahAnomaly || timeAnomaly) {
        sessionStrikeGiven_ = true;
        addStrike(sessionPack_, "no_full");
      }
    }
  }

  // (a) 充满后跌幅异常
  if (fullCheckActive_ && (int32_t)(now - fullCheckAtMs_) >= 0) {
    fullCheckActive_ = false;
    int p = fullCheckPack_;
    if (voltages[p] >= kVEmpty && chargingPack != p + 1) {
      float drop = fullCheckV_[p] - voltages[p];
      float peerDrops[kHealthPackCount];
      for (int i = 0; i < kHealthPackCount; i++) {
        peerDrops[i] = (i == p || voltages[i] < kVEmpty)
                           ? -100.0f  // 排除自身和未接的组
                           : fullCheckV_[i] - voltages[i];
      }
      // 同伴中位跌幅（只算有效值）
      float valid[kHealthPackCount];
      int m = 0;
      for (int i = 0; i < kHealthPackCount; i++)
        if (peerDrops[i] > -50.0f) valid[m++] = peerDrops[i];
      float peerMedian = 0;
      if (m > 0) {
        for (int i = 0; i < m; i++)
          for (int j = i + 1; j < m; j++)
            if (valid[j] < valid[i]) { float t = valid[i]; valid[i] = valid[j]; valid[j] = t; }
        peerMedian = (m % 2) ? valid[m / 2] : (valid[m / 2 - 1] + valid[m / 2]) / 2.0f;
      }
      if (drop > kFastFallDropV && drop > peerMedian + kFastFallPeerMarginV) {
        addStrike(p, "fast_fall");
      }
    }
  }

  // (c) 静置电压长期低于同伴：每小时查，连续 3 次成立计一次，24 小时冷却
  if (now - lastPeerCheckMs_ >= kPeerCheckIntervalMs) {
    lastPeerCheckMs_ = now;
    float median = medianOf(voltages, kHealthPackCount);
    for (int i = 0; i < kHealthPackCount; i++) {
      bool connected = voltages[i] >= kVEmpty;
      bool isChargingThis = (chargingPack == i + 1);
      if (connected && !isChargingThis && !solarPresent &&
          voltages[i] < median - kLowVsPeersV) {
        if (++lowStreak_[i] >= 3 &&
            (int32_t)(now - lowStrikeCooldownUntilMs_[i]) >= 0) {
          lowStreak_[i] = 0;
          lowStrikeCooldownUntilMs_[i] = now + kLowStrikeCooldownMs;
          addStrike(i, "low_vs_peers");
        }
      } else {
        lowStreak_[i] = 0;
      }
    }
  }
}
