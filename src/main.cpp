#include <M5Unified.h>
#include <USB.h>
#include <USBHIDKeyboard.h>
#include <HTTPClient.h>
#include <Preferences.h>
#include <WiFi.h>
#include <WiFiManager.h>
#include <altcode.h>
#include <menu.h>
#include <tusb.h>
#include <esp_sleep.h>
#include "ble_keyboard.h"
#include "secrets.h"

USBHIDKeyboard Keyboard;
static Preferences prefs;

enum Mode
{
  KEYBOARD,
  NOTE,
  MODE_COUNT
};
static const char *MODE_NAMES[] = {"Keyboard", "Note"};
static const char *MODE_PARAMS[] = {"keyboard", "note"};
static Mode mode = KEYBOARD;

// Windows pushes the lock-key LED state to every keyboard; Alt codes only work with NumLock on.
static volatile bool numLockOn = true;

static const uint8_t HID_KEYPAD_1 = 0x59; // HID usage ids: keypad 1..9 are 0x59..0x61, 0 is 0x62
static const uint8_t HID_KEYPAD_0 = 0x62;
static const uint8_t HID_NUM_LOCK = 0x53;

static void onKeyboardLeds(void *, esp_event_base_t, int32_t, void *data)
{
  numLockOn = ((arduino_usb_hid_keyboard_event_data_t *)data)->numlock;
}

// A USB host wins; Bluetooth is used when the stick runs on battery or a plain charger.
static bool useBluetooth() { return !tud_ready() && blekbd::connected(); }

// A keyboard can't ask what it types into, so Mac/Win is set by hand (settings screen) and saved
// per Bluetooth computer. "mac" is the USB setting (no address) and the default for a new computer.
static String layoutKey(const uint8_t *a)
{
  if (!a)
    return "mac";
  char key[14];
  snprintf(key, sizeof key, "m%02x%02x%02x%02x%02x%02x", a[0], a[1], a[2], a[3], a[4], a[5]);
  return key;
}

static bool isMacLayout(const uint8_t *address)
{
  return prefs.getBool(layoutKey(address).c_str(), prefs.getBool("mac", false));
}

static void toggleLayout(const uint8_t *address)
{
  prefs.putBool(layoutKey(address).c_str(), !isMacLayout(address));
}

static bool isMacHost() { return isMacLayout(useBluetooth() ? blekbd::address() : nullptr); }

static void sendKeys(uint8_t modifiers, uint8_t usage)
{
  KeyReport report = {};
  report.modifiers = modifiers;
  report.keys[0] = usage;
  if (useBluetooth())
    blekbd::send((const uint8_t *)&report);
  else
    Keyboard.sendReport(&report);
}

static void tapRaw(uint8_t modifiers, uint8_t usage)
{
  sendKeys(modifiers, usage);
  sendKeys(modifiers, 0);
}

static const uint8_t MOD_LEFT_SHIFT = 0x02;
static const uint8_t MOD_LEFT_ALT = 0x04; // Option on a Mac

static void typeAltCode(uint8_t code)
{
  bool toggled = !(useBluetooth() ? blekbd::numLockOn() : numLockOn);
  if (toggled)
    tapRaw(0, HID_NUM_LOCK);
  char digits[5];
  snprintf(digits, sizeof digits, "%04u", code); // leading 0 selects Windows-1252, not the old DOS codepage
  sendKeys(MOD_LEFT_ALT, 0);
  for (char *d = digits; *d; d++)
    tapRaw(MOD_LEFT_ALT, *d == '0' ? HID_KEYPAD_0 : HID_KEYPAD_1 + (*d - '1'));
  sendKeys(0, 0);
  if (toggled)
    tapRaw(0, HID_NUM_LOCK);
}

// The key still down on the Bluetooth side. A report lists the keys currently held, so the next
// report releases it by itself; an explicit release doubles the number of (slow) reports.
static uint8_t heldModifiers, heldUsage;

static void releaseHeld()
{
  if (!heldUsage)
    return;
  sendKeys(0, 0);
  heldUsage = 0;
}

