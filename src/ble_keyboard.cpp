#include "ble_keyboard.h"
#include <Arduino.h>
#include <BLE2902.h>
#include <BLEDevice.h>
#include <BLEHIDDevice.h>
#include <BLESecurity.h>
#define US_KEYBOARD
#include <HIDKeyboardTypes.h>
#include <esp_gatt_common_api.h>
#include <freertos/stream_buffer.h>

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
volatile uint32_t pendingPasskey;
volatile bool awaitingConfirm, accepted;

struct Host {
  volatile bool used, ready, numLock;
  uint16_t connId;
  esp_bd_addr_t address;
};
Host hosts[2];
volatile int linkConn = -1;  // the computer running server/bridge.py: the last one that wrote to the link
int current;
esp_gatt_if_t gattsIf;
volatile bool on;
volatile bool pairing;
uint32_t pairingSince;

// Advertising stops on every connection; keep it going while a slot is free.
void advertise() {
  if (on && (!hosts[0].used || !hosts[1].used)) BLEDevice::startAdvertising();
}

void onGattsEvent(esp_gatts_cb_event_t, esp_gatt_if_t interface, esp_ble_gatts_cb_param_t *) { gattsIf = interface; }

Host *findByConnId(uint16_t connId) {
  for (Host &h : hosts)
    if (h.used && h.connId == connId) return &h;
  return nullptr;
}

struct ServerEvents : BLEServerCallbacks {
  void onConnect(BLEServer *, esp_ble_gatts_cb_param_t *param) override {
    if (!on) return server->disconnect(param->connect.conn_id);
    for (Host &h : hosts) {
      if (h.used) continue;
      h.ready = false;
      h.numLock = true;
      h.connId = param->connect.conn_id;
      memcpy(h.address, param->connect.remote_bda, sizeof h.address);
      h.used = true;
      break;
    }
    advertise();
  }
  void onDisconnect(BLEServer *, esp_ble_gatts_cb_param_t *param) override {
    if (Host *h = findByConnId(param->disconnect.conn_id)) h->ready = h->used = false;
    if (linkConn == param->disconnect.conn_id) linkConn = -1;
    pendingPasskey = 0;
    advertise();
  }
};

}  // namespace

bool blekbd::pairingOpen() { return pairing && millis() - pairingSince < 60000; }

namespace {

struct SecurityEvents : BLESecurityCallbacks {
  uint32_t onPassKeyRequest() override { return 0; }
  bool onSecurityRequest() override { return true; }
  // Numeric comparison: both sides show the same code. The library replies with our return value,
  // so this holds up the Bluetooth callback task until a button answers (or the host gives up).
  bool onConfirmPIN(uint32_t key) override {
    if (!blekbd::pairingOpen()) return false;
    accepted = false;
    pendingPasskey = key;
    awaitingConfirm = true;
    for (uint32_t start = millis(); awaitingConfirm && millis() - start < 25000;) delay(10);
    awaitingConfirm = false;
    return accepted;
  }
  // Hosts that can only type get this instead. Outside the window we never show the code.
  void onPassKeyNotify(uint32_t key) override {
    if (blekbd::pairingOpen()) {
      pendingPasskey = key;
      return;
    }
    for (Host &h : hosts)
      if (h.used && !h.ready) server->disconnect(h.connId);
  }
  void onAuthenticationComplete(esp_ble_auth_cmpl_t result) override {
    if (pendingPasskey && result.success) pairing = false;  // one computer per window
    pendingPasskey = 0;
    // After pairing the address can differ from the one that connected (privacy addresses), so
    // fall back to the connection still waiting for this.
    Host *match = nullptr;
    for (Host &h : hosts)
      if (h.used && !memcmp(h.address, result.bd_addr, sizeof h.address)) match = &h;
    for (Host &h : hosts)
      if (!match && h.used && !h.ready) match = &h;
    if (match) {
      memcpy(match->address, result.bd_addr, sizeof match->address);
      match->ready = result.success;
    }
    if (!result.success) {
      esp_ble_gap_disconnect(result.bd_addr);
      return;
    }
    // Each connection interval is a chance to deliver keys: ask for 11.25-15 ms (units of 1.25 ms).
    server->updateConnParams(result.bd_addr, 9, 12, 0, 400);
  }
};

struct LedReport : BLECharacteristicCallbacks {
  void onWrite(BLECharacteristic *c, esp_ble_gatts_cb_param_t *param) override {
    Host *h = findByConnId(param->write.conn_id);
    if (h && !c->getValue().empty()) h->numLock = c->getValue()[0] & 1;
  }
};

// The bridge's byte pipe uses the Nordic UART Service ids, which BLE tools already know: the computer writes
// to RX and gets TX as notifications.
const char *LINK_SERVICE = "6e400001-b5a3-f393-e0a9-e50e24dcca9e";
const char *LINK_RX = "6e400002-b5a3-f393-e0a9-e50e24dcca9e";
const char *LINK_TX = "6e400003-b5a3-f393-e0a9-e50e24dcca9e";
BLECharacteristic *linkTx;
StreamBufferHandle_t linkIn;

struct LinkWrite : BLECharacteristicCallbacks {
  void onWrite(BLECharacteristic *c, esp_ble_gatts_cb_param_t *param) override {
    // Only a paired computer: a reply from the bridge gets typed, so a stranger must not be able to send one.
    Host *h = findByConnId(param->write.conn_id);
    if (!h || !h->ready) return;
    linkConn = param->write.conn_id;
    std::string v = c->getValue();
    xStreamBufferSend(linkIn, v.data(), v.size(), 0);  // the bridge sends little (text), so this never fills up
  }
};

}  // namespace

