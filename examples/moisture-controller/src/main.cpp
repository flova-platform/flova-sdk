#define FLOVA_ENABLE_SOFTAP 1
#include <Adafruit_ST7789.h>
#include <Arduino.h>
#include <ESP8266WiFi.h>
#include <FlovaSDK.h>
#include <SPI.h>


namespace {

// Application-owned Wi-Fi for the temporary bench device.

  // Seven-pin ST7789 wiring with CS handled internally by the panel:
// TFT SCL=D5, SDA=D7, RES=D2, DC=D1, BLK=3V3. Leave D0 unconnected.
const int8_t TFT_CS = -1;
const uint8_t TFT_DC = D1;
const uint8_t TFT_RST = D2;
const uint8_t MOISTURE_PIN = A0;
const uint8_t DRY_INDICATOR_PIN = LED_BUILTIN;

const uint16_t SCREEN_WIDTH = 240;
const uint16_t SCREEN_HEIGHT = 240;
const uint8_t SENSOR_SAMPLES = 8;
const uint8_t CHART_POINTS = 24;
const int16_t CHART_LEFT = 20;
const int16_t CHART_TOP = 132;
const int16_t CHART_WIDTH = 210;
const int16_t CHART_HEIGHT = 70;
const uint32_t SENSOR_INTERVAL_MS = 250;
const uint32_t CHART_SAMPLE_INTERVAL_MS = 1000;
const uint32_t DISPLAY_INTERVAL_MS = 500;
const uint32_t REPORT_INTERVAL_MS = 10000;
const uint32_t MIN_REPORT_INTERVAL_MS = 1000;
const uint32_t MAX_REPORT_INTERVAL_MS = 60000;

Adafruit_ST7789 display(TFT_CS, TFT_DC, TFT_RST);
FlovaEsp8266 client;

// These names match the template parameters. The calibration values come from
// the current bench sensor: wet in water is about 270-280 and dry in air is
// about 608 or higher.
auto dryThreshold = FLOVA_SETTING(client, float, "dry_threshold", 35.0f);
auto dryCalibration = FLOVA_SETTING(client, int64_t, "dry_adc", 608);
auto wetCalibration = FLOVA_SETTING(client, int64_t, "wet_adc", 280);

// The template declares this exact key as double telemetry.
auto moisture = FLOVA_DATASTREAM(client, double, "MOISTURE");

struct MoistureReading {
  uint16_t raw;
  float percent;
  bool dry;
};

MoistureReading latest = {0, 0.0f, true};
uint16_t minimumRaw = 1023;
uint16_t maximumRaw = 0;
bool hasMoistureReading = false;
uint32_t lastSensorMs = 0;
uint32_t lastChartSampleMs = 0;
uint32_t lastDisplayMs = 0;
uint32_t lastReportMs = 0;
uint8_t moistureHistory[CHART_POINTS] = {};
uint8_t moistureHistoryHead = 0;
uint8_t moistureHistoryCount = 0;
bool chartDirty = true;

int32_t boundedCalibration(const flova::Setting<int64_t>& setting,
                           int32_t fallback) {
  if (!setting.valid() || !setting.hasValue()) return fallback;
  const int64_t value = setting.value();
  return static_cast<int32_t>(constrain(value, 0LL, 1023LL));
}

float boundedThreshold() {
  if (!dryThreshold.valid() || !dryThreshold.hasValue()) return 35.0f;
  return constrain(dryThreshold.value(), 0.0f, 100.0f);
}

uint32_t boundedReportInterval() {
  // The production template has no interval parameter yet. Keep reporting
  // frequent enough for a useful screen without adding another parameter.
  return constrain(REPORT_INTERVAL_MS, MIN_REPORT_INTERVAL_MS,
                   MAX_REPORT_INTERVAL_MS);
}

uint16_t readMoistureRaw() {
  uint32_t total = 0;
  for (uint8_t sample = 0; sample < SENSOR_SAMPLES; ++sample) {
    total += analogRead(MOISTURE_PIN);
    yield();
  }
  return static_cast<uint16_t>(total / SENSOR_SAMPLES);
}

float moisturePercent(uint16_t raw, int32_t dryAdc, int32_t wetAdc) {
  if (dryAdc == wetAdc) return 0.0f;
  const float percent =
      (static_cast<float>(dryAdc) - raw) * 100.0f /
      static_cast<float>(dryAdc - wetAdc);
  return constrain(percent, 0.0f, 100.0f);
}

void updateIndicator(bool dry) {
  // The onboard ESP8266 LED is active-low. This is only a dry-state indicator;
  // connect a relay through a proper driver before controlling a pump.
  digitalWrite(DRY_INDICATOR_PIN, dry ? LOW : HIGH);
}

void sampleMoisture() {
  const int32_t dryAdc = boundedCalibration(dryCalibration, 608);
  const int32_t wetAdc = boundedCalibration(wetCalibration, 280);
  latest.raw = readMoistureRaw();
  latest.percent = moisturePercent(latest.raw, dryAdc, wetAdc);
  latest.dry = latest.percent < boundedThreshold();
  if (!hasMoistureReading) {
    minimumRaw = latest.raw;
    maximumRaw = latest.raw;
    hasMoistureReading = true;
  } else {
    minimumRaw = min(minimumRaw, latest.raw);
    maximumRaw = max(maximumRaw, latest.raw);
  }
  updateIndicator(latest.dry);
}

void recordMoistureHistory() {
  moistureHistory[moistureHistoryHead] = static_cast<uint8_t>(
      constrain(latest.percent + 0.5f, 0.0f, 100.0f));
  moistureHistoryHead =
      static_cast<uint8_t>((moistureHistoryHead + 1) % CHART_POINTS);
  if (moistureHistoryCount < CHART_POINTS) ++moistureHistoryCount;
  chartDirty = true;
}

uint16_t connectionColor() {
  if (client.connected()) return ST77XX_GREEN;
  const wl_status_t status = WiFi.status();
  if (status == WL_CONNECTED || status == WL_IDLE_STATUS)
    return ST77XX_ORANGE;
  return ST77XX_RED;
}

void drawStaticDisplay() {
  display.fillScreen(ST77XX_BLACK);
}

void drawMoistureChart() {
  const uint16_t gridColor = 0x4208;
  const uint16_t areaColor = 0x0320;
  const int16_t chartBottom = CHART_TOP + CHART_HEIGHT - 1;

  display.fillRect(CHART_LEFT, CHART_TOP, CHART_WIDTH, CHART_HEIGHT,
                   ST77XX_BLACK);
  display.setTextSize(1);
  display.setTextColor(ST77XX_WHITE);
  display.setCursor(1, CHART_TOP - 1);
  display.print(F("100"));
  display.setCursor(8, chartBottom - 7);
  display.print(F("0"));

  for (uint8_t step = 0; step <= 4; ++step) {
    const int16_t y = chartBottom -
                      static_cast<int16_t>((CHART_HEIGHT - 1) * step / 4);
    display.drawFastHLine(CHART_LEFT, y, CHART_WIDTH, gridColor);
  }
  display.drawRect(CHART_LEFT, CHART_TOP, CHART_WIDTH, CHART_HEIGHT,
                   gridColor);

  if (moistureHistoryCount == 0) return;

  const uint8_t first = moistureHistoryCount == CHART_POINTS
                            ? moistureHistoryHead
                            : 0;
  int16_t previousX = CHART_LEFT;
  int16_t previousY = chartBottom;
  for (uint8_t index = 0; index < moistureHistoryCount; ++index) {
    const uint8_t historyIndex =
        static_cast<uint8_t>((first + index) % CHART_POINTS);
    const int16_t x = moistureHistoryCount == 1
                          ? CHART_LEFT + CHART_WIDTH / 2
                          : CHART_LEFT + static_cast<int16_t>(
                                            (CHART_WIDTH - 1) * index /
                                            (moistureHistoryCount - 1));
    const int16_t y = chartBottom - static_cast<int16_t>(
                                      (CHART_HEIGHT - 1) *
                                      moistureHistory[historyIndex] / 100);
    if (index > 0) {
      display.fillTriangle(previousX, previousY, x, y, x, chartBottom,
                           areaColor);
      display.fillTriangle(previousX, previousY, previousX, chartBottom, x,
                           chartBottom, areaColor);
      display.drawLine(previousX, previousY, x, y, ST77XX_GREEN);
    }
    display.fillCircle(x, y, 1, ST77XX_GREEN);
    previousX = x;
    previousY = y;
  }
}

void drawDisplay() {
  char value[40];
  display.setTextWrap(false);
  static bool rendered = false;
  static float lastPercent = -1.0f;
  static uint16_t lastMinimumRaw = 0;
  static uint16_t lastRaw = 0;
  static uint16_t lastMaximumRaw = 0;

  if (!rendered || latest.percent != lastPercent) {
    display.fillRect(20, 70, 205, 55, ST77XX_BLACK);
    display.setTextSize(5);
    display.setTextColor(ST77XX_GREEN);
    snprintf(value, sizeof(value), "%6.1f%%", latest.percent);
    display.setCursor(27, 78);
    display.print(value);
    lastPercent = latest.percent;
  }

  if (!rendered || minimumRaw != lastMinimumRaw || latest.raw != lastRaw ||
      maximumRaw != lastMaximumRaw) {
    display.fillRect(0, 212, SCREEN_WIDTH, 20, ST77XX_BLACK);
    display.setTextSize(1);
    display.setTextColor(ST77XX_WHITE);
    snprintf(value, sizeof(value), "MIN:%4u RAW:%4u MAX:%4u", minimumRaw,
             latest.raw, maximumRaw);
    display.setCursor(8, 220);
    display.print(value);
    lastMinimumRaw = minimumRaw;
    lastRaw = latest.raw;
    lastMaximumRaw = maximumRaw;
  }

  if (!rendered || chartDirty) {
    drawMoistureChart();
    chartDirty = false;
  }

  static uint16_t lastConnectionColor = 0;
  const uint16_t currentConnectionColor = connectionColor();
  if (currentConnectionColor != lastConnectionColor) {
    display.fillCircle(224, 18, 7, currentConnectionColor);
    lastConnectionColor = currentConnectionColor;
  }
  rendered = true;
  yield();
}


void serviceNetwork(uint32_t) { client.run(); }

void reportMoisture(uint32_t now) {
  if (!client.connected() || now - lastReportMs < boundedReportInterval())
    return;
  lastReportMs = now;
  FLOVA_REPORT(moisture, static_cast<double>(latest.percent),
               flova::Origin::PhysicalInput);
}

}  // namespace

