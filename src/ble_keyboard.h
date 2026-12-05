#pragma once
#include <stdint.h>

// Bluetooth LE keyboard (HID over GATT). Separate from main.cpp because the BLE and USB
// keyboard headers define clashing KEY_* names.
namespace blekbd {
void begin(const char *name);
bool connected();    // paired and encrypted, so safe to type into
uint32_t passkey();  // nonzero while a new host is waiting for this code to be typed
bool numLockOn();
void setBattery(int percent);  // shown in the host's Bluetooth settings
void send(const uint8_t report[8]);  // modifiers, reserved, 6 key usage ids
bool lookup(char c, uint8_t &modifiers, uint8_t &usage);  // US layout
}
