#include <BLEDevice.h>
#include <BLEServer.h>
#include <BLEUtils.h>
#include <BLE2902.h>
#include <Preferences.h>  // built into the ESP32 core — no new library install needed
#if CONFIG_IDF_TARGET_ESP32C3   // drives the strips over SPI, see "Strip output"
#include <driver/spi_master.h>
#include <esp_rom_gpio.h>
#include <soc/gpio_sig_map.h>
#include <soc/spi_periph.h>
#endif

// ---------- Assignable pins ----------
// Per board: the GPIOs that can drive an output, how many can do PWM at once
// and the battery sense pin. The web page reads the list from the board and
// saved setups use the position in it, so only ever add new pins at the end.
// There is no Serial logging: it would drive one of these pins.
#if CONFIG_IDF_TARGET_ESP32S3
// ESP32-S3 Super Mini. Left out: 0, 45, 46 (read at power-on), 19, 20 (USB),
// 26-37 (flash/PSRAM) and 1 (battery). 48 also drives the onboard RGB LED.
const int ALLOWED_PINS[] = { 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 21, 38, 39, 40, 41, 42, 43, 44, 47, 48 };
const uint8_t MAX_PWM = 8;
const int BATTERY_PIN = 1;
#elif CONFIG_IDF_TARGET_ESP32C3
// ESP32-C3 Super Mini. Left out: 0 (battery), 11-17 (flash) and 18, 19 (USB).
// 2, 8 and 9 are read at power-on; 9 is also the BOOT button.
const int ALLOWED_PINS[] = { 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 20, 21 };
const uint8_t MAX_PWM = 6;
const int BATTERY_PIN = 0;
#elif CONFIG_IDF_TARGET_ESP32
// Original ESP32 (D1 mini32). Left out: 3 (driven by the USB chip), 6-11
// (flash) and 34-39 (input only).
const int ALLOWED_PINS[] = { 4, 5, 12, 13, 14, 15, 16, 17, 18, 19, 21, 22, 23, 25, 26, 27, 32, 33, 0, 1, 2 };
const uint8_t MAX_PWM = 16;
const int BATTERY_PIN = 35;
#else
#error "No pin list for this chip: use an ESP32, ESP32-S3 or ESP32-C3"
#endif
const int NUM_PINS = sizeof(ALLOWED_PINS) / sizeof(ALLOWED_PINS[0]);

// ---------- Battery monitoring ----------
// Fixed hardware sense pin — not part of the configurable pin pool,
// since it's not an output and shouldn't be reassignable.
// Voltage divider (2x 100k) halves the LiPo voltage before it
// reaches the ADC pin, so real battery voltage = 2x what we read.
const float DIVIDER_RATIO = 2.0;      // R1=R2=100k -> divide by 2
const float BATTERY_EMPTY_V = 3.3;    // rough single-cell LiPo empty cutoff
const float BATTERY_FULL_V = 4.2;     // single-cell LiPo full charge
const unsigned long BATTERY_READ_INTERVAL_MS = 5000;  // how often to sample
unsigned long lastBatteryReadTime = 0;

float smoothedBatteryPercent = -1;  // -1 = not yet initialized
const float BATTERY_SMOOTHING_ALPHA = 0.15;  // lower = smoother/slower to react

// ---------- Duty ramping ----------
// BLE writes only set the *target* duty. The main loop steps the
// actual PWM output toward that target a little at a time instead
// of jumping instantly — this softens motor startup current so a
// slider flick to full speed doesn't yank a big current spike from
// the battery all at once. Applied uniformly to all pins — harmless
// for LEDs, meaningfully protective for anything with a motor.
volatile uint8_t targetDuty[NUM_PINS] = { 0 };
uint8_t currentDuty[NUM_PINS] = { 0 };

const unsigned long RAMP_INTERVAL_MS = 15;  // how often we take a step
const uint8_t RAMP_STEP = 3;                // duty change per step (lower = gentler/slower ramp)
unsigned long lastRampTime = 0;

// ---------- PWM (LEDC) config ----------
const int PWM_FREQ = 5000;       // 5 kHz, fine for LEDs/motors
const int PWM_RESOLUTION = 8;    // 8-bit -> duty range 0-255

