#include <M5Unified.h>
#include <USB.h>
#include <USBHIDKeyboard.h>
#include <HTTPClient.h>
#include <Preferences.h>
#include <WiFi.h>
#include <WiFiManager.h>
#include <opus.h>
#include <altcode.h>
#include <bridge.h>
#include <freertos/stream_buffer.h>
#include <menu.h>
#include <tusb.h>
#include <esp_sleep.h>
#include "ble_keyboard.h"
#include "secrets.h"

USBHIDKeyboard Keyboard;
// A USB serial port next to the keyboard, for logs, the WAV dump and the bridge.
// Off unless turned on in the settings: a locked-down work laptop may flag or block a new serial (COM) port.
static USBCDC *usbSerial;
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

// A computer that runs the relay itself can take the recordings over USB serial or Bluetooth instead of Wi-Fi:
// server/bridge.py on it says "HI" every second and forwards our requests to its relay.
enum Link
{
  LINK_WIFI,
  LINK_USB, // only with the USB serial port turned on
  LINK_BLE
};
static volatile uint32_t heardUsb, heardBle; // millis() of the bridge's last "HI" on each, 0 for never

static bool heard(uint32_t at) { return at && millis() - at < 3000; }

static Link currentLink()
{
  if (heard(heardUsb))
    return LINK_USB;
  return heard(heardBle) ? LINK_BLE : LINK_WIFI;
}

static bool reachable(Link link) { return heard(link == LINK_USB ? heardUsb : heardBle); }

// Logs go to the serial port while a program has it open, but not to the bridge: they would garble its messages.
static bool canLog() { return usbSerial && *usbSerial && !heard(heardUsb); }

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
  // vbus is the voltage at the USB-C port: ~5000 means a charger is attached, ~0 means nothing is.
  if (canLog())
    usbSerial->printf("battery %d%% (raw %d%%) bars=%d %dmV vbus=%dmV charging=%d\n", level, M5.Power.getBatteryLevel(), bars,
                      M5.Power.getBatteryVoltage(), vbus, charging);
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
  bool online = currentLink() != LINK_WIFI || WiFi.status() == WL_CONNECTED;
  d.setTextColor(online ? TFT_GREEN : TFT_RED);
  d.drawString(currentLink() == LINK_USB ? "USB" : currentLink() == LINK_BLE ? "BLE" : online ? "WiFi" : "----", d.width() - 56, 8);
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
static const size_t CHUNK = SAMPLE_RATE / 10; // the mic driver fills one 100 ms chunk at a time
static const size_t FRAME = SAMPLE_RATE / 50; // Opus codes 20 ms at a time: 320 samples
static const uint32_t TAP_MS = 300;               // a shorter press keeps recording until the next press
static const size_t SKIP_START = SAMPLE_RATE / 5; // 200 ms, ten whole frames
// Up to 2 queued chunks (200 ms) keep recording after the stop, so the button click sits ~150-350 ms before the end.
static const size_t SKIP_END = SAMPLE_RATE * 35 / 100;

// The audio goes mic -> PCM ring -> Opus encoder -> byte ring -> upload, each stage in its own task or loop, so a
// slow Wi-Fi write can never hold up the mic. Both rings only fill when Wi-Fi can't keep up.
//
// Measured on the stick (bench/opus_bench.cpp): complexity 2 at 24 kbit/s takes 54% of one core at 160 MHz, 100% at 80 MHz.
static const int OPUS_BITRATE = 24000;       // bits per second: ~3 KB/s instead of 32 KB/s raw
static const int OPUS_COMPLEXITY = 2;        // 0..10; higher sounds a little better and needs far more CPU
static const uint32_t RECORDING_MHZ = 160;   // raised to this while recording, if the CPU runs slower
static const size_t PCM_SAMPLES = SAMPLE_RATE * 16; // between the mic and the encoder; a whole number of chunks and frames
static const size_t OUT_BYTES = 1024 * 1024; // encoded audio waiting for Wi-Fi: about 5 minutes
static const size_t MAX_PACKET = 400;        // an Opus packet at this bitrate is ~60 bytes
static const size_t SEG_MIN_BYTES = 2048;    // send when this much is waiting (~0.7 s of audio)...
static const size_t SEG_MAX_BYTES = 8192;    // ...and at most this much per request, when catching up
static const uint32_t BYTES_PER_SECOND = OPUS_BITRATE / 8 + 100; // packets plus their 2-byte lengths, 50 per second