static void typeAscii(char c)
{
  if (!useBluetooth())
  {
    Keyboard.write(c);
    return;
  }
  uint8_t modifiers, usage;
  if (!blekbd::lookup(c, modifiers, usage))
    return;
  // A repeated key needs a release to register twice; so does a Shift change, to keep capitals right.
  if (usage == heldUsage || modifiers != heldModifiers)
    releaseHeld();
  sendKeys(modifiers, usage);
  heldModifiers = modifiers;
  heldUsage = usage;
}

static void typeMacOption(altcode::MacKeys keys)
{
  uint8_t modifiers, usage;
  blekbd::lookup(keys.option, modifiers, usage);
  tapRaw(MOD_LEFT_ALT | (keys.shift ? MOD_LEFT_SHIFT : 0), usage);
  sendKeys(0, 0);
  if (!keys.then)
    return;
  blekbd::lookup(keys.then, modifiers, usage);
  tapRaw(modifiers, usage);
  sendKeys(0, 0);
}

// Returns the number of characters typed.
static unsigned typeText(const char *utf8)
{
  bool macHost = isMacHost();
  unsigned count = 0;
  for (; *utf8; count++)
  {
    uint32_t cp = altcode::nextCodepoint(utf8);
    altcode::MacKeys keys = altcode::mac(cp);
    if (macHost ? cp < 0x80 : !altcode::needsAltCode(cp))
    {
      typeAscii(cp);
      if (macHost && altcode::needsAltCode(cp))
        typeAscii(' '); // a dead key on US International - PC: the space makes it a plain character and is not typed itself
    }
    else if (macHost && keys.option)
    {
      releaseHeld();
      typeMacOption(keys);
    }
    else if (uint8_t code = macHost ? 0 : altcode::cp1252(cp))
    {
      releaseHeld();
      typeAltCode(code);
    }
    else
    {
      typeAscii('?');
    }
  }
  releaseHeld();
  return count;
}

static uint32_t lastActive; // a button press or a new status text restarts the screen-off timer

static void drawStatus(const char *status)
{
  lastActive = millis();
  auto &d = M5.Display;
  d.fillRect(0, 60, d.width(), 20, TFT_BLACK);
  d.setTextSize(2);
  d.setTextColor(TFT_DARKGREY);
  d.drawString(status, 8, 60);
}

// Battery percentage is only an estimate from the cell voltage, so smooth it and keep it honest:
// - average the last few readings, so one Wi-Fi burst does not make the number jump;
// - while discharging, never let it go up (the real battery cannot gain charge by itself);
// - while charging, show "chg" instead, because the charger lifts the voltage and the number reads high.
static int smoothedLevel(int raw, bool charging)
{
  static int history[4];
  static int count, next;
  static int shown = -1;
  history[next] = raw;
  next = (next + 1) % 4;
  if (count < 4)
    count++;
  int sum = 0;
  for (int i = 0; i < count; i++)
    sum += history[i];
  int avg = sum / count;
  if (charging || shown < 0 || avg < shown)
    shown = avg; // while charging the number is hidden, but keep it current for after unplugging
  return shown;
}

static bool usbPowered()
{
  return M5.Power.getVBUSVoltage() > 4000; // mV; -1 means "not supported", which reads as unpowered
}

// 0..5 lit bars. Each bar covers 20 %, rounded to the nearest, so 10-29 % = 1 bar ... 90-100 % = 5 bars.
// Below 10 % no bar is lit, which makes "almost empty" look different from "low".
static int barsFor(int level)
{
  return constrain((level + 10) / 20, 0, 5);
}

static void drawBattery()
{
  auto &d = M5.Display;
  int vbus = M5.Power.getVBUSVoltage();
  bool charging = M5.Power.isCharging() == m5::Power_Class::is_charging;
  int level = smoothedLevel(M5.Power.getBatteryLevel(), charging);
  int bars = barsFor(level);
#if ARDUINO_USB_CDC_ON_BOOT
  // vbus is the voltage at the USB-C port: ~5000 means a charger is attached, ~0 means nothing is.
  Serial.printf("battery %d%% (raw %d%%) bars=%d %dmV vbus=%dmV charging=%d\n", level, M5.Power.getBatteryLevel(), bars,
                M5.Power.getBatteryVoltage(), vbus, charging);
#endif
  blekbd::setBattery(level);

  // Battery icon: 39x16 body, a small nub on the right, five 5 px bars inside.
  uint16_t color = charging ? TFT_GREEN : bars <= 1 ? TFT_RED : TFT_DARKGREY;
  int x = d.width() - 51, y = 34;
  d.fillRect(x, y, 43, 16, TFT_BLACK);
  d.drawRect(x, y, 39, 16, color);
  d.fillRect(x + 39, y + 4, 4, 8, color);
  for (int i = 0; i < bars; i++)
    d.fillRect(x + 3 + i * 7, y + 3, 5, 10, color);
}