// ---------- LED strips (SK6812 RGBW, one data pin each) ----------
const int MAX_STRIPS = 4;
// One strip per RMT channel; the C3, which uses SPI, is held to 2 as well
const uint8_t MAX_ACTIVE_STRIPS = min(MAX_STRIPS, SOC_RMT_TX_CANDIDATES_PER_GROUP);
const int MAX_LEDS = 150;
const uint32_t STRIP_MAX_MA = 500;     // shared by all strips; raise only if the 5 V supply can take it
const uint32_t MA_PER_CHANNEL = 20;    // per LED per colour at full, rounded up
const unsigned long STRIP_INTERVAL_MS = 20;  // one animation frame

// Same order as the web page's effect buttons
enum { FX_STATIC, FX_RAINBOW, FX_CHASE, FX_THEATER, FX_BLINK, FX_COUNT };

// The strip characteristic reads as MAX_STRIPS of these 8 bytes and is written
// as the strip number followed by one of them:
// pin index (255 = unused), LED count, R, G, B, W, brightness, effect
volatile uint8_t strips[MAX_STRIPS][8];  // filled in setup()
uint8_t frame[MAX_LEDS][4];            // one animation frame, R G B W per LED
const uint8_t WIRE_ORDER[4] = { 1, 0, 2, 3 };  // the strip wants G R B W
int drivenPin[MAX_STRIPS] = { -1, -1, -1, -1 };  // ALLOWED_PINS index RMT drives now
int nextStrip = 0;
unsigned long lastStripTime = 0;

// ---------- Persistent storage ----------
// The pins are always physically available — what's configurable
// is which of them get grouped into which labeled slider. That
// grouping is just an opaque JSON string as far as the ESP32 is
// concerned; we don't parse it, just store/return it, so no JSON
// library is needed here. Format (decided by the web page):
//   [{"label":"Ears","pins":[0,1]}, {"label":"Tail","pins":[9]}]
// where each pin index maps to ALLOWED_PINS[index]. An empty "[]"
// means nothing configured yet — that's what tells the page to show
// the first-time setup wizard.
Preferences prefs;
String savedChannelConfig = "[]";

// BLE advertised name doubles as the page's displayed title. Default
// the very first boot (nothing saved yet) is "Fursuit32".
String savedDeviceName = "Fursuit32";

// Icon/background image URLs — pure passthrough, same idea as the
// channel config. Format: {"icon":"<url or empty>","background":"<url or empty>"}
String savedSiteSettings = "{}";

// ---------- BLE UUIDs ----------
// One characteristic per assignable pin, generated as
// ...789a01, ...789a02 and so on (hex) to keep this file short
// instead of hand-writing a #define each. Fixed-purpose characteristics
// use a separate ...789bNN range so they can never collide.
#define SERVICE_UUID "12345678-1234-1234-1234-123456789abc"
#define BATTERY_UUID "12345678-1234-1234-1234-123456789b01"
#define CONFIG_UUID  "12345678-1234-1234-1234-123456789b02"
#define NAME_UUID    "12345678-1234-1234-1234-123456789b03"
#define SITE_UUID    "12345678-1234-1234-1234-123456789b04"
#define STRIP_UUID   "12345678-1234-1234-1234-123456789b05"
#define BOARD_UUID   "12345678-1234-1234-1234-123456789b06"

String pinCharUuid(int index) {
  char buf[6];
  snprintf(buf, sizeof(buf), "%02x", index + 1);  // 01, 02, ... (hex)
  return "12345678-1234-1234-1234-123456789a" + String(buf);
}

BLEServer *pServer = nullptr;
BLECharacteristic *pPinChars[NUM_PINS];
BLECharacteristic *pCharBattery = nullptr;
BLECharacteristic *pCharConfig = nullptr;
BLECharacteristic *pCharName = nullptr;
BLECharacteristic *pCharSite = nullptr;

bool deviceConnected = false;

// ---------- Server connect/disconnect callbacks ----------
class ServerCallbacks : public BLEServerCallbacks {
  void onConnect(BLEServer *server) override {
    deviceConnected = true;
  }
  void onDisconnect(BLEServer *server) override {
    deviceConnected = false;
    BLEDevice::startAdvertising();
  }
};

