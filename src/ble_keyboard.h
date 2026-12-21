#pragma once
#include <stddef.h>
#include <stdint.h>

// Bluetooth LE keyboard (HID over GATT). Separate from main.cpp because the BLE and USB
// keyboard headers define clashing KEY_* names.
namespace blekbd {
void begin(const char *name, bool on);
void setEnabled(bool on);  // off drops all connections and stops advertising
bool enabled();
void allowPairing();  // new computers can pair for 60 s; paired ones can always reconnect
bool pairingOpen();
bool full();          // both connection slots are taken, so nothing new can connect
// Two computers can be connected at once; keys go only to the selected one.
bool connected();    // the selected computer is paired and encrypted, so safe to type into
int count();         // computers ready to be typed into
int selected();      // 0 or 1, in the order they connected
const uint8_t *address();  // 6 bytes identifying the selected computer
bool selectNext();   // false if there is no other computer to switch to
void follow();       // if the selected computer is gone, select the other one
int bonded(uint8_t (*addresses)[6], int max);  // paired computers, connected or not
int slot(const uint8_t *address);              // 1 or 2 if connected, else 0
void disconnect(const uint8_t *address);       // the computer may reconnect right away
void forget(const uint8_t *address);           // deletes the pairing
uint32_t passkey();  // nonzero while a new host is pairing with this code
bool needsConfirm();     // the host shows a code too; answer with confirm() if it matches ours
void confirm(bool yes);
bool numLockOn();
void setBattery(int percent);  // shown in the host's Bluetooth settings
void send(const uint8_t report[8]);  // modifiers, reserved, 6 key usage ids
bool lookup(char c, uint8_t &modifiers, uint8_t &usage);  // US layout
// A byte pipe to server/bridge.py on a paired computer (a Nordic UART-style service next to the keyboard).
size_t linkRead(uint8_t *to, size_t max, uint32_t waitMs);  // what the bridge wrote; waits up to waitMs for it
bool linkWrite(const uint8_t *data, size_t size);          // to the computer that last wrote to us
}