static void drawScreen(const char *status)
{
  auto &d = M5.Display;
  d.fillScreen(TFT_BLACK);
  d.setTextColor(TFT_WHITE);
  d.setTextSize(3);
  d.drawString(MODE_NAMES[mode], 8, 8);
  d.setTextSize(2);
  d.setTextColor(TFT_DARKGREY);
  d.drawString("A:rec  B:mode/menu", 8, d.height() - 24);
  bool online = WiFi.status() == WL_CONNECTED;
  d.setTextColor(online ? TFT_GREEN : TFT_RED);
  d.drawString(online ? "WiFi" : "----", d.width() - 56, 8);
  d.setTextColor(TFT_DARKGREY);
  d.drawString(isMacHost() ? "Mac" : "Win", 48, 34);
  drawBattery();
  if (useBluetooth())
  {
    d.setTextColor(TFT_BLUE);
    d.drawString(blekbd::count() < 2 ? "BT" : blekbd::selected() ? "BT2" : "BT1", 8, 34);
  }
  drawStatus(status);
}

// 16 kHz mono 16-bit is what speech-to-text services expect; 32 KB per second.
static const uint32_t SAMPLE_RATE = 16000;
// shortcut: 60 s cap (1.9 MB of the 8 MB PSRAM), raise it when long notes are needed.
static const size_t MAX_SAMPLES = SAMPLE_RATE * 60;
static const size_t CHUNK = SAMPLE_RATE / 10;     // the mic driver fills one 100 ms chunk at a time
static const uint32_t TAP_MS = 300;               // a shorter press keeps recording until the next press
static const size_t SKIP_START = SAMPLE_RATE / 5; // 200 ms
// Up to 2 queued chunks (200 ms) keep recording after the stop, so the button click sits ~150-350 ms before the end.
static const size_t SKIP_END = SAMPLE_RATE * 35 / 100;

static int16_t *audio;
static size_t queued;
static bool recording;
static uint32_t recStart;

// Wi-Fi credentials live in the ESP32's own Wi-Fi storage; the server URL in our NVS namespace.
static String serverUrl;
static const char *AP_SSID = "StickS3-Setup";

// Blocks while the stick runs its own access point with a setup page (captive portal).
static void runWifiPortal()
{
  char pass[9]; // fresh each time, so nobody nearby can join the setup network
  for (int i = 0; i < 8; i++)
    pass[i] = "abcdefghjkmnpqrstuvwxyz23456789"[esp_random() % 31];
  pass[8] = 0;
  auto &d = M5.Display;
  d.fillScreen(TFT_BLACK);
  d.setTextColor(TFT_WHITE);
  d.setTextSize(2);
  d.drawString("Setup", 4, 4);
  d.setTextSize(1);
  d.drawString("Join Wi-Fi:", 4, 36);
  d.drawString(AP_SSID, 4, 48);
  d.drawString("Password:", 4, 72);
  d.setTextSize(2);
  d.drawString(pass, 4, 84);
  String qr = String("WIFI:T:WPA;S:") + AP_SSID + ";P:" + pass + ";;"; // phone camera joins directly
  d.qrcode(qr.c_str(), d.width() - 128, 4, 124);

  WiFiManagerParameter server("server", "Server URL, e.g. http://192.168.1.10:8787", serverUrl.c_str(), 80);
  WiFiManager wm;
  wm.addParameter(&server);
  wm.setConfigPortalTimeout(300); // give up after 5 minutes and boot without Wi-Fi
  wm.startConfigPortal(AP_SSID, pass);
  String url = server.getValue();
  url.trim();
  if (url.startsWith("http://") && url != serverUrl)
  {
    serverUrl = url;
    prefs.putString("server", url);
  }
}