// ---------- Per-pin write handler ----------
// One instance per pin, each remembering which index it owns. Reads
// raw bytes via getData()/getLength() instead of getValue() as a
// String — Arduino's String treats a 0x00 byte as a terminator, so a
// written value of 0 would come back as a zero-length String and
// silently get skipped. Sets only the *target* duty; loop() ramps
// the actual PWM output toward it.
class PwmPinCallback : public BLECharacteristicCallbacks {
  public:
    PwmPinCallback(int idx) : index(idx) {}
    void onWrite(BLECharacteristic *characteristic) override {
      uint8_t *data = characteristic->getData();
      size_t len = characteristic->getLength();
      if (len > 0 && data != nullptr) {
        targetDuty[index] = data[0];
      }
    }
  private:
    int index;
};

// ---------- Battery reading ----------
// analogReadMilliVolts() gives calibrated millivolts at the pin
// (accounting for the ESP32's ADC attenuation/calibration), which
// is more accurate than raw analogRead() counts. We then undo the
// voltage divider and map the result to a rough 0-100% estimate.
// Note: LiPo discharge isn't linear, so this is an approximation,
// not a precise fuel gauge — good enough for "roughly how full".
//
// The raw reading also sags under load: pulling current for a
// motor/LEDs briefly drops the battery's terminal voltage due to
// its internal resistance, even though true charge hasn't changed.
// We smooth readings with an exponential moving average so a motor
// spin-up doesn't make the percentage visibly jump around.
uint8_t readBatteryPercent() {
  uint32_t pinMilliVolts = analogReadMilliVolts(BATTERY_PIN);
  float batteryVolts = (pinMilliVolts / 1000.0) * DIVIDER_RATIO;

  float rawPercent = (batteryVolts - BATTERY_EMPTY_V) / (BATTERY_FULL_V - BATTERY_EMPTY_V) * 100.0;
  rawPercent = constrain(rawPercent, 0.0, 100.0);

  if (smoothedBatteryPercent < 0) {
    smoothedBatteryPercent = rawPercent;
  } else {
    smoothedBatteryPercent += (rawPercent - smoothedBatteryPercent) * BATTERY_SMOOTHING_ALPHA;
  }

  return (uint8_t)smoothedBatteryPercent;
}

// Holds an unused pin low
void releasePin(int pin) {
  pinMode(pin, OUTPUT);
  digitalWrite(pin, LOW);
}

// Switches a pin off and makes it read back as off
void clearPin(int i) {
  uint8_t zero = 0;
  targetDuty[i] = 0;
  pPinChars[i]->setValue(&zero, 1);
}

// Saves whatever JSON the page writes here straight to flash, no
// parsing needed on this side. Also zeroes every pin's target duty
// as a safety measure — if the page is reassigning which pins mean
// what, we don't want a pin left spinning at a stale value under
// its old label.
class ConfigCallback : public BLECharacteristicCallbacks {
  void onWrite(BLECharacteristic *characteristic) override {
    uint8_t *data = characteristic->getData();
    size_t len = characteristic->getLength();
    if (data == nullptr) return;

    String newConfig = "";
    for (size_t i = 0; i < len; i++) newConfig += (char)data[i];

    savedChannelConfig = newConfig;
    prefs.putString("cfg", savedChannelConfig);

    for (int i = 0; i < NUM_PINS; i++) clearPin(i);
  }
};

// Changing the BLE advertised name isn't something this BLE stack can
// do live — it's set once at BLEDevice::init() and stays fixed after
// that. The reliable way to actually re-advertise under a new name is
// to save it and reboot. The page knows this happens and tells the
// user to reconnect after a few seconds.
class NameCallback : public BLECharacteristicCallbacks {
  void onWrite(BLECharacteristic *characteristic) override {
    uint8_t *data = characteristic->getData();
    size_t len = characteristic->getLength();
    if (data == nullptr || len == 0) return;

    String newName = "";
    for (size_t i = 0; i < len; i++) newName += (char)data[i];

    prefs.putString("name", newName);
    delay(300);  // give the BLE write response a moment to actually go out before we drop the connection
    ESP.restart();
  }
};

