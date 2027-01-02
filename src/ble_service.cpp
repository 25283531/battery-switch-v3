#include "ble_service.h"

#include <NimBLEDevice.h>

// GATT UUID（docs/PROTOCOL.md，App 按此对接，不要改）
static const char* kServiceUuid   = "7A3B0001-4C5D-4E6F-8A9B-0C1D2E3F4A5B";
static const char* kProvisionUuid = "7A3B0002-4C5D-4E6F-8A9B-0C1D2E3F4A5B";
static const char* kStateUuid     = "7A3B0003-4C5D-4E6F-8A9B-0C1D2E3F4A5B";
static const char* kSettingsUuid  = "7A3B0004-4C5D-4E6F-8A9B-0C1D2E3F4A5B";
static const char* kCommandUuid   = "7A3B0005-4C5D-4E6F-8A9B-0C1D2E3F4A5B";
static const char* kInfoUuid      = "7A3B0006-4C5D-4E6F-8A9B-0C1D2E3F4A5B";

struct BleService::Impl {
  NimBLEServer* server = nullptr;
  NimBLECharacteristic* stateChr = nullptr;
  NimBLECharacteristic* settingsChr = nullptr;
  NimBLECharacteristic* infoChr = nullptr;
  // 写请求队列（单槽：App 一次只发一条，主循环 10ms 内取走）
  volatile bool hasProvision = false;
  volatile bool hasSettings = false;
  volatile bool hasCommand = false;
  String provision;
  String settings;
  String command;
};

namespace {

class WriteCallbacks : public NimBLECharacteristicCallbacks {
 public:
  WriteCallbacks(BleService::Impl* impl, int which) : impl_(impl), which_(which) {}
  void onWrite(NimBLECharacteristic* chr, NimBLEConnInfo& /*connInfo*/) override {
    std::string v = chr->getValue();
    String s(v.c_str(), v.length());
    switch (which_) {
      case 0: impl_->provision = s; impl_->hasProvision = true; break;
      case 1: impl_->settings = s; impl_->hasSettings = true; break;
      case 2: impl_->command = s; impl_->hasCommand = true; break;
    }
  }

 private:
  BleService::Impl* impl_;
  int which_;  // 0=配网 1=设置 2=命令
};

class ServerCallbacks : public NimBLEServerCallbacks {
  void onDisconnect(NimBLEServer* /*server*/, NimBLEConnInfo& /*connInfo*/,
                    int /*reason*/) override {
    // 断开后恢复广播，App 随时能再连（配网/近场控制）
    NimBLEDevice::startAdvertising();
  }
};

}  // namespace

void BleService::begin(const String& name) {
  impl_ = new Impl();
  NimBLEDevice::init(name.c_str());
  NimBLEDevice::setMTU(517);  // 状态/设置 JSON 一帧发完，免分片
  NimBLEServer* server = NimBLEDevice::createServer();
  impl_->server = server;
  server->setCallbacks(new ServerCallbacks());

  NimBLEService* svc = server->createService(kServiceUuid);

  NimBLECharacteristic* provision = svc->createCharacteristic(
      kProvisionUuid, NIMBLE_PROPERTY::WRITE);
  provision->setCallbacks(new WriteCallbacks(impl_, 0));

  impl_->stateChr = svc->createCharacteristic(
      kStateUuid, NIMBLE_PROPERTY::READ | NIMBLE_PROPERTY::NOTIFY);

  impl_->settingsChr = svc->createCharacteristic(
      kSettingsUuid,
      NIMBLE_PROPERTY::READ | NIMBLE_PROPERTY::WRITE | NIMBLE_PROPERTY::NOTIFY);
  impl_->settingsChr->setCallbacks(new WriteCallbacks(impl_, 1));

  NimBLECharacteristic* command = svc->createCharacteristic(
      kCommandUuid, NIMBLE_PROPERTY::WRITE);
  command->setCallbacks(new WriteCallbacks(impl_, 2));

  impl_->infoChr = svc->createCharacteristic(
      kInfoUuid, NIMBLE_PROPERTY::READ | NIMBLE_PROPERTY::NOTIFY);

  svc->start();

  // 广播包只有 31 字节：128 位 UUID(18B)+标志位放广播包，
  // 设备名(18 字符)放扫描响应包。混在一个包里会超长导致广播起不来
  // （2027-01-02 实机：日志打印 advertising 但手机扫不到）。
  NimBLEAdvertising* adv = NimBLEDevice::getAdvertising();
  NimBLEAdvertisementData advData;
  advData.setFlags(BLE_HS_ADV_F_DISC_GEN | BLE_HS_ADV_F_BREDR_UNSUP);
  advData.addServiceUUID(kServiceUuid);
  adv->setAdvertisementData(advData);
  NimBLEAdvertisementData scanData;
  scanData.setName(name.c_str());
  adv->setScanResponseData(scanData);
  adv->enableScanResponse(true);
  bool ok = NimBLEDevice::startAdvertising();
  Serial.printf("[ble] advertising as %s (%s)\n", name.c_str(), ok ? "ok" : "FAILED");
}

bool BleService::connected() const {
  return impl_ && impl_->server && impl_->server->getConnectedCount() > 0;
}

bool BleService::takeProvision(String& out) {
  if (!impl_ || !impl_->hasProvision) return false;
  out = impl_->provision;
  impl_->hasProvision = false;
  return true;
}

bool BleService::takeSettings(String& out) {
  if (!impl_ || !impl_->hasSettings) return false;
  out = impl_->settings;
  impl_->hasSettings = false;
  return true;
}

bool BleService::takeCommand(String& out) {
  if (!impl_ || !impl_->hasCommand) return false;
  out = impl_->command;
  impl_->hasCommand = false;
  return true;
}

void BleService::notifyState(const String& json) {
  if (!impl_ || !impl_->stateChr) return;
  impl_->stateChr->setValue(json.c_str());
  if (connected()) impl_->stateChr->notify();
}

void BleService::notifyInfo(const String& json) {
  if (!impl_ || !impl_->infoChr) return;
  impl_->infoChr->setValue(json.c_str());
  if (connected()) impl_->infoChr->notify();
}

void BleService::setSettingsValue(const String& json) {
  if (!impl_ || !impl_->settingsChr) return;
  impl_->settingsChr->setValue(json.c_str());
  if (connected()) impl_->settingsChr->notify();
}
