#include "http_api.h"

#include <WebServer.h>
#include <Update.h>

struct HttpApi::Impl {
  WebServer server{80};
  JsonProvider stateJson;
  JsonProvider settingsJson;
  JsonHandler applySettings;
  JsonHandler applyCommand;
  JsonProvider statusPageHtml;
};

void HttpApi::begin(JsonProvider stateJson, JsonProvider settingsJson,
                    JsonHandler applySettings, JsonHandler applyCommand,
                    JsonProvider statusPageHtml) {
  impl_ = new Impl();
  impl_->stateJson = stateJson;
  impl_->settingsJson = settingsJson;
  impl_->applySettings = applySettings;
  impl_->applyCommand = applyCommand;
  impl_->statusPageHtml = statusPageHtml;
  WebServer& s = impl_->server;

  s.on("/", HTTP_GET, [this]() {
    impl_->server.send(200, "text/html; charset=utf-8", impl_->statusPageHtml());
  });
  s.on("/api/state", HTTP_GET, [this]() {
    impl_->server.send(200, "application/json", impl_->stateJson());
  });
  s.on("/api/settings", HTTP_GET, [this]() {
    impl_->server.send(200, "application/json", impl_->settingsJson());
  });
  s.on("/api/settings", HTTP_POST, [this]() {
    String err;
    if (impl_->applySettings(impl_->server.arg("plain"), err)) {
      impl_->server.send(200, "application/json", "{\"ok\":true}");
    } else {
      impl_->server.send(400, "application/json",
                         String("{\"ok\":false,\"error\":\"") + err + "\"}");
    }
  });
  s.on("/api/cmd", HTTP_POST, [this]() {
    String err;
    if (impl_->applyCommand(impl_->server.arg("plain"), err)) {
      impl_->server.send(200, "application/json", "{\"ok\":true}");
    } else {
      impl_->server.send(400, "application/json",
                         String("{\"ok\":false,\"error\":\"") + err + "\"}");
    }
  });
  // 在线升级：浏览器开 /update 选 firmware.bin 上传，写备用 OTA 槽后自动重启。
  // 只接受 app 镜像（Update 库校验魔数/校验和），失败不影响当前固件。
  s.on("/update", HTTP_GET, [this]() {
    impl_->server.send(200, "text/html; charset=utf-8",
        "<!DOCTYPE html><html lang=\"zh\"><head><meta charset=\"utf-8\">"
        "<meta name=\"viewport\" content=\"width=device-width,initial-scale=1\">"
        "<title>固件升级</title></head><body style=\"font-family:sans-serif;margin:16px\">"
        "<h2>固件在线升级</h2><p>选择 firmware.bin 上传，完成后设备自动重启。"
        "升级期间不要断电。</p>"
        "<form method=POST action=/update enctype=multipart/form-data>"
        "<input type=file name=firmware accept=.bin> "
        "<input type=submit value=开始升级></form></body></html>");
  });
  s.on("/update", HTTP_POST,
       [this]() {
         bool ok = !Update.hasError();
         impl_->server.send(ok ? 200 : 500, "text/html; charset=utf-8",
             ok ? "<meta charset=utf-8>升级成功，设备重启中…"
                : "<meta charset=utf-8>升级失败，当前固件未受影响");
         if (ok) { delay(500); ESP.restart(); }
       },
       [this]() {
         HTTPUpload& up = impl_->server.upload();
         if (up.status == UPLOAD_FILE_START) {
           Serial.printf("[ota] start %s\n", up.filename.c_str());
           if (!Update.begin(UPDATE_SIZE_UNKNOWN)) Update.printError(Serial);
         } else if (up.status == UPLOAD_FILE_WRITE) {
           if (Update.write(up.buf, up.currentSize) != up.currentSize)
             Update.printError(Serial);
         } else if (up.status == UPLOAD_FILE_END) {
           if (Update.end(true)) Serial.printf("[ota] done %u bytes\n", up.totalSize);
           else Update.printError(Serial);
         }
       });
  s.onNotFound([this]() {
    impl_->server.send(404, "application/json", "{\"ok\":false,\"error\":\"not found\"}");
  });
  s.begin();
}

void HttpApi::loop() {
  if (impl_) impl_->server.handleClient();
}