// Icon/background URLs — pure passthrough like ConfigCallback, no
// restart needed since these only affect how the page renders itself.
class SiteCallback : public BLECharacteristicCallbacks {
  void onWrite(BLECharacteristic *characteristic) override {
    uint8_t *data = characteristic->getData();
    size_t len = characteristic->getLength();
    if (data == nullptr) return;

    String newSettings = "";
    for (size_t i = 0; i < len; i++) newSettings += (char)data[i];

    savedSiteSettings = newSettings;
    prefs.putString("site", savedSiteSettings);
  }
};

// Only the pin and LED count of each strip are kept in flash
void saveStrips() {
  uint8_t saved[MAX_STRIPS * 2];
  for (int s = 0; s < MAX_STRIPS; s++) {
    saved[s * 2] = strips[s][0];
    saved[s * 2 + 1] = strips[s][1];
  }
  prefs.putBytes("strips", saved, sizeof(saved));
}

// Colour and effect changes are not saved; only the pins and LED counts are.
class StripCallback : public BLECharacteristicCallbacks {
  void onWrite(BLECharacteristic *characteristic) override {
    uint8_t *data = characteristic->getData();
    bool ok = characteristic->getLength() == 9 && data[0] < MAX_STRIPS &&
              (data[1] < NUM_PINS || data[1] == 255) && data[2] <= MAX_LEDS && data[8] < FX_COUNT;
    int others = 0;
    for (int s = 0; ok && s < MAX_STRIPS; s++) {
      if (s == data[0] || data[1] == 255) continue;
      if (strips[s][0] == data[1]) ok = false;  // pin taken
      others += strips[s][0] != 255;
    }
    if (others >= MAX_ACTIVE_STRIPS) ok = false;  // no RMT channel left
    if (ok) {
      int slot = data[0];
      bool moved = data[1] != strips[slot][0] || data[2] != strips[slot][1];
      for (int i = 0; i < 8; i++) strips[slot][i] = data[i + 1];
      if (moved) saveStrips();
    }
    characteristic->setValue((uint8_t *)strips, sizeof(strips));  // reads return every strip
  }
};

// A pin holds a PWM channel only while its duty is above 0: there are more
// assignable pins than channels.
void setDuty(int i, uint8_t duty) {
  int pin = ALLOWED_PINS[i];
  if (duty == currentDuty[i]) return;
  if (currentDuty[i] == 0 && !ledcAttach(pin, PWM_FREQ, PWM_RESOLUTION)) {
    clearPin(i);  // all channels busy: drop the request, don't start it later
    return;
  }
  ledcWrite(pin, duty);
  if (duty == 0) {
    ledcDetach(pin);
    releasePin(pin);
  }
  currentDuty[i] = duty;
}

// Position 0-255 round the colour wheel, written as R G B
void rainbow(uint8_t pos, uint8_t *px) {
  uint8_t p = pos % 255, rise = p % 85 * 3, fall = 255 - rise;
  if (p < 85)       { px[0] = fall; px[1] = rise; }  // red to green
  else if (p < 170) { px[1] = fall; px[2] = rise; }  // green to blue
  else              { px[2] = fall; px[0] = rise; }  // blue to red
}

// Draws the effect as it looks t milliseconds in. LEDs past `count` stay
// black, so shortening the strip clears the rest.
void drawFrame(const uint8_t *rgbw, int count, uint8_t effect, unsigned long t) {
  memset(frame, 0, sizeof(frame));
  for (int i = 0; i < count; i++) {
    if (effect == FX_RAINBOW) {
      rainbow(i * 256 / count - t / 10, frame[i]);
      continue;
    }
    bool lit = true;
    if (effect == FX_CHASE)   lit = (i + count - t / 40 % count) % count <= count / 5;
    if (effect == FX_THEATER) lit = (i + 3 - t / 120 % 3) % 3 == 0;
    if (effect == FX_BLINK)   lit = t / 500 % 2 == 0;
    if (lit) memcpy(frame[i], rgbw, 4);
  }
}

// ---------- Strip output ----------
// attachStrip() takes a pin, writeStrip() sends MAX_LEDS * 4 bytes in wire
// order, detachStrip() lets go. resizeStrips() is true if the strips have to be
// attached again because their number changed.
#if CONFIG_IDF_TARGET_ESP32C3
// SPI with DMA: the hardware feeds the whole frame by itself, so Bluetooth
// interrupts can't disturb it on this single core. 4 SPI bits at 3.2 MHz make
// one strip bit: 1000 = 0, 1100 = 1.
const int STRIP_GAP = 40;  // 100 us of low before and after: latches the frame
DMA_ATTR uint8_t stripSpi[STRIP_GAP + MAX_LEDS * 16 + STRIP_GAP];  // zeroed, only the middle changes
spi_device_handle_t spi = nullptr;