// Counters count from the start of the recording and only grow; a position in a ring is its count % size.
// Each is written by one task only; the others just read it.
static int16_t *pcm;               // PSRAM
static uint8_t *out;               // PSRAM: [u16 length][packet] repeated; `outWritten` is always between packets
static uint8_t *segment;           // one request's worth, copied out of `out` because HTTPClient needs one block
static size_t queued;              // main loop: handed to the mic driver
static volatile size_t ready;      // main loop: recorded by the mic driver
static volatile size_t encodeLimit; // main loop: samples the encoder may use (the last 350 ms may hold the button click)
static volatile size_t encoded;    // encoder: samples used, and no longer needed in the ring
static volatile size_t outWritten; // encoder
static volatile size_t outSent;    // upload task: stored by the relay
static volatile bool streaming;    // a recording is being made or sent
static volatile bool stopping;     // the recording is over and encodeLimit is final
static volatile bool encDone;      // encoder: everything up to encodeLimit is encoded
static volatile bool drained;      // upload task: all but the last part is sent; stopRecording() sends that
static volatile bool resetEncoder; // forget the previous recording
static volatile bool encoderReady; // encoder task: started and warmed up
static volatile uint32_t encodeErrors;
static volatile int lastStatus;    // upload task: the last HTTP status, or a negative error such as -1 for no connection
static volatile uint32_t seq;      // number of the next segment; lets the relay put them in order and drop repeats
static volatile Link recLink;      // how this recording goes to the relay; fixed, so all segments reach the same one
static char recId[17];             // random, names the recording on the relay
static TaskHandle_t uploader, encoderTask;
static uint32_t idleMhz;           // the clock to go back to after a recording; 0 if it wasn't changed
static bool recording;
static uint32_t recStart;

