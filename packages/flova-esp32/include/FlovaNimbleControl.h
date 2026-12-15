#pragma once

#include <NimBLEDevice.h>
#include <protocomm.h>

// Only the GATT transport changes. Protocomm still owns the Security 1 session.
class FlovaNimbleControl : private NimBLEServerCallbacks, private NimBLECharacteristicCallbacks {
 public:
  bool start(protocomm_t* pc, const char* name) {
    pc_ = pc;
    NimBLEDevice::init(name);
    auto server = NimBLEDevice::createServer();
    server->setCallbacks(this, false);
    server->advertiseOnDisconnect(true);
    auto service = server->createService("9eb1ff00-0c19-d4a7-8142-b41ae809bd52");
    for (size_t i = 0; i < 3; ++i) {
      char uuid[] = "9eb1ff51-0c19-d4a7-8142-b41ae809bd52";
      uuid[7] += i;
      auto ch = service->createCharacteristic(uuid, NIMBLE_PROPERTY::READ | NIMBLE_PROPERTY::WRITE);
      channels_[i] = ch;
      ch->setCallbacks(this);
      auto desc = ch->createDescriptor("2901", NIMBLE_PROPERTY::READ);
      desc->setValue(reinterpret_cast<const uint8_t*>(names_[i]), strlen(names_[i]));
    }
    service->start();
    auto adv = NimBLEDevice::getAdvertising();
    adv->addServiceUUID(service->getUUID());
    adv->setScanResponse(true);
    return adv->start();
  }

  void stop() {
    NimBLEDevice::deinit(true);
    pc_ = nullptr;
  }

 private:
  void onConnect(NimBLEServer*, ble_gap_conn_desc* peer) override {
    if (protocomm_open_session(pc_, peer->conn_handle) == ESP_OK) session_ = peer->conn_handle;
  }

  void onDisconnect(NimBLEServer*, ble_gap_conn_desc* peer) override {
    if (session_ != peer->conn_handle) return;
    protocomm_close_session(pc_, session_);
    session_ = BLE_HS_CONN_HANDLE_NONE;
    for (auto ch : channels_) ch->setValue(nullptr, 0);
  }

  void onWrite(NimBLECharacteristic* ch, ble_gap_conn_desc* peer) override {
    if (peer->conn_handle != session_) return;
    for (size_t i = 0; i < 3; ++i) {
      if (channels_[i] != ch) continue;
      auto request = ch->getValue();
      uint8_t* response = nullptr;
      ssize_t length = 0;
      const auto result = protocomm_req_handle(pc_, names_[i], session_, request.data(),
                                              request.size(), &response, &length);
      if (result == ESP_OK && length > 0) ch->setValue(response, length);
      else ch->setValue(nullptr, 0);
      free(response);
      break;
    }
  }

  protocomm_t* pc_ = nullptr;
  uint16_t session_ = BLE_HS_CONN_HANDLE_NONE;
  const char* names_[3] = {"prov-session", "proto-ver", "flova-control"};
  NimBLECharacteristic* channels_[3] = {};
};
