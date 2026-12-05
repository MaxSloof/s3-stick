#pragma once
#include <stdint.h>

// Bluetooth LE keyboard (HID over GATT). Separate from main.cpp because the BLE and USB
// keyboard headers define clashing KEY_* names.
namespace blekbd {
void begin(const char *name);
// Two computers can be connected at once; keys go only to the selected one.
bool connected();    // the selected computer is paired and encrypted, so safe to type into
int count();         // computers ready to be typed into
int selected();      // 0 or 1, in the order they connected
const uint8_t *address();  // 6 bytes identifying the selected computer
bool selectNext();   // false if there is no other computer to switch to
void follow();       // if the selected computer is gone, select the other one
uint32_t passkey();  // nonzero while a new host is waiting for this code to be typed
bool numLockOn();
void setBattery(int percent);  // shown in the host's Bluetooth settings
void send(const uint8_t report[8]);  // modifiers, reserved, 6 key usage ids
bool lookup(char c, uint8_t &modifiers, uint8_t &usage);  // US layout
}