// Wi-Fi credentials live in the ESP32's own Wi-Fi storage; the server URL in our NVS namespace.
static String serverUrl;
static bool wifiSetUp; // a network and a server address are saved; without them the stick only uses the bridge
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
    items[n++] = String("Serial: ") + (usbSerial ? "On" : "Off");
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
    if (i == 4)
    {
      // The computer reads which ports the stick has only when it connects, so restart to show it the change.
      prefs.putBool("serial", usbSerial == nullptr);
      ESP.restart();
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

// The relay's path for the next segment; Wi-Fi puts the server address in front, the bridge its own relay's.
static String streamPath(bool final)
{
  char query[112];
  snprintf(query, sizeof query, "/stream?id=%s&seq=%u&mode=%s&codec=opus&final=%d", recId, (unsigned)seq, MODE_PARAMS[mode], final);
  return query;
}

// --- The bridge: the same requests over USB serial or Bluetooth (lib/bridge/bridge.h has the messages) ---

static volatile unsigned requestNo; // the request waiting for its reply
static volatile bool replyEnded;
static volatile int replyStatus;
static StreamBufferHandle_t replyBody; // the reply's text, from linkTask to bridgePost
// The bridge sends text faster than the stick types it, and nothing holds it back as TCP does over Wi-Fi, so this
// holds a whole reply: about 10,000 words.
static const size_t REPLY_BYTES = 64 * 1024;

static void readFromBridge(bridge::Parser &parser, volatile uint32_t &heardAt, const uint8_t *data, size_t n)
{
  for (size_t i = 0; i < n; i++)
  {
    bridge::Parser::Event e = parser.feed(data[i]);
    if (e == bridge::Parser::HELLO)
      heardAt = millis();
    else if (e == bridge::Parser::BYTE && parser.no == requestNo)
      xStreamBufferSend(replyBody, &data[i], 1, pdMS_TO_TICKS(1000)); // still full by then: nobody is reading anymore
    else if (e == bridge::Parser::END && parser.no == requestNo)
    {
      replyStatus = parser.status;
      __sync_synchronize(); // the status is in place before bridgePost sees the end
      replyEnded = true;
    }
  }
}

// Reads both links all the time, so the "HI"s keep coming in between requests.
static void linkTask(void *)
{
  static bridge::Parser usb, ble;
  static uint8_t buf[256];
  for (;;)
  {
    while (int n = usbSerial ? min(usbSerial->available(), (int)sizeof buf) : 0)
      readFromBridge(usb, heardUsb, buf, usbSerial->read(buf, n));
    readFromBridge(ble, heardBle, buf, blekbd::linkRead(buf, sizeof buf, 10)); // also paces this loop
  }
}

static bool writeToBridge(Link link, const uint8_t *data, size_t n)
{
  if (link == LINK_USB) // only heard on the serial port, so it exists
    return usbSerial->write(data, n) == n;
  return blekbd::linkWrite(data, n);
}

// Sends one request to the relay through the bridge, and writes the reply's text to `reply`. Returns the relay's
// HTTP status, or -1 if the bridge or relay didn't answer, as HTTPClient does: no reply for `timeoutMs`, or a reply
// that broke off halfway.
static int bridgePost(Link link, const String &path, const uint8_t *body, size_t n, Stream *reply, uint32_t timeoutMs)
{
  replyEnded = false;
  xStreamBufferReset(replyBody);
  __sync_synchronize();
  unsigned no = ++requestNo;
  char head[160];
  int headLength = snprintf(head, sizeof head, "POST %u %u %s\n", no, (unsigned)n, path.c_str());
  if (!writeToBridge(link, (const uint8_t *)head, headLength) || !writeToBridge(link, body, n))
    return -1;
  uint8_t buf[128];
  for (uint32_t last = millis(); millis() - last < timeoutMs;)
  {
    if (size_t got = xStreamBufferReceive(replyBody, buf, sizeof buf, pdMS_TO_TICKS(20)))
    {
      last = millis();
      if (reply)
        reply->write(buf, got);
    }
    else if (replyEnded) // linkTask hands over the whole body before the end, so nothing is left
      return replyStatus;
  }
  return -1;
}

// Copies bytes into the ring `out`, or back out of it, wrapping at the end.
static void toOut(size_t at, const uint8_t *from, size_t n)
{
  at %= OUT_BYTES;
  size_t first = min(n, OUT_BYTES - at);
  memcpy(out + at, from, first);
  memcpy(out, from + first, n - first);
}

static void fromOut(size_t at, uint8_t *to, size_t n)
{
  at %= OUT_BYTES;
  size_t first = min(n, OUT_BYTES - at);
  memcpy(to, out + at, first);
  memcpy(to + first, out, n - first);
}

// Turns the mic's PCM into Opus packets, 20 ms at a time, while you speak. It runs on core 0 next to the Wi-Fi
// stack, below its priority, so the main loop on core 1 stays free to feed the mic.
static void encoderMain(void *)
{
  int error;
  OpusEncoder *enc = opus_encoder_create(SAMPLE_RATE, 1, OPUS_APPLICATION_VOIP, &error); // VOIP: the speech coder
  static uint8_t packet[MAX_PACKET];
  if (enc)
  {
    opus_encoder_ctl(enc, OPUS_SET_BITRATE(OPUS_BITRATE));
    opus_encoder_ctl(enc, OPUS_SET_COMPLEXITY(OPUS_COMPLEXITY));
    opus_encoder_ctl(enc, OPUS_SET_SIGNAL(OPUS_SIGNAL_VOICE));
    // The first call makes Opus allocate its 60 KB of scratch memory; do it now, so a memory problem shows at boot.
    static int16_t silence[FRAME];
    encoderReady = opus_encode(enc, silence, FRAME, packet, sizeof packet) > 0;
  }
  for (;;)
  {
    ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(20)); // woken when the mic has more, or polls
    if (!streaming || !encoderReady)
      continue;
    if (resetEncoder)
    {
      opus_encoder_ctl(enc, OPUS_RESET_STATE);
      resetEncoder = false;
    }
    bool stop = stopping; // before the limit: the limit is final once `stopping` is set
    __sync_synchronize();
    size_t limit = encodeLimit;
    bool wrote = false;
    while (encoded + FRAME <= limit && outWritten - outSent + 2 + MAX_PACKET <= OUT_BYTES)
    {
      int n = opus_encode(enc, pcm + encoded % PCM_SAMPLES, FRAME, packet, sizeof packet);
      if (n > 0)
      {
        uint8_t length[2] = {uint8_t(n), uint8_t(n >> 8)};
        toOut(outWritten, length, 2);
        toOut(outWritten + 2, packet, n);
        __sync_synchronize(); // the bytes are in place before the upload task can see them
        outWritten += 2 + n;
        wrote = true;
      }
      else
        encodeErrors++; // skip this frame rather than get stuck on it
      encoded += FRAME;
    }
    if (wrote)
      xTaskNotifyGive(uploader);
    if (stop && encoded + FRAME > limit)
      encDone = true;
  }
}