static menu::State settings;
static uint8_t chosen[6]; // the computer whose page is open
static bool confirmForget;

static const int MAX_COMPUTERS = 15;
static const int MAX_ITEMS = MAX_COMPUTERS + 2; // plus the USB and pairing rows

static const char *layoutName(const uint8_t *address) { return isMacLayout(address) ? "Mac" : "Win"; }

// Fills the rows of the current page and returns how many there are.
static int menuItems(String *items, uint8_t (*computers)[6])
{
  int n = 0;
  switch (settings.page)
  {
  case menu::ROOT:
    items[n++] = "Switch computer";
    items[n++] = "Computers";
    items[n++] = "Wi-Fi";
    items[n++] = String("Bluetooth: ") + (blekbd::enabled() ? "On" : "Off");
    break;
  case menu::COMPUTERS:
  {
    items[n++] = String("USB  ") + layoutName(nullptr);
    int count = blekbd::bonded(computers, MAX_COMPUTERS);
    for (int i = 0; i < count; i++)
    {
      int slot = blekbd::slot(computers[i]);
      char s[20];
      snprintf(s, sizeof s, "%s  %s %02x%02x", slot == 1 ? "BT1" : slot == 2 ? "BT2" : "---",
               layoutName(computers[i]), computers[i][4], computers[i][5]);
      items[n++] = s;
    }
    items[n++] = "Pair new computer";
    break;
  }
  case menu::COMPUTER:
    items[n++] = String("Layout: ") + layoutName(chosen);
    items[n++] = blekbd::slot(chosen) ? "Disconnect" : "Not connected";
    items[n++] = confirmForget ? "Sure? A=forget" : "Forget";
    break;
  case menu::WIFI:
    items[n++] = "Reconnect";
    items[n++] = "Setup portal";
    break;
  case menu::CLOSED:
    break;
  }
  return n;
}

static void drawMenu()
{
  static const char *TITLES[] = {"", "Settings", "Computers", "Computer", "Wi-Fi"};
  static const int ROWS = 5;
  String items[MAX_ITEMS];
  uint8_t computers[MAX_COMPUTERS][6];
  int count = menuItems(items, computers);
  if (settings.cursor >= count)
    settings.cursor = count - 1;
  auto &d = M5.Display;
  d.fillScreen(TFT_BLACK);
  d.setTextSize(2);
  d.setTextColor(TFT_DARKGREY);
  d.drawString(TITLES[settings.page], 8, 4);
  int top = settings.top(ROWS);
  for (int i = top; i < count && i < top + ROWS; i++)
  {
    d.setTextColor(i == settings.cursor ? TFT_WHITE : TFT_DARKGREY);
    int y = 28 + (i - top) * 20;
    if (i == settings.cursor)
      d.drawString(">", 8, y);
    d.drawString(items[i], 28, y);
  }
}

static void closeMenu(const char *status)
{
  settings = menu::State();
  drawScreen(status);
}

// What a click on A does with the highlighted row.
static void selectItem()
{
  String items[MAX_ITEMS];
  uint8_t computers[MAX_COMPUTERS][6];
  int count = menuItems(items, computers);
  int i = settings.cursor;
  if (i >= count)
    return drawMenu();
  switch (settings.page)
  {
  case menu::ROOT:
    if (i == 0)
      return closeMenu(blekbd::selectNext() ? "Switched" : "No 2nd computer");
    if (i == 1)
      settings.enter(menu::COMPUTERS);
    if (i == 2)
      settings.enter(menu::WIFI);
    if (i == 3)
    {
      blekbd::setEnabled(!blekbd::enabled());
      prefs.putBool("bt", blekbd::enabled());
    }
    break;
  case menu::COMPUTERS:
    if (i == 0)
      toggleLayout(nullptr);
    else if (i == count - 1)
    {
      if (!blekbd::enabled())
        return closeMenu("Bluetooth is off");
      if (blekbd::full())
        return closeMenu("Disconnect one");
      blekbd::allowPairing();
      return closeMenu("Pairing: 60s");
    }
    else
    {
      memcpy(chosen, computers[i - 1], sizeof chosen);
      confirmForget = false;
      settings.enter(menu::COMPUTER);
    }
    break;
  case menu::COMPUTER:
    if (i == 0)
      toggleLayout(chosen);
    if (i == 1)
      blekbd::disconnect(chosen);
    if (i == 2 && !confirmForget)
      confirmForget = true;
    else if (i == 2)
    {
      blekbd::forget(chosen);
      prefs.remove(layoutKey(chosen).c_str());
      settings.back();
    }
    break;
  case menu::WIFI:
    if (i == 0)
    {
      WiFi.reconnect();
      return closeMenu("Connecting...");
    }
    // Restart into the portal: it is known to work at boot, before Bluetooth starts.
    prefs.putBool("portal", true);
    ESP.restart();
    break;
  case menu::CLOSED:
    return;
  }
  drawMenu();
}