bool attachStrip(int pin) {
  if (!spi) {
    spi_bus_config_t bus = {};  // also makes the data line idle low
    bus.mosi_io_num = pin;
    bus.miso_io_num = bus.sclk_io_num = bus.quadwp_io_num = bus.quadhd_io_num = -1;
    bus.max_transfer_sz = sizeof(stripSpi);
    spi_device_interface_config_t device = {};
    device.clock_speed_hz = 3200000;
    device.spics_io_num = -1;
    device.queue_size = 1;
    if (spi_bus_initialize(SPI2_HOST, &bus, SPI_DMA_CH_AUTO) != ESP_OK) return false;
    if (spi_bus_add_device(SPI2_HOST, &device, &spi) != ESP_OK) {
      spi_bus_free(SPI2_HOST);
      return false;
    }
  }
  pinMode(pin, OUTPUT);  // a plain low pin between frames
  digitalWrite(pin, LOW);
  return true;
}

void writeStrip(int pin, const uint8_t *data) {
  const uint8_t pairs[4] = { 0x88, 0x8C, 0xC8, 0xCC };  // two strip bits per SPI byte
  uint8_t *out = stripSpi + STRIP_GAP;
  for (int i = 0; i < MAX_LEDS * 4; i++) {
    for (int shift = 6; shift >= 0; shift -= 2) *out++ = pairs[(data[i] >> shift) & 3];
  }
  spi_transaction_t frameOut = {};
  frameOut.length = sizeof(stripSpi) * 8;
  frameOut.tx_buffer = stripSpi;
  // One SPI port serves every strip: route it to this pin just for its frame
  esp_rom_gpio_connect_out_signal(pin, spi_periph_signal[SPI2_HOST].spid_out, false, false);
  spi_device_transmit(spi, &frameOut);
  esp_rom_gpio_connect_out_signal(pin, SIG_GPIO_OUT_IDX, false, false);
}

void detachStrip(int pin) {}

bool resizeStrips(int used) { return false; }

#else
// RMT. 100 ns ticks, valid for both SK6812 datasheet revisions:
// 0 = 0.3 us high, 0.9 low; 1 = 0.7 high, 0.6 low.
rmt_reserve_memsize_t stripBlocks = RMT_MEM_NUM_BLOCKS_1;  // RMT memory per strip
rmt_data_t stripBits[MAX_LEDS * 32];

bool attachStrip(int pin) {
  return rmtInit(pin, RMT_TX_MODE, stripBlocks, 10000000);
}

void writeStrip(int pin, const uint8_t *data) {
  for (int i = 0; i < MAX_LEDS * 32; i++) {
    bool one = data[i / 8] & (0x80 >> (i % 8));
    stripBits[i].level0 = 1;
    stripBits[i].duration0 = one ? 7 : 3;
    stripBits[i].level1 = 0;
    stripBits[i].duration1 = one ? 6 : 9;
  }
  rmtWrite(pin, stripBits, MAX_LEDS * 32, 100);
}

void detachStrip(int pin) {
  rmtDeinit(pin);
}

// Share the chip's RMT memory blocks (8, 4 on the S3) between the strips in
// use: the more each gets, the fewer refill interrupts can be late
bool resizeStrips(int used) {
  int share = used < 2 ? 1 : used == 2 ? 2 : 4;
  rmt_reserve_memsize_t blocks = (rmt_reserve_memsize_t)(SOC_RMT_TX_CANDIDATES_PER_GROUP / share);
  bool resize = blocks != stripBlocks;
  stripBlocks = blocks;
  return resize;
}
#endif

// Dims frame[] and sends it. Brightness is a share of what the current budget
// allows for this frame (counted as at least minSum, so theater's phases match).
void sendStrip(int pin, uint32_t brightness, uint32_t minSum, uint32_t budget) {
  const uint8_t *bytes = &frame[0][0];
  uint32_t sum = 0;
  for (size_t i = 0; i < sizeof(frame); i++) sum += bytes[i];
  sum = max(sum, minSum);
  uint32_t mA = max<uint32_t>(sum * MA_PER_CHANNEL / 255, budget);

  uint8_t wire[MAX_LEDS * 4];
  for (size_t i = 0; i < sizeof(frame); i++) {
    wire[i] = frame[i / 4][WIRE_ORDER[i % 4]] * brightness * budget / (255 * mA);
  }
  writeStrip(pin, wire);
}