// Sends the encoded audio to the relay while it is being made, a segment at a time. It runs as its own task,
// so a slow or failed request never holds up the main loop, which has to keep the mic driver fed.
static void uploadTask(void *)
{
  HTTPClient http;
  http.setReuse(true); // one connection for the whole recording, instead of a new one per second
  http.setConnectTimeout(3000);
  http.setTimeout(5000);
  uint32_t lastSend = 0;
  for (;;)
  {
    ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(100)); // woken when the encoder has more, or polls
    if (!streaming)
      continue;
    size_t waiting = outWritten - outSent;
    if (stopping && encDone && waiting <= SEG_MAX_BYTES)
    {
      drained = true; // the rest goes in the final request, whose reply is the transcript
      continue;
    }
    if (!waiting || (recLink == LINK_WIFI ? WiFi.status() != WL_CONNECTED : !reachable(recLink)))
      continue;
    // A second of silence makes tiny packets, so also send what's there once a second.
    if (waiting < SEG_MIN_BYTES && millis() - lastSend < 1000 && !stopping)
      continue;
    size_t n = 0; // whole packets only, so the relay can decode each segment's contents
    for (uint8_t head[2]; n < waiting; n += 2 + (head[0] | head[1] << 8))
    {
      fromOut(outSent + n, head, 2);
      if (n + 2 + (head[0] | head[1] << 8) > SEG_MAX_BYTES)
        break;
    }
    fromOut(outSent, segment, n);
    int status;
    if (recLink != LINK_WIFI)
      status = bridgePost(recLink, streamPath(false), segment, n, nullptr, 5000);
    else
    {
      http.begin(serverUrl + streamPath(false));
      http.addHeader("Authorization", "Bearer " STICK_TOKEN);
      http.addHeader("Content-Type", "application/octet-stream");
      status = http.POST(segment, n);
      http.end();
    }
    lastStatus = status;
    if (status == 200)
    {
      outSent += n; // only now may the encoder reuse these bytes
      seq++;
      lastSend = millis();
    }
    else
      vTaskDelay(pdMS_TO_TICKS(500)); // the same segment, with the same number, is tried again
  }
}

static void startRecording()
{
  if (!encoderReady)
    return drawStatus("Encoder error");
  if (!wifiSetUp && currentLink() == LINK_WIFI)
    return drawStatus("No Wi-Fi: B+boot");
  queued = ready = encodeLimit = outWritten = outSent = 0;
  encoded = SKIP_START; // the codec's start-up transient is never encoded
  seq = 0;
  encodeErrors = lastStatus = 0;
  stopping = drained = encDone = false;
  resetEncoder = true;
  snprintf(recId, sizeof recId, "%08x%08x", (unsigned)esp_random(), (unsigned)esp_random());
  recLink = currentLink();
  // At 80 MHz the encoder can't keep up (100% at complexity 2), so run faster while recording.
  if (getCpuFrequencyMhz() < RECORDING_MHZ)
  {
    idleMhz = getCpuFrequencyMhz();
    setCpuFrequencyMhz(RECORDING_MHZ);
  }
  streaming = recording = true;
  recStart = millis();
  drawStatus("Recording...");
}

// Keeps both of the driver's request slots filled while recording, and tells the encoder what's new.
static void continueRecording()
{
  // A chunk may only overwrite audio that the encoder has already used.
  bool full = false;
  while (M5.Mic.isRecording() < 2 && !(full = queued + CHUNK > encoded + PCM_SAMPLES))
  {
    M5.Mic.record(pcm + queued % PCM_SAMPLES, CHUNK, SAMPLE_RATE);
    queued += CHUNK;
  }
  // isRecording() is the number of chunks the driver still holds: 1 being filled, maybe 1 waiting.
  size_t done = queued - M5.Mic.isRecording() * CHUNK;
  if (done != ready)
  {
    ready = done;
    // Hold back the end, which may be the button click; stopRecording() trims it once the length is known.
    encodeLimit = done > SKIP_END ? done - SKIP_END : 0;
    xTaskNotifyGive(encoderTask);
  }
  static uint32_t lastDraw;
  if (millis() - lastDraw > 250)
  {
    lastDraw = millis();
    char s[32];
    float seconds = (millis() - recStart) / 1000.0f, behind = (outWritten - outSent) / float(BYTES_PER_SECOND);
    if (full)
      snprintf(s, sizeof s, "Full %.0fs", seconds);
    else if (behind > 3) // Wi-Fi or the relay is slow or gone; the buffers hold the audio meanwhile
    {
      // 19 characters fit: minutes once it's long, so "Rec 100m, wait 300s" still fits.
      char total[8];
      if (seconds < 600)
        snprintf(total, sizeof total, "%.0fs", seconds);
      else
        snprintf(total, sizeof total, "%.0fm", seconds / 60);
      snprintf(s, sizeof s, "Rec %s, wait %.0fs", total, behind);
    }
    else
      snprintf(s, sizeof s, "Rec %.1fs", seconds);
    drawStatus(s);
  }
}

