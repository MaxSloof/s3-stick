#include "ble_keyboard.h"
#include <Arduino.h>
#include <BLE2902.h>
#include <BLEDevice.h>
#include <BLEHIDDevice.h>
#include <BLESecurity.h>
#define US_KEYBOARD
#include <HIDKeyboardTypes.h>
#include <esp_gatt_common_api.h>

namespace {

// Report descriptor of a standard keyboard: tells the host what the bytes in each report mean.
const uint8_t REPORT_MAP[] = {
    0x05, 0x01, 0x09, 0x06, 0xA1, 0x01, 0x85, 0x01,  // keyboard, report id 1
    0x05, 0x07, 0x19, 0xE0, 0x29, 0xE7, 0x15, 0x00, 0x25, 0x01, 0x75, 0x01, 0x95, 0x08, 0x81, 0x02,  // 8 modifier bits
    0x95, 0x01, 0x75, 0x08, 0x81, 0x01,  // reserved byte
    0x05, 0x08, 0x19, 0x01, 0x29, 0x05, 0x95, 0x05, 0x75, 0x01, 0x91, 0x02,  // 5 lock LEDs from the host
    0x95, 0x01, 0x75, 0x03, 0x91, 0x01,  // padding
    0x05, 0x07, 0x19, 0x00, 0x29, 0x65, 0x15, 0x00, 0x25, 0x65, 0x95, 0x06, 0x75, 0x08, 0x81, 0x00,  // 6 keys
    0xC0};

BLEServer *server;
BLEHIDDevice *hid;
BLECharacteristic *input;
volatile bool ready;
volatile bool numLock = true;
volatile uint32_t pendingPasskey;

struct ServerEvents : BLEServerCallbacks {
  void onDisconnect(BLEServer *) override {
    ready = false;
    pendingPasskey = 0;
    BLEDevice::startAdvertising();
  }
};

struct SecurityEvents : BLESecurityCallbacks {
  uint32_t onPassKeyRequest() override { return 0; }
  bool onSecurityRequest() override { return true; }
  bool onConfirmPIN(uint32_t) override { return false; }
  void onPassKeyNotify(uint32_t key) override { pendingPasskey = key; }
  void onAuthenticationComplete(esp_ble_auth_cmpl_t result) override {
    pendingPasskey = 0;
    ready = result.success;
    if (!result.success) {
      esp_ble_gap_disconnect(result.bd_addr);
      return;
    }
    // Each connection interval is a chance to deliver keys: ask for 11.25-15 ms (units of 1.25 ms).
    server->updateConnParams(result.bd_addr, 9, 12, 0, 400);
  }
};

struct LedReport : BLECharacteristicCallbacks {
  void onWrite(BLECharacteristic *c) override {
    if (!c->getValue().empty()) numLock = c->getValue()[0] & 1;
  }
};

}  // namespace

namespace blekbd {

void begin(const char *name) {
  BLEDevice::init(name);
  BLEDevice::setEncryptionLevel(ESP_BLE_SEC_ENCRYPT_MITM);
  BLEDevice::setSecurityCallbacks(new SecurityEvents);
  server = BLEDevice::createServer();
  server->setCallbacks(new ServerEvents);

  hid = new BLEHIDDevice(server);
  input = hid->inputReport(1);
  // A bonded host does not subscribe again after the stick reboots, so start subscribed.
  ((BLE2902 *)input->getDescriptorByUUID((uint16_t)0x2902))->setNotifications(true);
  hid->outputReport(1)->setCallbacks(new LedReport);
  hid->manufacturer()->setValue("M5Stack");
  hid->pnp(0x02, 0x303a, 0x1001, 0x0100);
  hid->hidInfo(0x00, 0x01);
  hid->reportMap((uint8_t *)REPORT_MAP, sizeof REPORT_MAP);
  hid->startServices();

  // Whoever pairs receives everything dictated, so pairing needs the code from our screen.
  BLESecurity security;
  security.setAuthenticationMode(ESP_LE_AUTH_REQ_SC_MITM_BOND);
  security.setCapability(ESP_IO_CAP_OUT);
  security.setInitEncryptionKey(ESP_BLE_ENC_KEY_MASK | ESP_BLE_ID_KEY_MASK);
  security.setRespEncryptionKey(ESP_BLE_ENC_KEY_MASK | ESP_BLE_ID_KEY_MASK);
  uint8_t onlyThisAuth = ESP_BLE_ONLY_ACCEPT_SPECIFIED_AUTH_ENABLE;  // refuse "just works" pairing
  esp_ble_gap_set_security_param(ESP_BLE_SM_ONLY_ACCEPT_SPECIFIED_SEC_AUTH, &onlyThisAuth, 1);

  BLEAdvertising *advertising = BLEDevice::getAdvertising();
  advertising->setAppearance(HID_KEYBOARD);
  advertising->addServiceUUID(hid->hidService()->getUUID());
  BLEDevice::startAdvertising();
}

bool connected() { return ready; }
uint32_t passkey() { return pendingPasskey; }
bool numLockOn() { return numLock; }

void setBattery(int percent) {
  if (hid) hid->setBatteryLevel(constrain(percent, 0, 100));
}

void send(const uint8_t report[8]) {
  if (!ready) return;
  // A report sent while the radio queue is full is lost, so wait for room (at most 100 ms).
  for (int i = 0; i < 100 && !esp_ble_get_cur_sendable_packets_num(server->getConnId()); i++) delay(1);
  input->setValue((uint8_t *)report, 8);
  input->notify();
  // shortcut: up to ~125 characters/s, because the queue count lags behind notify(); raise if text drops.
  delay(4);
}

bool lookup(char c, uint8_t &modifiers, uint8_t &usage) {
  const KEYMAP &k = keymap[c & 0x7F];
  modifiers = k.modifier;
  usage = k.usage;
  return usage != 0;
}

}  // namespace blekbd