bool isStripPin(int i) {
  for (int s = 0; s < MAX_STRIPS; s++) {
    if (drivenPin[s] == i) return true;
  }
  return false;
}

int wantedPin(int s) {
  uint8_t pin = strips[s][0];  // read once: the BLE task can change it
  return pin < NUM_PINS ? pin : -1;
}

// Runs from loop() only, one strip per call. Resending every time also repairs
// a frame that a Bluetooth or flash-write interrupt corrupted.
void updateStrips() {
  int used = 0;
  for (int s = 0; s < MAX_STRIPS; s++) used += wantedPin(s) >= 0;
  bool resize = resizeStrips(used);

  // Release every old pin first, so another strip can take it over
  for (int s = 0; s < MAX_STRIPS; s++) {
    if (drivenPin[s] < 0 || (!resize && drivenPin[s] == wantedPin(s))) continue;
    int pin = ALLOWED_PINS[drivenPin[s]];
    memset(frame, 0, sizeof(frame));
    sendStrip(pin, 0, 0, STRIP_MAX_MA);
    detachStrip(pin);
    releasePin(pin);
    clearPin(drivenPin[s]);
    drivenPin[s] = -1;
  }

  int s = nextStrip;
  nextStrip = (nextStrip + 1) % MAX_STRIPS;
  int wanted = wantedPin(s);
  if (wanted < 0) return;

  if (drivenPin[s] < 0) {  // take the new pin away from PWM
    clearPin(wanted);
    setDuty(wanted, 0);
    if (!attachStrip(ALLOWED_PINS[wanted])) return;
    drivenPin[s] = wanted;
  }

  uint32_t active = 0;
  for (int i = 0; i < MAX_STRIPS; i++) active += drivenPin[i] >= 0;

  uint8_t state[8];
  for (int i = 0; i < 8; i++) state[i] = strips[s][i];
  int count = state[1];
  uint8_t effect = state[7];
  drawFrame(state + 2, count, effect, millis());
  uint32_t fullestPhase = (count + 2) / 3 * (state[2] + state[3] + state[4] + state[5]);
  sendStrip(ALLOWED_PINS[wanted], state[6], effect == FX_THEATER ? fullestPhase : 0, STRIP_MAX_MA / active);
}