// Waits until the encoder is done and the upload task has sent all but the last part.
enum WaitResult
{
  WAIT_OK,
  WAIT_NO_WIFI, // Wi-Fi, or the bridge the recording goes to, was gone for 8 s
  WAIT_STALLED  // Wi-Fi is up, but the relay hasn't accepted anything for 10 s (not running, wrong address, refusing)
};

static WaitResult waitForUpload()
{
  uint32_t lastOnline = millis(), lastDraw = 0, lastProgress = millis();
  size_t seen = outSent;
  while (!drained)
  {
    if (outSent != seen)
    {
      seen = outSent;
      lastProgress = millis();
    }
    if (recLink == LINK_WIFI ? WiFi.status() == WL_CONNECTED : reachable(recLink))
      lastOnline = millis();
    else if (millis() - lastOnline > 8000)
      return WAIT_NO_WIFI;
    if (millis() - lastProgress > 10000)
      return WAIT_STALLED;
    if (millis() - lastDraw > 250)
    {
      lastDraw = millis();
      char s[24];
      snprintf(s, sizeof s, "Sending %.0fs", (outWritten - outSent) / float(BYTES_PER_SECOND));
      drawStatus(s);
    }
    xTaskNotifyGive(encoderTask);
    xTaskNotifyGive(uploader);
    delay(20);
  }
  return WAIT_OK;
}

// What went wrong with the upload, in words that fit the screen's 19 characters. HTTPClient reports a negative
// number when it couldn't connect or lost the connection; anything else is the relay's own HTTP status.
static void showUploadError(int status)
{
  char s[24];
  if (status < 0)
    snprintf(s, sizeof s, "Relay unreachable");
  else
    snprintf(s, sizeof s, "Relay error %d", status);
  drawStatus(s);
}

// Sends the rest of the recording and types or saves the reply. `from` and `to` are the trimmed samples in the ring.
static void finishRecording(size_t from, size_t to)
{
  if (to - from < FRAME)
    return drawStatus("Too short");
  encodeLimit = to;
  __sync_synchronize();
  stopping = true; // after the limit, which is final now
  // On failure the relay keeps what it got, but doesn't transcribe it.
  WaitResult waited = waitForUpload();
  if (waited == WAIT_NO_WIFI)
    return drawStatus(recLink == LINK_WIFI ? "No Wi-Fi" : "Bridge gone");
  if (waited == WAIT_STALLED)
    return showUploadError(lastStatus);
  size_t last = outWritten - outSent; // at most SEG_MAX_BYTES, possibly 0
  fromOut(outSent, segment, last);
  drawStatus("Transcribing...");
  TypingStream typing;
  uint32_t start = millis();
  int status;
  if (recLink != LINK_WIFI)
    status = bridgePost(recLink, streamPath(true), segment, last, mode == KEYBOARD ? &typing : nullptr, 60000);
  else
  {
    HTTPClient http;
    http.begin(serverUrl + streamPath(true));
    http.addHeader("Authorization", "Bearer " STICK_TOKEN);
    http.addHeader("Content-Type", "application/octet-stream");
    http.setTimeout(60000); // a long note takes a while to transcribe (the most HTTPClient allows is 65 s)
    status = http.POST(segment, last);
    if (status == 200 && mode == KEYBOARD)
    {
      int result = http.writeToStream(&typing);
      if (result < 0)
        status = result; // the connection was lost halfway, so the typed text is incomplete
    }
    http.end();
  }
  outSent = outWritten;
  if (status != 200)
    return showUploadError(status);
  if (mode == NOTE)
    return drawStatus("Saved");
  if (!typing.count)
    return drawStatus("Nothing heard");
  char s[24];
  snprintf(s, sizeof s, "%u ch in %.1fs", typing.count, (millis() - start) / 1000.0f);
  drawStatus(s);
}