static void runMenu()
{
  if (M5.BtnB.wasHold())
  {
    settings.back();
    if (settings.page == menu::CLOSED)
      return closeMenu("Ready");
    return drawMenu();
  }
  if (M5.BtnB.wasClicked())
  {
    String items[MAX_ITEMS];
    uint8_t computers[MAX_COMPUTERS][6];
    settings.next(menuItems(items, computers));
    confirmForget = false;
    return drawMenu();
  }
  if (M5.BtnA.wasClicked())
    return selectItem();
  // Connections come and go while the menu is open.
  static int shownCount;
  if (blekbd::count() != shownCount)
  {
    shownCount = blekbd::count();
    drawMenu();
  }
}

// Types the server's reply while it is still coming in: HTTPClient writes every piece it receives to this.
class TypingStream : public Stream
{
public:
  unsigned count = 0;

  size_t write(const uint8_t *data, size_t size) override
  {
    if (!count)
      drawStatus("Typing...");
    pending.concat((const char *)data, size);
    // A piece can end halfway a multi-byte character, so type whole words; the server ends every sentence with a space.
    int end = pending.lastIndexOf(' ') + 1;
    count += typeText(pending.substring(0, end).c_str());
    pending.remove(0, end);
    return size;
  }
  size_t write(uint8_t c) override { return write(&c, 1); }
  int available() override { return 0; }
  int read() override { return -1; }
  int peek() override { return -1; }

private:
  String pending;
};

static void startRecording()
{
  queued = 0;
  recording = true;
  recStart = millis();
  drawStatus("Recording...");
}

// Keeps both of the driver's request slots filled while recording.
static void continueRecording()
{
  while (M5.Mic.isRecording() < 2 && queued + CHUNK <= MAX_SAMPLES)
  {
    M5.Mic.record(audio + queued, CHUNK, SAMPLE_RATE);
    queued += CHUNK;
  }
  static uint32_t lastDraw;
  if (millis() - lastDraw > 250)
  {
    lastDraw = millis();
    char s[32];
    snprintf(s, sizeof s, queued + CHUNK > MAX_SAMPLES ? "Full %.1fs" : "Rec %.1fs", (millis() - recStart) / 1000.0f);
    drawStatus(s);
  }
}

