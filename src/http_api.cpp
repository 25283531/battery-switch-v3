#include "http_api.h"

#include <WebServer.h>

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
  s.onNotFound([this]() {
    impl_->server.send(404, "application/json", "{\"ok\":false,\"error\":\"not found\"}");
  });
  s.begin();
}

void HttpApi::loop() {
  if (impl_) impl_->server.handleClient();
}