static void stopRecording()
{
  recording = false;
  while (M5.Mic.isRecording())
    delay(1); // let the last queued chunks finish
  ready = queued;
  // Skip the codec's power-on transient and the click of the button.
  size_t from = min(queued, SKIP_START), to = queued > from + SKIP_END ? queued - SKIP_END : from;
  if (canLog() && queued <= PCM_SAMPLES)
  { // true only while a program on the computer has the port open; only up to 16 s, which is what the ring holds
    size_t bytes = (to - from) * sizeof(int16_t);
    usbSerial->printf("WAV %u\n", (unsigned)bytes);
    usbSerial->write((const uint8_t *)(pcm + from), bytes); // raw little-endian PCM; tools/receive_wav.py adds the header
  }
  finishRecording(from, to);
  streaming = false;
  if (canLog())
    usbSerial->printf("Encoder: %u failed frames, %u bytes of its stack never used, %u bytes of internal RAM free\n",
                  (unsigned)encodeErrors, (unsigned)uxTaskGetStackHighWaterMark(encoderTask), (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
  if (idleMhz)
  {
    setCpuFrequencyMhz(idleMhz);
    idleMhz = 0;
  }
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
  prefs.begin("stick");
  if (prefs.getBool("serial", false))
  {
    usbSerial = new USBCDC(0); // adds the port to what the stick tells the computer it is, so before USB.begin()
    usbSerial->begin();
  }
  USB.begin();
  // The codec outputs ~0.8 s of zeros after it starts, so it runs from boot instead of per recording.
  M5.Speaker.end(); // mic and speaker share one audio codec and I2S bus
  M5.Mic.begin();
  pcm = (int16_t *)ps_malloc(PCM_SAMPLES * sizeof(int16_t));
  out = (uint8_t *)ps_malloc(OUT_BYTES);
  segment = (uint8_t *)ps_malloc(SEG_MAX_BYTES);
  if (!pcm || !out || !segment)
    pcm = nullptr;
  serverUrl = prefs.getString("server", "");
  M5.update();
  bool portalAsked = prefs.getBool("portal", false);
  if (portalAsked)
    prefs.remove("portal");
  // Only when asked: over the laptop bridge the stick needs no Wi-Fi.
  if (portalAsked || M5.BtnB.isPressed())
    runWifiPortal();
  WiFi.mode(WIFI_STA); // before the check: it reads the saved network from the Wi-Fi driver
  wifiSetUp = !serverUrl.isEmpty() && WiFiManager().getWiFiIsSaved();
  if (wifiSetUp)
  {
    WiFi.begin(); // saved network; connects in the background and reconnects by itself
    // Modem sleep: the radio sleeps between the router's beacons. MAX skips more of them than the default
    // (MIN), which saves current when idle at the cost of some latency on the first packet.
    WiFi.setSleep(WIFI_PS_MAX_MODEM);
  }
  else
    WiFi.mode(WIFI_OFF); // saves the battery
  blekbd::begin("PathosDictator", prefs.getBool("bt", true));
  // Priority above loop() (1), so sending keeps up while the main loop is busy, e.g. drawing the screen.
  static StaticStreamBuffer_t replyState;
  replyBody = xStreamBufferCreateStatic(REPLY_BYTES, 1, (uint8_t *)ps_malloc(REPLY_BYTES + 1), &replyState); // +1: FreeRTOS needs it
  xTaskCreatePinnedToCore(linkTask, "link", 4096, nullptr, 2, nullptr, 1);
  xTaskCreatePinnedToCore(uploadTask, "upload", 8192, nullptr, 2, &uploader, 1);
  // Core 0 has the Wi-Fi stack, which outranks this task, so the encoder never delays the main loop on core 1.
  xTaskCreatePinnedToCore(encoderMain, "opus", 16384, nullptr, 1, &encoderTask, 0);
  drawScreen(pcm ? "Ready" : "No PSRAM!");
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
  esp_sleep_enable_ext1_wakeup(1ULL << BTN_A_PIN, ESP_EXT1_WAKEUP_ANY_LOW);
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
  static Link shownLink;
  if (((WiFi.status() == WL_CONNECTED) != wasOnline || currentLink() != shownLink) && !recording)
  {
    wasOnline = WiFi.status() == WL_CONNECTED;
    shownLink = currentLink();
    drawScreen(wasOnline || shownLink != LINK_WIFI || !wifiSetUp ? "Ready" : "Connecting...");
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
  if (pcm)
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
