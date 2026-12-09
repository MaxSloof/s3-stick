// Opus encoder benchmark: how much of one CPU core the encoder needs at 80, 160 and 240 MHz.
// Build and flash with `pio run -e opus-bench -t upload`, then open the serial monitor (`pio device monitor`).
// Press A and speak for 10 s; the stick then encodes that recording with each setting and prints a table.
//
// Opus cuts audio into 20 ms frames and has to finish each frame in less than 20 ms to keep up with the
// mic. "Load" is the share of those 20 ms the encoder spends: 50% means half of one core is busy encoding.
// Wi-Fi, Bluetooth and the screen are off here, so the real firmware needs headroom on top of this.
#include <M5Unified.h>
#include <opus.h>

static const uint32_t SAMPLE_RATE = 16000;
static const int FRAME = SAMPLE_RATE / 50; // 20 ms = 320 samples
static const size_t SECONDS = 10;
static const size_t SAMPLES = SAMPLE_RATE * SECONDS;
static const size_t CHUNK = SAMPLE_RATE / 10;

struct Setting
{
  int complexity; // 0..10: how hard the encoder searches for a good description of each frame
  int bitrate;    // bits per second
};
static const Setting SETTINGS[] = {{0, 16000}, {0, 24000}, {2, 24000}, {5, 24000}, {8, 24000}, {10, 24000}};
static const uint32_t CLOCKS[] = {240, 160, 80};

static int16_t *audio;

static void show(const char *text)
{
  M5.Display.fillRect(0, 8, M5.Display.width(), 20, TFT_BLACK);
  M5.Display.drawString(text, 8, 8);
}

static void record()
{
  show("A: record 10 s");
  while (!M5.BtnA.wasPressed())
  {
    M5.update();
    delay(10);
  }
  show("Speak now...");
  // Same mic set-up as the firmware: two 100 ms requests queued at a time.
  for (size_t queued = 0; queued < SAMPLES;)
    if (M5.Mic.isRecording() < 2)
    {
      M5.Mic.record(audio + queued, CHUNK, SAMPLE_RATE);
      queued += CHUNK;
    }
    else
      delay(1);
  while (M5.Mic.isRecording())
    delay(1);
}

// Encodes the whole recording once; prints and returns the average load in percent.
static float run(OpusEncoder *enc, uint32_t mhz, const Setting &s)
{
  opus_encoder_ctl(enc, OPUS_RESET_STATE);
  opus_encoder_ctl(enc, OPUS_SET_COMPLEXITY(s.complexity));
  opus_encoder_ctl(enc, OPUS_SET_BITRATE(s.bitrate));
  static uint8_t packet[400];
  int64_t total = 0, worst = 0;
  size_t bytes = 0, frames = 0;
  for (size_t at = 0; at + FRAME <= SAMPLES; at += FRAME, frames++)
  {
    int64_t t = esp_timer_get_time();
    int n = opus_encode(enc, audio + at, FRAME, packet, sizeof packet);
    t = esp_timer_get_time() - t;
    if (n < 0)
    {
      Serial.printf("encode error %d\n", n);
      return -1;
    }
    total += t;
    worst = max(worst, t);
    bytes += n;
  }
  float avg = float(total) / frames, load = avg / 200.0f; // percent of the 20 000 us a frame lasts
  Serial.printf("| %3u MHz | %2d | %2d kbit/s | %5.0f us | %5lld us | %5.1f%% | %4.1f kbit/s |\n", (unsigned)mhz,
                s.complexity, s.bitrate / 1000, avg, (long long)worst, load, bytes * 8.0f / SECONDS / 1000);
  return load;
}

static void benchTask(void *)
{
  int error;
  // VOIP: tuned for speech, uses the SILK speech coder at these bitrates.
  OpusEncoder *enc = opus_encoder_create(SAMPLE_RATE, 1, OPUS_APPLICATION_VOIP, &error);
  if (!enc)
  {
    Serial.printf("opus_encoder_create failed: %d\n", error);
    show("Opus error");
    vTaskDelete(nullptr);
  }
  Serial.printf("Encoder state: %d bytes\n", opus_encoder_get_size(1));
  for (;;)
  {
    record();
    M5.Display.fillRect(0, 40, M5.Display.width(), 72, TFT_BLACK);
    Serial.println("\n| Clock | Complexity | Bitrate | Avg per frame | Worst frame | Load | Real bitrate |");
    Serial.println("| --- | --- | --- | --- | --- | --- | --- |");
    for (int i = 0; i < 3; i++)
    {
      uint32_t mhz = CLOCKS[i];
      setCpuFrequencyMhz(mhz);
      for (const Setting &s : SETTINGS)
      {
        char line[32];
        snprintf(line, sizeof line, "%u MHz, c%d...", (unsigned)mhz, s.complexity);
        show(line);
        float load = run(enc, mhz, s);
        Serial.flush();
        if (s.complexity == 0 && s.bitrate == 24000)
        { // one line per clock on screen, below the status line
          snprintf(line, sizeof line, "%u MHz c0: %.0f%%", (unsigned)mhz, load);
          M5.Display.drawString(line, 8, 40 + 24 * i);
        }
      }
    }
    setCpuFrequencyMhz(240);
    Serial.printf("Free internal RAM %u, free PSRAM %u\n", (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
                  (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
    show("Done. A: again");
  }
}

void setup()
{
  M5.begin();
  M5.Display.setRotation(1);
  M5.Display.setTextSize(2);
  Serial.begin();
  M5.Speaker.end(); // mic and speaker share one codec
  M5.Mic.begin();
  audio = (int16_t *)ps_malloc(SAMPLES * sizeof(int16_t));
  // The fixed-point encoder keeps big buffers on a heap "pseudostack", but SILK still needs real stack too.
  xTaskCreatePinnedToCore(benchTask, "bench", 32768, nullptr, 1, nullptr, 1);
}

void loop() { vTaskDelete(nullptr); }