static void stopRecording()
{
  recording = false;
  while (M5.Mic.isRecording())
    delay(1); // let the last queued chunks finish
  // Skip the codec's power-on transient and the click of the button.
  size_t from = min(queued, SKIP_START), to = queued > from + SKIP_END ? queued - SKIP_END : from;
#if ARDUINO_USB_CDC_ON_BOOT
  if (Serial)
  { // true only while a program on the computer has the port open
    size_t bytes = (to - from) * sizeof(int16_t);
    Serial.printf("WAV %u\n", (unsigned)bytes);
    Serial.write((const uint8_t *)(audio + from), bytes); // raw little-endian PCM; tools/receive_wav.py adds the header
  }
#endif
  if (to == from)
    return drawStatus("Too short");
  // Record first, connect afterwards: after deep sleep the Wi-Fi is still reconnecting (about 1-3 s),
  // but the audio is already in memory, so give it a few seconds before giving up.
  if (WiFi.status() != WL_CONNECTED)
  {
    drawStatus("Connecting...");
    for (uint32_t t = millis(); WiFi.status() != WL_CONNECTED && millis() - t < 8000;)
      delay(50);
  }
  if (WiFi.status() != WL_CONNECTED)
    return drawStatus("No Wi-Fi");
  if (serverUrl.isEmpty())
    return drawStatus("No server: B+boot");
  drawStatus("Transcribing...");
  HTTPClient http;
  http.begin(serverUrl + "/transcribe?mode=" + MODE_PARAMS[mode]);
  http.addHeader("Authorization", "Bearer " STICK_TOKEN);
  http.addHeader("Content-Type", "application/octet-stream");
  http.setTimeout(30000);
  int status = http.POST((uint8_t *)(audio + from), (to - from) * sizeof(int16_t));
  TypingStream typing;
  uint32_t start = millis();
  if (status == 200 && mode == KEYBOARD)
  {
    int result = http.writeToStream(&typing);
    if (result < 0)
      status = result; // the connection was lost halfway, so the typed text is incomplete
  }
  http.end();
  if (status != 200)
  {
    char s[24];
    snprintf(s, sizeof s, "Error %d", status); // negative = no connection, e.g. relay not running
    return drawStatus(s);
  }
  if (mode == NOTE)
    return drawStatus("Saved");
  if (!typing.count)
    return drawStatus("Nothing heard");
  char s[24];
  snprintf(s, sizeof s, "%u ch in %.1fs", typing.count, (millis() - start) / 1000.0f);
  drawStatus(s);
}

void setup()
{
  auto cfg = M5.config();
  cfg.output_power = false; // the 5 V boost converter (Grove, Hat, IR) whines audibly and nothing here uses it
  M5.begin(cfg);
  M5.Power.setBatteryCharge(true); // M5Unified leaves the power chip's charge switch as it found it on the StickS3
  M5.Display.setRotation(1);
  Keyboard.onEvent(ARDUINO_USB_HID_KEYBOARD_LED_EVENT, onKeyboardLeds);
  Keyboard.begin();
  USB.begin();
#if ARDUINO_USB_CDC_ON_BOOT
  Serial.begin();
#endif
  // The codec outputs ~0.8 s of zeros after it starts, so it runs from boot instead of per recording.
  M5.Speaker.end(); // mic and speaker share one audio codec and I2S bus
  M5.Mic.begin();
  audio = (int16_t *)ps_malloc(MAX_SAMPLES * sizeof(int16_t));
  prefs.begin("stick");
  serverUrl = prefs.getString("server", "");
  M5.update();
  bool portalAsked = prefs.getBool("portal", false);
  if (portalAsked)
    prefs.remove("portal");
  if (portalAsked || M5.BtnB.isPressed() || serverUrl.isEmpty() || !WiFiManager().getWiFiIsSaved())
    runWifiPortal();
  WiFi.mode(WIFI_STA);
  WiFi.begin(); // saved network; connects in the background and reconnects by itself
  // Modem sleep: the radio sleeps between the router's beacons. MAX skips more of them than the default
  // (MIN), which saves current when idle at the cost of some latency on the first packet.
  WiFi.setSleep(WIFI_PS_MAX_MODEM);
  blekbd::begin("PathosDictator", prefs.getBool("bt", true));
  drawScreen(audio ? "Ready" : "No PSRAM!");
}

// Deep sleep: the CPU, RAM and radios all power down (about 7 uA for the chip). Pressing A wakes it by
// restarting the program from setup(), so nothing in memory survives and Bluetooth must reconnect.
static const uint32_t DEEP_SLEEP_MS = 5UL * 60 * 1000; // idle this long on battery
static const gpio_num_t BTN_A_PIN = GPIO_NUM_11;       // StickS3 button A; the pin must be an RTC pin to wake from deep sleep

static void goToDeepSleep()
{
  M5.Mic.end();
  M5.Display.sleep();
  // Wake when A goes low (pressed). The button has an external pull-up, so it idles high.
  esp_sleep_enable_ext1_wakeup_io(1ULL << BTN_A_PIN, ESP_EXT1_WAKEUP_ANY_LOW);
  while (M5.BtnA.isPressed()) // sleep is refused if the pin is already low
  {
    delay(10);
    M5.update();
  }
  esp_deep_sleep_start();
}