namespace blekbd {

void begin(const char *name, bool enable) {
  BLEDevice::init(name);
  BLEDevice::setEncryptionLevel(ESP_BLE_SEC_ENCRYPT_MITM);
  BLEDevice::setSecurityCallbacks(new SecurityEvents);
  BLEDevice::setCustomGattsHandler(onGattsEvent);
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

  linkIn = xStreamBufferCreate(4096, 1);
  BLEService *link = server->createService(LINK_SERVICE);
  BLECharacteristic *rx = link->createCharacteristic(
      LINK_RX, BLECharacteristic::PROPERTY_WRITE | BLECharacteristic::PROPERTY_WRITE_NR);
  rx->setAccessPermissions(ESP_GATT_PERM_WRITE_ENC_MITM);  // paired computers only
  rx->setCallbacks(new LinkWrite);
  linkTx = link->createCharacteristic(LINK_TX, BLECharacteristic::PROPERTY_NOTIFY);
  BLE2902 *subscribe = new BLE2902;
  subscribe->setAccessPermissions(ESP_GATT_PERM_READ_ENC_MITM | ESP_GATT_PERM_WRITE_ENC_MITM);
  linkTx->addDescriptor(subscribe);
  link->start();
  BLEDevice::setMTU(247);  // a bigger packet: 244 bytes of audio per notification instead of 20

  // Whoever pairs receives everything dictated, so pairing needs someone who can see our screen.
  BLESecurity security;
  security.setAuthenticationMode(ESP_LE_AUTH_REQ_SC_MITM_BOND);
  security.setCapability(ESP_IO_CAP_IO);  // display plus yes/no buttons
  security.setInitEncryptionKey(ESP_BLE_ENC_KEY_MASK | ESP_BLE_ID_KEY_MASK);
  security.setRespEncryptionKey(ESP_BLE_ENC_KEY_MASK | ESP_BLE_ID_KEY_MASK);
  uint8_t onlyThisAuth = ESP_BLE_ONLY_ACCEPT_SPECIFIED_AUTH_ENABLE;  // refuse "just works" pairing
  esp_ble_gap_set_security_param(ESP_BLE_SM_ONLY_ACCEPT_SPECIFIED_SEC_AUTH, &onlyThisAuth, 1);

  BLEAdvertising *advertising = BLEDevice::getAdvertising();
  advertising->setAppearance(HID_KEYBOARD);
  advertising->addServiceUUID(hid->hidService()->getUUID());
  on = enable;
  advertise();
}

void setEnabled(bool enable) {
  on = enable;
  if (on) return advertise();
  pairing = false;
  BLEDevice::getAdvertising()->stop();
  pendingPasskey = 0;
  for (Host &h : hosts) {
    if (!h.used) continue;
    h.ready = false;
    server->disconnect(h.connId);
  }
}

bool enabled() { return on; }

void allowPairing() {
  pairingSince = millis();
  pairing = true;
}

bool full() { return hosts[0].used && hosts[1].used; }

int bonded(uint8_t (*addresses)[6], int max) {
  static esp_ble_bond_dev_t list[CONFIG_BT_SMP_MAX_BONDS];
  int n = CONFIG_BT_SMP_MAX_BONDS;
  if (esp_ble_get_bond_device_list(&n, list) != ESP_OK) return 0;
  n = min(n, max);
  for (int i = 0; i < n; i++) memcpy(addresses[i], list[i].bd_addr, 6);
  return n;
}

int slot(const uint8_t *address) {
  for (int i = 0; i < 2; i++)
    if (hosts[i].ready && !memcmp(hosts[i].address, address, 6)) return i + 1;
  return 0;
}

void disconnect(const uint8_t *address) {
  if (int i = slot(address)) server->disconnect(hosts[i - 1].connId);
}

void forget(const uint8_t *address) {
  disconnect(address);
  esp_ble_remove_bond_device((uint8_t *)address);
  delay(300);  // the stack removes it in the background; wait before the list is read again
}

bool connected() { return hosts[current].ready; }
int count() { return hosts[0].ready + hosts[1].ready; }
int selected() { return current; }
const uint8_t *address() { return hosts[current].address; }

bool selectNext() {
  if (!hosts[1 - current].ready) return false;
  current = 1 - current;
  return true;
}

void follow() {
  if (!connected()) selectNext();
}
uint32_t passkey() { return pendingPasskey; }
bool needsConfirm() { return awaitingConfirm; }

void confirm(bool yes) {
  accepted = yes;
  awaitingConfirm = false;
}
bool numLockOn() { return hosts[current].numLock; }

void setBattery(int percent) {
  if (hid) hid->setBatteryLevel(constrain(percent, 0, 100));
}

void send(const uint8_t report[8]) {
  if (!connected()) return;
  uint16_t connId = hosts[current].connId;
  // A report sent while the radio queue is full is lost, so wait for room (at most 100 ms).
  for (int i = 0; i < 100 && !esp_ble_get_cur_sendable_packets_num(connId); i++) delay(1);
  // Not input->notify(): that sends to every connected computer.
  esp_ble_gatts_send_indicate(gattsIf, connId, input->getHandle(), 8, (uint8_t *)report, false);
  // shortcut: up to ~125 characters/s, because the queue count lags behind notify(); raise if text drops.
  delay(4);
}

size_t linkRead(uint8_t *to, size_t max, uint32_t waitMs) {
  return xStreamBufferReceive(linkIn, to, max, pdMS_TO_TICKS(waitMs));
}

bool linkWrite(const uint8_t *data, size_t size) {
  int connId = linkConn;
  if (connId < 0) return false;
  // A notification carries the MTU minus its 3-byte header; 23 is the smallest MTU there is.
  size_t piece = max<int>(server->getPeerMTU(connId), 23) - 3;
  for (size_t at = 0; at < size; at += piece) {
    // Wait for room in the radio queue, as send() does; a notification sent while it is full is lost.
    for (int i = 0; !esp_ble_get_cur_sendable_packets_num(connId); i++) {
      if (i == 1000 || linkConn != connId) return false;  // 1 s, or the computer went away
      delay(1);
    }
    uint16_t n = min(piece, size - at);
    if (esp_ble_gatts_send_indicate(gattsIf, connId, linkTx->getHandle(), n, (uint8_t *)data + at, false) != ESP_OK)
      return false;
    delay(4);  // the queue count lags behind, as in send(); still 5 KB/s at the smallest MTU, audio needs 3
  }
  return true;
}

bool lookup(char c, uint8_t &modifiers, uint8_t &usage) {
  const KEYMAP &k = keymap[c & 0x7F];
  modifiers = k.modifier;
  usage = k.usage;
  return usage != 0;
}

}  // namespace blekbd