void setup() {
  // ---- Load saved channel config, name, and site settings from flash ----
  prefs.begin("fursuit32", false);
  savedChannelConfig = prefs.getString("cfg", "[]");
  savedDeviceName = prefs.getString("name", "Fursuit32");
  savedSiteSettings = prefs.getString("site", "{}");
  // Unused strips are pink at brightness 0, so a new one starts dark
  const uint8_t blank[8] = { 255, 0, 255, 40, 90, 0, 0, FX_STATIC };
  for (int n = 0; n < MAX_STRIPS; n++) {
    for (int i = 0; i < 8; i++) strips[n][i] = blank[i];
  }
  uint8_t saved[MAX_STRIPS * 2];
  size_t found = prefs.getBytes("strips", saved, sizeof(saved));
  for (size_t n = 0; n < found / 2; n++) {
    if (saved[n * 2 + 1] <= MAX_LEDS) {
      strips[n][0] = saved[n * 2];
      strips[n][1] = saved[n * 2 + 1];
    }
  }

  // ---- Hold every assignable pin low ----
  // PWM is attached later, per pin, when it is first switched on.
  for (int i = 0; i < NUM_PINS; i++) releasePin(ALLOWED_PINS[i]);

  // ---- Set up BLE ----
  BLEDevice::init(savedDeviceName.c_str());
  pServer = BLEDevice::createServer();
  pServer->setCallbacks(new ServerCallbacks());

  // Each characteristic needs 2 handles, and running out breaks the service
  // silently. The default is far too low; 80 covers the board with most pins.
  BLEService *pService = pServer->createService(BLEUUID(SERVICE_UUID), 80);

  for (int i = 0; i < NUM_PINS; i++) {
    pPinChars[i] = pService->createCharacteristic(
        pinCharUuid(i),
        BLECharacteristic::PROPERTY_WRITE | BLECharacteristic::PROPERTY_READ);
    pPinChars[i]->setCallbacks(new PwmPinCallback(i));
    clearPin(i);
  }

  // Battery is read-only from the client's side — the page polls
  // it periodically rather than the ESP32 pushing updates.
  pCharBattery = pService->createCharacteristic(
      BATTERY_UUID,
      BLECharacteristic::PROPERTY_READ);
  uint8_t initialBattery = readBatteryPercent();
  pCharBattery->setValue(&initialBattery, 1);

  // Config is read (page fetches current setup on connect) and write
  // (page saves new/edited setup).
  pCharConfig = pService->createCharacteristic(
      CONFIG_UUID,
      BLECharacteristic::PROPERTY_READ | BLECharacteristic::PROPERTY_WRITE);
  pCharConfig->setCallbacks(new ConfigCallback());
  pCharConfig->setValue((uint8_t *)savedChannelConfig.c_str(), savedChannelConfig.length());

  // Device name — read (page shows it as the title) and write (page
  // saves a new one). A write triggers a restart, see NameCallback.
  pCharName = pService->createCharacteristic(
      NAME_UUID,
      BLECharacteristic::PROPERTY_READ | BLECharacteristic::PROPERTY_WRITE);
  pCharName->setCallbacks(new NameCallback());
  pCharName->setValue((uint8_t *)savedDeviceName.c_str(), savedDeviceName.length());

  // Site settings (icon/background URLs) — same opaque passthrough
  // pattern as channel config, no restart needed to apply.
  pCharSite = pService->createCharacteristic(
      SITE_UUID,
      BLECharacteristic::PROPERTY_READ | BLECharacteristic::PROPERTY_WRITE);
  pCharSite->setCallbacks(new SiteCallback());
  pCharSite->setValue((uint8_t *)savedSiteSettings.c_str(), savedSiteSettings.length());

  // LED strips: read returns every strip, write changes one
  BLECharacteristic *pCharStrip = pService->createCharacteristic(
      STRIP_UUID,
      BLECharacteristic::PROPERTY_READ | BLECharacteristic::PROPERTY_WRITE);
  pCharStrip->setCallbacks(new StripCallback());
  pCharStrip->setValue((uint8_t *)strips, sizeof(strips));

  // Board: read only, the PWM and strip limits, then the GPIO of each pin characteristic
  uint8_t board[NUM_PINS + 2] = { MAX_PWM, MAX_ACTIVE_STRIPS };
  for (int i = 0; i < NUM_PINS; i++) board[i + 2] = ALLOWED_PINS[i];
  pService->createCharacteristic(BOARD_UUID, BLECharacteristic::PROPERTY_READ)->setValue(board, sizeof(board));

  pService->start();

  // Start advertising so phones can find it
  BLEAdvertising *pAdvertising = BLEDevice::getAdvertising();
  pAdvertising->addServiceUUID(SERVICE_UUID);
  pAdvertising->setScanResponse(true);
  BLEDevice::startAdvertising();
}

void loop() {
  unsigned long now = millis();

  if (now - lastRampTime >= RAMP_INTERVAL_MS) {
    lastRampTime += RAMP_INTERVAL_MS;  // not "= now": strip frames must not slow the ramp

    for (int i = 0; i < NUM_PINS; i++) {
      if (isStripPin(i)) continue;
      int target = targetDuty[i];  // snapshot — BLE task could change it mid-loop
      int step = constrain(target - currentDuty[i], -RAMP_STEP, RAMP_STEP);
      setDuty(i, currentDuty[i] + step);
    }
  }

  // Spread over the frame time, so the ramp gets a turn between strips
  if (now - lastStripTime >= STRIP_INTERVAL_MS / MAX_STRIPS) {
    lastStripTime = now;
    updateStrips();
  }

  if (now - lastBatteryReadTime >= BATTERY_READ_INTERVAL_MS) {
    lastBatteryReadTime = now;
    uint8_t batteryPercent = readBatteryPercent();
    pCharBattery->setValue(&batteryPercent, 1);
  }
}