// Turns the screen off after 20 s without activity on battery. Returns true while a press that only woke it is held.
static bool updateScreenSleep()
{
  static bool off, ignorePress;
  bool pressed = M5.BtnA.isPressed() || M5.BtnB.isPressed();
  if (pressed || recording || blekbd::pairingOpen() || blekbd::passkey() || usbPowered())
  {
    lastActive = millis();
    if (off)
    {
      off = false;
      M5.Display.wakeup();
      delay(5); // the display controller accepts no commands for 5 ms after waking
      // A starts recording right away; anything else would change something you can't see yet.
      ignorePress = pressed && !(M5.BtnA.isPressed() && settings.page == menu::CLOSED);
    }
  }
  else if (!off && millis() - lastActive > 20000)
  {
    off = true;
    M5.Display.sleep(); // keeps its image, and drawing still works
  }
  // Idle a long time on battery with nothing connected over USB: sleep deeply. In Keyboard mode over
  // Bluetooth the link drops, and re-forms after the next press (a few seconds).
  if (!usbPowered() && !recording && millis() - lastActive > DEEP_SLEEP_MS)
    goToDeepSleep();
  bool ignore = ignorePress;
  ignorePress = ignorePress && pressed; // still ignored in the pass that sees the release, which reports the click
  return ignore;
}

void loop()
{
  M5.update();
  if (updateScreenSleep())
  {
    delay(10);
    return;
  }
  if (!recording)
    blekbd::follow();
  if (settings.page != menu::CLOSED)
  {
    if (blekbd::passkey())
      closeMenu("Ready"); // the pairing code must be visible
    else
    {
      runMenu();
      delay(10);
      return;
    }
  }
  static bool wasOnline;
  if ((WiFi.status() == WL_CONNECTED) != wasOnline && !recording)
  {
    wasOnline = !wasOnline;
    drawScreen(wasOnline ? "Ready" : "Connecting...");
  }
  // Not while recording: the Wi-Fi upload sags the battery voltage and the reading drops.
  static uint32_t lastBattery;
  // Every 5 s on USB so a plug-in shows up quickly, every 30 s on battery to save power.
  if (!recording && millis() - lastBattery > (usbPowered() ? 5000u : 30000u))
  {
    lastBattery = millis();
    drawBattery();
  }
  static bool wasPairing;
  if (blekbd::pairingOpen() != wasPairing && !recording)
  {
    wasPairing = !wasPairing;
    if (!wasPairing)
      drawScreen("Ready");
  }
  static int shownHosts;
  int hosts = useBluetooth() + 2 * blekbd::count();
  if (hosts != shownHosts && !recording)
  {
    shownHosts = hosts;
    drawScreen("Ready");
  }
  static uint32_t shownPasskey;
  if (blekbd::passkey() != shownPasskey && !recording)
  {
    shownPasskey = blekbd::passkey();
    char s[20];
    snprintf(s, sizeof s, "Pair: %06u", (unsigned)shownPasskey);
    drawScreen(shownPasskey ? s : "Ready");
    if (blekbd::needsConfirm())
      M5.Display.drawString("A:yes B:no", 8, 84); // below the code
  }
  if (blekbd::needsConfirm() && !recording)
  {
    if (M5.BtnA.wasClicked())
      blekbd::confirm(true);
    else if (M5.BtnB.wasClicked())
      blekbd::confirm(false);
    else
    {
      delay(10);
      return;
    }
    M5.Display.fillRect(0, 84, M5.Display.width(), 20, TFT_BLACK);
    return;
  }
  if (M5.BtnB.wasHold() && !recording && !blekbd::passkey())
  {
    settings.enter(menu::ROOT);
    drawMenu();
    return;
  }
  if (M5.BtnB.wasClicked() && !recording)
  {
    mode = Mode((mode + 1) % MODE_COUNT);
    drawScreen("Ready");
  }
  if (audio)
  {
    // Hold to talk, or tap to start and press again to stop.
    if (M5.BtnA.wasPressed())
    {
      if (recording)
        stopRecording(); // clears `recording`, so this press's release does nothing
      else
        startRecording();
    }
    if (recording)
      continueRecording();
    if (M5.BtnA.wasReleased() && recording && millis() - recStart >= TAP_MS)
      stopRecording();
  }
  delay(10);
}