void setup() {
  Serial.begin(115200);
  delay(100);
  Serial.printf("[boot] reset=%s\n", ESP.getResetReason().c_str());

  pinMode(DRY_INDICATOR_PIN, OUTPUT);
  updateIndicator(false);

  if (!client.begin()) {
    Serial.println(F("[flova] startup failed"));
  }

  // Start networking before the panel workload so the ESP8266 handles the
  // Wi-Fi association surge before the display and its backlight are active.
  SPI.begin();
  display.setSPISpeed(8000000);
  display.init(SCREEN_WIDTH, SCREEN_HEIGHT, SPI_MODE3);
  display.setRotation(2);
  display.invertDisplay(true);
  drawStaticDisplay();
  sampleMoisture();
  recordMoistureHistory();
  lastChartSampleMs = millis();
  drawDisplay();
  Serial.println(F("[display] initialized"));
}

void loop() {
  const uint32_t now = millis();
  // Keep local sensing and rendering ahead of transport work. MQTT/TLS retries
  // may block briefly, but the panel always has a current local reading.
  if (now - lastSensorMs >= SENSOR_INTERVAL_MS) {
    lastSensorMs = now;
    sampleMoisture();
  }

  if (now - lastChartSampleMs >= CHART_SAMPLE_INTERVAL_MS) {
    lastChartSampleMs = now;
    recordMoistureHistory();
  }

  if (now - lastDisplayMs >= DISPLAY_INTERVAL_MS) {
    lastDisplayMs = now;
    drawDisplay();
  }

  // Keep network maintenance after local work. Failed reconnects are sparse
  // and bounded; connected MQTT service remains a short per-loop poll.
  serviceNetwork(now);
  reportMoisture(now);
  yield();
  delay(10);
}
