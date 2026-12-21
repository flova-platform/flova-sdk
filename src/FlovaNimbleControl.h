#pragma once

#include <stdlib.h>
#include <string.h>

#include <NimBLEDevice.h>
#include <protocomm.h>

// Only the GATT transport changes. Protocomm still owns the Security 1 session.
class FlovaNimbleControl : private NimBLEServerCallbacks, private NimBLECharacteristicCallbacks {
 public:
  bool start(protocomm_t* pc, const char* name) {
    if (!pc || !name) return false;
    pc_ = pc;
    NimBLEDevice::init(name);
    started_ = true;
    auto server = NimBLEDevice::createServer();
    if (!server) { stop(); return false; }
    server->setCallbacks(this, false);
    server->advertiseOnDisconnect(true);
    auto service = server->createService("9eb1ff00-0c19-d4a7-8142-b41ae809bd52");
    if (!service) { stop(); return false; }
    for (size_t i = 0; i < 3; ++i) {
      char uuid[] = "9eb1ff51-0c19-d4a7-8142-b41ae809bd52";
      uuid[7] = static_cast<char>(uuid[7] + i);
      auto ch = service->createCharacteristic(uuid, NIMBLE_PROPERTY::READ | NIMBLE_PROPERTY::WRITE);
      if (!ch) { stop(); return false; }
      channels_[i] = ch;
      ch->setCallbacks(this);
      auto desc = ch->createDescriptor("2901", NIMBLE_PROPERTY::READ);
      if (!desc) { stop(); return false; }
      desc->setValue(reinterpret_cast<const uint8_t*>(names_[i]), strlen(names_[i]));
    }
    service->start();
    auto adv = NimBLEDevice::getAdvertising();
    if (!adv) { stop(); return false; }
    adv->addServiceUUID(service->getUUID());
    adv->setScanResponse(true);
    if (!adv->start()) { stop(); return false; }
    return true;
  }

  void stop() {
    if (!started_) {
      pc_ = nullptr;
      return;
    }
    protocomm_t* pc = pc_;
    const uint16_t session = session_;
    started_ = false;
    pc_ = nullptr;
    session_ = BLE_HS_CONN_HANDLE_NONE;
    memset(channels_, 0, sizeof(channels_));
    NimBLEDevice::deinit(true);
    if (pc && session != BLE_HS_CONN_HANDLE_NONE) {
      protocomm_close_session(pc, session);
    }
  }

 private:
  void onConnect(NimBLEServer*, ble_gap_conn_desc* peer) override {
    if (!pc_ || !peer) return;
    if (session_ != BLE_HS_CONN_HANDLE_NONE && session_ != peer->conn_handle) {
      protocomm_close_session(pc_, session_);
      session_ = BLE_HS_CONN_HANDLE_NONE;
    }
    if (protocomm_open_session(pc_, peer->conn_handle) == ESP_OK) session_ = peer->conn_handle;
  }

  void onDisconnect(NimBLEServer*, ble_gap_conn_desc* peer) override {
    if (!peer || session_ != peer->conn_handle) return;
    if (pc_) protocomm_close_session(pc_, session_);
    session_ = BLE_HS_CONN_HANDLE_NONE;
    static const uint8_t empty = 0;
    for (auto ch : channels_) if (ch) ch->setValue(&empty, 0);
  }

  void onWrite(NimBLECharacteristic* ch, ble_gap_conn_desc* peer) override {
    if (!pc_ || !peer || peer->conn_handle != session_) return;
    for (size_t i = 0; i < 3; ++i) {
      if (channels_[i] != ch) continue;
      auto request = ch->getValue();
      uint8_t* response = nullptr;
      ssize_t length = 0;
      const auto result = protocomm_req_handle(pc_, names_[i], session_, request.data(),
                                              request.size(), &response, &length);
      static const uint8_t empty = 0;
      if (result == ESP_OK && length > 0) ch->setValue(response, length);
      else ch->setValue(&empty, 0);
      free(response);
      break;
    }
  }

  protocomm_t* pc_ = nullptr;
  uint16_t session_ = BLE_HS_CONN_HANDLE_NONE;
  bool started_ = false;
  const char* names_[3] = {"prov-session", "proto-ver", "flova-control"};
  NimBLECharacteristic* channels_[3] = {};
};
