// The browser reads cached NETPIE REST responses, never local ESP-NOW readings.
#include "app.h"
#include <WebServer.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>
#include <ArduinoJson.h>
#include <Preferences.h>
#include <Update.h>
#include <time.h>
#include <esp_heap_caps.h>
#include "web_page.h"
#include "web_metrics.h"
#include "gas_fan_model.h"
#if __has_include("secrets.h")
#include "secrets.h"
#else
#include "secrets.example.h"
#endif

void alertsStatus(JsonDocument &d); // cloud.cpp: recent alerts + Discord state

static WebServer server(80);
static String shadowCache;
static bool readOk = false;
static uint32_t readAtMs = 0;
static int httpStatus = 0;
static double mq135R0Factor = 0;
static uint16_t mq135R0Raw = 0;
static bool mq135R0Ready = false;
static bool mq135R0Loaded = false;
static bool gasFanOutputOn = false;
static uint32_t gasFanLastSwitchMs = 0;
static uint8_t gasFanCandidateCount = 0;
static bool gasFanCandidateOn = false;
// Fan commands from the web page. AUTO = trained model decides; ON/OFF = manual.
// The emergency stop is latched and kept in flash so a reboot cannot release it.
enum class FanMode : uint8_t { AUTO, ON, OFF };
static FanMode fanMode = FanMode::AUTO;
static bool webEstop = false;
static bool controlStateLoaded = false;
static volatile uint16_t lightRaw = 0; // LDR A0, written by the loop task only
static volatile bool lightSampled = false;

static uint8_t lightPercent(uint16_t raw) {
  const uint32_t pct = (uint32_t)raw * 100 / 4095;
  return (uint8_t)(LIGHT_INVERT ? 100 - pct : pct);
}

bool webLightPct(uint8_t &pct) {
  if (!lightSampled) return false;
  pct = lightPercent(lightRaw);
  return true;
}

static const char *fanModeName(FanMode mode) {
  return mode == FanMode::ON ? "on" : mode == FanMode::OFF ? "off" : "auto";
}

static void loadControlState() {
  if (controlStateLoaded) return;
  Preferences prefs;
  bool estop = false;
  if (prefs.begin("fanctl", true)) {
    estop = prefs.getBool("estop", false);
    prefs.end();
  }
  Lock l;
  webEstop = estop;
  controlStateLoaded = true;
}

static void saveEstop(bool estop) {
  Preferences prefs;
  if (prefs.begin("fanctl", false)) {
    prefs.putBool("estop", estop);
    prefs.end();
  }
}

// Call with gMutex held: the relay and gasFanOutputOn always change together.
static void driveFanLocked(bool on, uint32_t nowMs) {
  if (on == gasFanOutputOn) return;
  fanSet(on ? 100 : 0);
  gasFanOutputOn = on;
  gasFanLastSwitchMs = nowMs;
}

static bool hardwareEstop() {
#if GATEWAY_HW_ESTOP
  return digitalRead(PIN_BTN_ESTOP) == LOW;
#else
  return false;
#endif
}

static float lastFanProbability = NAN; // last model output; NAN when bypassed or inputs stale

// One-paragraph fan state for the Discord readings channel (cloud task).
void webFanSummary(char *buf, size_t n) {
  bool on, estop;
  FanMode mode;
  float p;
  {
    Lock l;
    on = gasFanOutputOn;
    estop = webEstop || hardwareEstop();
    mode = fanMode;
    p = lastFanProbability;
  }
  int used = snprintf(buf, n, "Fan       %s (%s%s)\n", on ? "ON" : "OFF", fanModeName(mode),
                      estop ? ", E-STOP" : "");
  if (used < 0 || (size_t)used >= n) return;
  if (isfinite(p)) snprintf(buf + used, n - used, "AI p(on)  %.2f (open at %.2f)\n", p, GAS_FAN_THRESHOLD);
  else snprintf(buf + used, n - used, "AI p(on)  -\n");
}
static constexpr double MQ135_SENSOR_SUPPLY_V = 5.0;
static constexpr double MQ135_ADC_VREF = 3.3;
static constexpr double MQ135_ADC_DIVIDER_GAIN = 1.5; // 10k/20k divider documented on Node
// Robust median of the 260 baseline ADC samples provided for this device.
static constexpr uint16_t MQ135_BASELINE_RAW = 436;
static void loadMQ135Calibration();

static double mq135ResistanceFactor(uint16_t raw) {
  const double vOut = (double)raw * MQ135_ADC_VREF / 4095.0 * MQ135_ADC_DIVIDER_GAIN;
  return vOut > 0 && vOut < MQ135_SENSOR_SUPPLY_V
      ? MQ135_SENSOR_SUPPLY_V / vOut - 1.0 : 0;
}

static float predictGasFan(float temperature, float humidity, float gasRsR0) {
  const float values[3] = {temperature, humidity, gasRsR0};
  float logit = GAS_FAN_WEIGHTS[0];
  for (int i = 0; i < 3; ++i)
    logit += GAS_FAN_WEIGHTS[i + 1] * ((values[i] - GAS_FAN_MEAN[i]) / GAS_FAN_STD[i]);
  logit = constrain(logit, -30.0f, 30.0f);
  return 1.0f / (1.0f + expf(-logit));
}

// Robustness fallback: when the NETPIE shadow cannot be read (internet down),
// use the node's latest ESP-NOW packet held in RAM so the AI keeps controlling the fan.
static bool readLocalGasFanInputs(float &temperature, float &humidity, float &gasRsR0) {
  uint16_t raw;
  double r0Factor;
  {
    Lock l;
    if (!mq135R0Ready) return false;
    r0Factor = mq135R0Factor;
    const NodeState *mq = mq135Node();
    if (!mq || millis() - mq->lastSeenMs > 45000) return false;
    const SensorPacket &p = mq->last;
    const uint8_t need = SF_SHT | SF_SMOKE;
    if ((p.sensor_flags & need) != need ||
        (p.sensor_flags & (SF_GAS_SIMULATED | SF_DHT_SIMULATED | SF_SIMULATED))) return false;
    temperature = p.temp_c;
    humidity = p.rh;
    raw = p.smoke_raw;
  }
  if (raw < 20 || raw > 4000 || !isfinite(temperature) || !isfinite(humidity)) return false;
  const double vOut = (double)raw * MQ135_ADC_VREF / 4095.0 * MQ135_ADC_DIVIDER_GAIN;
  if (vOut <= 0 || vOut >= MQ135_SENSOR_SUPPLY_V || !isfinite(r0Factor) || r0Factor <= 0) return false;
  gasRsR0 = (MQ135_SENSOR_SUPPLY_V / vOut - 1.0) / r0Factor;
  return isfinite(gasRsR0) && gasRsR0 >= 0;
}

static bool readGasFanInputs(float &temperature, float &humidity, float &gasRsR0) {
  loadMQ135Calibration();
  String cached;
  bool freshShadow, r0Ready;
  double r0Factor;
  {
    Lock l;
    cached = shadowCache;
    freshShadow = readOk && millis() - readAtMs < 15000;
    r0Ready = mq135R0Ready;
    r0Factor = mq135R0Factor;
  }
  if (!freshShadow || !r0Ready || cached.isEmpty()) return false;
  JsonDocument shadow;
  if (deserializeJson(shadow, cached)) return false;
  const time_t now = time(nullptr);
  const uint32_t ts = shadow["ts"] | 0U;
  const uint32_t nodeAge = shadow["mq135_age_s"] | UINT32_MAX;
  const uint32_t sampleTs = shadow["mq135_ts"] | ts;
  const uint16_t raw = shadow["mq135_raw"] | 0U;
  if (now < 1600000000 || ts < 1600000000U || now < ts || now - ts > 15 ||
      sampleTs < 1600000000U || now < sampleTs || now - sampleTs > 45 || nodeAge > 45 ||
      (shadow["mq135_online"] | 0) != 1 || !(shadow["mq135_warmed_up"] | false) ||
      raw < 20 || raw > 4000) return false;
  JsonVariantConst temp = shadow["mq135_temp"];
  JsonVariantConst rh = shadow["mq135_rh"];
  if (!temp.is<double>() || !rh.is<double>()) return false;
  temperature = temp.as<float>();
  humidity = rh.as<float>();
  const double vOut = (double)raw * MQ135_ADC_VREF / 4095.0 * MQ135_ADC_DIVIDER_GAIN;
  if (!isfinite(temperature) || !isfinite(humidity) || vOut <= 0 ||
      vOut >= MQ135_SENSOR_SUPPLY_V || !isfinite(r0Factor) || r0Factor <= 0) return false;
  gasRsR0 = (MQ135_SENSOR_SUPPLY_V / vOut - 1.0) / r0Factor;
  return isfinite(gasRsR0) && gasRsR0 >= 0;
}

static void updateGasFanOutput() {
  static uint32_t lastEvaluationMs = 0;
  const uint32_t nowMs = millis();
  if (nowMs - lastEvaluationMs < 2000) return;
  lastEvaluationMs = nowMs;
  const bool hwStop = hardwareEstop();
  {
    Lock l;
    if (hwStop || webEstop || fanMode != FanMode::AUTO) {
      // Manual mode or emergency stop: the model is bypassed.
      driveFanLocked(!hwStop && !webEstop && fanMode == FanMode::ON, nowMs);
      gasFanCandidateCount = 0;
      lastFanProbability = NAN; // model bypassed
      return;
    }
  }
  float temperature, humidity, gasRsR0;
  bool inputsOk = readGasFanInputs(temperature, humidity, gasRsR0);
  static bool usingLocal = false;
  if (!inputsOk) {
    inputsOk = readLocalGasFanInputs(temperature, humidity, gasRsR0);
    if (inputsOk != usingLocal)
      Serial.printf("[gas-fan] input source: %s\n", inputsOk ? "local ESP-NOW (cloud unavailable)" : "none");
    usingLocal = inputsOk;
  } else if (usingLocal) {
    usingLocal = false;
    Serial.println("[gas-fan] input source: NETPIE shadow");
  }
  if (!inputsOk) {
    Lock l;
    if (fanMode == FanMode::AUTO) driveFanLocked(false, nowMs); // fail-safe off on stale inputs
    gasFanCandidateCount = 0;
    lastFanProbability = NAN;
    return;
  }
  const float probability = predictGasFan(temperature, humidity, gasRsR0);
  { Lock l; lastFanProbability = probability; }
  const bool shouldOpen = probability >= GAS_FAN_THRESHOLD;
  if (shouldOpen == gasFanOutputOn) {
    gasFanCandidateCount = 0;
    return;
  }
  if (shouldOpen != gasFanCandidateOn) {
    gasFanCandidateOn = shouldOpen;
    gasFanCandidateCount = 1;
    return;
  }
  if (gasFanCandidateCount < 3) ++gasFanCandidateCount;
  if (gasFanCandidateCount >= 3 && nowMs - gasFanLastSwitchMs >= 30000) {
    Lock l;
    // A web command may have arrived while the model was running.
    if (fanMode != FanMode::AUTO || webEstop) return;
    driveFanLocked(shouldOpen, nowMs);
    gasFanCandidateCount = 0;
    if (shouldOpen) raiseAlert("gas", "AI turned the fan ON (p=%.2f, %.1f C, Rs/R0 %.2f)",
                               probability, temperature, gasRsR0);
    Serial.printf("[gas-fan] %s p=%.3f temp=%.2f rh=%.1f rs/r0=%.3f\n",
                  shouldOpen ? "ON" : "OFF", probability, temperature, humidity, gasRsR0);
  }
}

static void loadMQ135Calibration() {
  if (mq135R0Loaded) return;
  Preferences prefs;
  double factor = 0;
  uint16_t raw = 0;
  if (prefs.begin("mq135", true)) {
    factor = prefs.getDouble("r0_f_v2", 0);
    raw = prefs.getUShort("r0_a_v2", 0);
    prefs.end();
  }
  if (!isfinite(factor) || factor <= 0 || raw == 0) {
    raw = MQ135_BASELINE_RAW;
    factor = mq135ResistanceFactor(raw);
    Preferences initPrefs;
    if (factor > 0 && initPrefs.begin("mq135", false)) {
      initPrefs.putDouble("r0_f_v2", factor);
      initPrefs.putUShort("r0_a_v2", raw);
      initPrefs.end();
    }
  }
  Lock l;
  mq135R0Factor = factor;
  mq135R0Raw = raw;
  mq135R0Ready = isfinite(factor) && factor > 0 && raw > 0;
  mq135R0Loaded = true;
}

static void calibrateMQ135Response() {
  String cached;
  bool freshShadow;
  {
    Lock l;
    cached = shadowCache;
    freshShadow = readOk && millis() - readAtMs < 15000;
  }
  JsonDocument shadow;
  if (!freshShadow || cached.isEmpty() || deserializeJson(shadow, cached)) {
    server.send(503, "application/json", "{\"error\":\"NETPIE Shadow ยังไม่พร้อม\"}");
    return;
  }
  time_t now = time(nullptr);
  uint32_t shadowTs = shadow["ts"] | 0U;
  uint32_t nodeAge = shadow["mq135_age_s"] | UINT32_MAX;
  uint16_t raw = shadow["mq135_raw"] | 0U;
  if (now < 1600000000 || shadowTs < 1600000000U || now - shadowTs > 15 ||
      (shadow["mq135_online"] | 0) != 1 || !(shadow["mq135_warmed_up"] | false) ||
      nodeAge > 10 || raw < 20 || raw > 4000) {
    server.send(409, "application/json",
      "{\"error\":\"ต้องต่อ Node รอเซนเซอร์อุ่น วางในอากาศสะอาด และมีค่า ADC สดก่อนตั้ง R0\"}");
    return;
  }
  const double factor = mq135ResistanceFactor(raw);
  if (!isfinite(factor) || factor <= 0) {
    server.send(422, "application/json", "{\"error\":\"ค่าแรงดันเซนเซอร์ใช้ตั้ง R0 ไม่ได้\"}");
    return;
  }
  Preferences prefs;
  if (!prefs.begin("mq135", false)) {
    server.send(500, "application/json", "{\"error\":\"บันทึกค่า R0 ไม่สำเร็จ\"}");
    return;
  }
  size_t wroteFactor = prefs.putDouble("r0_f_v2", factor);
  size_t wroteRaw = prefs.putUShort("r0_a_v2", raw);
  prefs.end();
  if (!wroteFactor || !wroteRaw) {
    server.send(500, "application/json", "{\"error\":\"บันทึกค่า R0 ไม่สำเร็จ\"}");
    return;
  }
  {
    Lock l;
    mq135R0Factor = factor;
    mq135R0Raw = raw;
    mq135R0Ready = true;
  }
  JsonDocument result;
  result["ok"] = true;
  result["r0_adc"] = raw;
  result["response_at_calibration_rs_r0"] = 1.0;
  String body;
  serializeJson(result, body);
  server.send(200, "application/json; charset=utf-8", body);
}

static volatile uint32_t lastCloudLatencyMs = 0;
uint32_t webCloudLatencyMs() { return lastCloudLatencyMs; }
static volatile uint32_t lastE2eLatencyMs = 0;
uint32_t webE2eLatencyMs() { return lastE2eLatencyMs; }

// Dashboard reads are optional: when the heap is too fragmented for a TLS
// handshake, skip the round instead of opening a session that will fail.
static bool tlsHeapOk(const char *what) {
  size_t block = heap_caps_get_largest_free_block(MALLOC_CAP_8BIT);
  if (block >= WEB_TLS_MIN_BLOCK) return true;
  static uint32_t lastLog = 0;
  if (millis() - lastLog > 30000) {
    lastLog = millis();
    Serial.printf("[web] skip %s: largest free block %u < %u\n", what, (unsigned)block, (unsigned)WEB_TLS_MIN_BLOCK);
  }
  return false;
}

// Called only by webDataTask: blocking HTTPS never stalls the HTTP server loop.
void webCloudRefresh() {
  static uint32_t lastTry = 0;
  uint32_t now = millis();
  if (now - lastTry < WEB_SHADOW_POLL_MS) return;
  lastTry = now;
  if (WiFi.status() == WL_CONNECTED && !tlsHeapOk("shadow read")) return; // keep the last good shadow
  int status = 0;
  bool ok = false;
  String body;
  if (WiFi.status() == WL_CONNECTED) {
    TlsLock tls; // one HTTPS session at a time (see app.h)
    WiFiClientSecure client;
    client.setInsecure(); // same encrypted-only TLS policy as the existing cloud client
    client.setHandshakeTimeout(5);
    HTTPClient http;
    http.useHTTP10(true); // JSON parser reads the body without chunked framing
    http.setConnectTimeout(3000);
    http.setTimeout(3000);
    if (http.begin(client, "https://api.netpie.io/v2/device/shadow/data")) {
      http.addHeader("Authorization", String("Device ") + NETPIE_CLIENT_ID + ":" + NETPIE_TOKEN);
      status = http.GET();
      if (status == 200) {
        int size = http.getSize();
        if (size <= 16384) {
          JsonDocument doc;
          // Parse directly from the response stream: avoid copying an unbounded body.
          if (!deserializeJson(doc, http.getStream()) && doc["data"].is<JsonObject>()) {
            serializeJson(doc["data"], body);
            ok = true;
            // Cloud latency: publish (MQTT/TLS) -> NETPIE shadow -> REST read back,
            // measured on one clock. Logged once per new snapshot; includes up to
            // WEB_SHADOW_POLL_MS of polling delay.
            // End-to-end latency (test plan IV): node sample -> ESP-NOW -> gateway ->
            // MQTT/TLS -> NETPIE shadow -> the dashboard's read of that shadow.
            // rx_ms is the gateway millis() when the packet arrived, so both ends
            // use one clock; the ESP-NOW leg is added as ESPNOW_ONEWAY_MS.
            // Counted once per new node packet (seq), so buffered replays are ignored.
            static uint32_t lastE2eSeq = 0;
            const uint32_t rxMs = doc["data"]["rx_ms"] | 0U;
            const uint32_t seq = doc["data"]["mq135_seq"] | 0U;
            if (rxMs && seq && seq != lastE2eSeq && rxMs <= millis() && millis() - rxMs < 60000) {
              lastE2eSeq = seq;
              lastE2eLatencyMs = millis() - rxMs + ESPNOW_ONEWAY_MS;
              Serial.printf("[metrics] e2e_latency_ms=%lu\n", (unsigned long)lastE2eLatencyMs);
            }
            static uint32_t lastPubMs = 0; // guarded by webDataTask (single caller)
            const uint32_t pubMs = doc["data"]["pub_ms"] | 0U;
            const uint32_t nowMs = millis();
            if (pubMs && pubMs != lastPubMs && pubMs <= nowMs && nowMs - pubMs < 60000) {
              lastPubMs = pubMs;
              lastCloudLatencyMs = nowMs - pubMs;
              Serial.printf("[metrics] cloud_latency_ms=%lu\n", (unsigned long)(nowMs - pubMs));
            }
          }
        }
      }
      http.end();
    }
  }
  {
    Lock l;
    readOk = ok;
    httpStatus = status;
    if (ok) { shadowCache = body; readAtMs = millis(); }
  }
  Serial.printf("[web] NETPIE shadow %s HTTP=%d\n", ok ? "read OK" : "unavailable", status);
}

struct HistoryCache {
  String body;
  uint32_t storedAt = 0;
  bool ok = false;
  uint64_t startMs = 0, endMs = 0;
};
static const float historyHours[] = {5.0f / 60.0f, 0.25f, 1, 72, 168, 360, 720};
static const char *historyRangeValues[] = {"0.08333333333333333", "0.25", "1", "72", "168", "360", "720"};
static constexpr size_t HISTORY_RANGE_COUNT = sizeof(historyHours) / sizeof(historyHours[0]);
static constexpr size_t HISTORY_CACHE_COUNT = WEB_METRIC_COUNT * HISTORY_RANGE_COUNT;
static HistoryCache historyCache[HISTORY_CACHE_COUNT];
static uint64_t historyPending = 0;
static_assert(HISTORY_CACHE_COUNT <= 64, "history pending mask capacity");
struct LatestFeedValue { double value = 0; uint64_t timestampMs = 0; bool valid = false; };
static LatestFeedValue latestFeedValues[WEB_METRIC_COUNT];

// Runs in webDataTask, serially with shadow reads, never in HTTP handlers.
void webHistoryRefresh() {
  int slot = -1;
  uint64_t startMs = 0, endMs = 0;
  {
    Lock l;
    static size_t nextSlot = 0;
    for (size_t offset = 0; offset < HISTORY_CACHE_COUNT; ++offset) {
      size_t i = (nextSlot + offset) % HISTORY_CACHE_COUNT;
      if (historyPending & (1ULL << i)) {
        slot = i;
        startMs = historyCache[i].startMs;
        endMs = historyCache[i].endMs;
        nextSlot = (i + 1) % HISTORY_CACHE_COUNT;
        break;
      }
    }
  }
  if (slot < 0) return;
  if (WiFi.status() == WL_CONNECTED && !tlsHeapOk("feed query")) return; // slot stays pending
  int range = slot % HISTORY_RANGE_COUNT;
  const WebMetric &spec = WEB_METRICS[slot / HISTORY_RANGE_COUNT];
  JsonDocument result;
  result["metric"] = spec.id;
  result["field"] = spec.field;
  result["source"] = "netpie-feed";
  result["hours"] = historyHours[range];
  result["aggregation"] = "raw";
  result["start_ms"] = startMs;
  result["end_ms"] = endMs;
  result["next_after"] = nullptr;
  result["state"] = "error";
  JsonArray points = result["points"].to<JsonArray>();
  LatestFeedValue newest;
  int status = 0;
  bool ok = false;
  if (WiFi.status() == WL_CONNECTED) {
    JsonDocument query;
    query["start_absolute"] = startMs;
    query["end_absolute"] = endMs;
    JsonObject metric = query["metrics"].add<JsonObject>();
    metric["name"] = NETPIE_CLIENT_ID;
    metric["tags"]["attr"].add(spec.field);
    JsonObject group = metric["group_by"].add<JsonObject>();
    group["name"] = "tag";
    group["tags"].add("attr");
    metric["limit"] = 300; // raw samples, paginated to bound ESP32 memory
    metric["order"] = "asc";
    String request;
    serializeJson(query, request);
    TlsLock tls; // one HTTPS session at a time (see app.h)
    WiFiClientSecure client;
    client.setInsecure();
    client.setHandshakeTimeout(5);
    HTTPClient http;
    http.useHTTP10(true);
    http.setConnectTimeout(3000);
    http.setTimeout(3000);
    if (http.begin(client, "https://ds.netpie.io/feed/api/v1/datapoints/query")) {
      http.addHeader("Authorization", String("Device ") + NETPIE_CLIENT_ID + ":" + NETPIE_TOKEN);
      http.addHeader("Content-Type", "application/json");
      status = http.POST(request);
      if (status == 200) {
        JsonDocument feed, filter;
        filter["queries"][0]["results"][0]["values"] = true;
        if (!deserializeJson(feed, http.getStream(), DeserializationOption::Filter(filter)) &&
            feed["queries"][0]["results"].is<JsonArray>()) {
          JsonArrayConst values = feed["queries"][0]["results"][0]["values"];
          uint64_t lastTimestamp = 0;
          for (JsonArrayConst pair : values) {
            if (points.size() >= 300) break;
            if (pair.size() != 2 || !pair[0].is<double>() || !pair[1].is<double>()) continue;
            double timestamp = pair[0].as<double>(), value = pair[1].as<double>();
            if (isfinite(timestamp) && timestamp >= startMs && timestamp <= endMs) lastTimestamp = (uint64_t)timestamp;
            if (!isfinite(timestamp) || !isfinite(value) || value < spec.min || value > spec.max) continue;
            JsonArray point = points.add<JsonArray>();
            point.add(timestamp);
            point.add(value);
            if (!newest.valid || (uint64_t)timestamp > newest.timestampMs) {
              newest.value = value;
              newest.timestampMs = (uint64_t)timestamp;
              newest.valid = true;
            }
          }
          if (values.size() >= 300 && lastTimestamp >= startMs && lastTimestamp < endMs) result["next_after"] = lastTimestamp + 1;
          result["state"] = "ready";
          ok = true;
        }
      }
      http.end();
    }
  }
  result["http"] = status;
  String body;
  serializeJson(result, body);
  {
    Lock l;
    if (historyCache[slot].startMs != startMs || historyCache[slot].endMs != endMs) return;
    historyPending &= ~(1ULL << slot);
    historyCache[slot].body = body;
    historyCache[slot].storedAt = millis();
    historyCache[slot].ok = ok;
    size_t metricIndex = (size_t)(slot / HISTORY_RANGE_COUNT);
    if (ok && newest.valid && (!latestFeedValues[metricIndex].valid ||
        newest.timestampMs >= latestFeedValues[metricIndex].timestampMs))
      latestFeedValues[metricIndex] = newest;
    // Bound total history strings as more sensor/range combinations are selected.
    for (;;) {
      size_t bytes = 0;
      int oldest = -1;
      for (size_t i = 0; i < HISTORY_CACHE_COUNT; ++i) {
        bytes += historyCache[i].body.length();
        if ((int)i != slot && !historyCache[i].body.isEmpty() &&
            (oldest < 0 || millis() - historyCache[i].storedAt > millis() - historyCache[oldest].storedAt)) oldest = i;
      }
      if (bytes <= 12000 || oldest < 0) break;
      historyCache[oldest].body = "";
    }
  }
  Serial.printf("[web] NETPIE Feed %s %s h HTTP=%d points=%u\n", spec.id, historyRangeValues[range], status, (unsigned)points.size());
}

void webDataTask(void *) {
  loadControlState(); // restore a latched E-stop before the fan is ever evaluated
  for (;;) {
    taskHeartbeat(HB_WEBDATA);
    webCloudRefresh();
#if GATEWAY_GAS_FAN_CONTROL
    updateGasFanOutput();
#endif
    webHistoryRefresh();
    vTaskDelay(pdMS_TO_TICKS(50));
  }
}

// ---- RAM history: last WEB_RAM_HISTORY_SLOTS snapshots (5 s apart) ----
// Short dashboard ranges are served from here, so they need no TLS session.
struct RamSample { uint32_t epochS; float v[WEB_METRIC_COUNT]; };
static RamSample ramHistory[WEB_RAM_HISTORY_SLOTS];
static size_t ramHead = 0, ramCount = 0;
static portMUX_TYPE ramMux = portMUX_INITIALIZER_UNLOCKED;

void webRecordSample(uint32_t epochS, const float *values) {
  if (epochS < 1600000000U) return; // no NTP time yet
  portENTER_CRITICAL(&ramMux);
  RamSample &r = ramHistory[(ramHead + ramCount) % WEB_RAM_HISTORY_SLOTS];
  r.epochS = epochS;
  for (size_t i = 0; i < WEB_METRIC_COUNT; ++i) r.v[i] = values[i];
  if (ramCount < WEB_RAM_HISTORY_SLOTS) ramCount++;
  else ramHead = (ramHead + 1) % WEB_RAM_HISTORY_SLOTS;
  portEXIT_CRITICAL(&ramMux);
}

// Newest finite RAM value of one metric; false when none.
static bool ramLatest(size_t metricIndex, double &value, uint32_t &epochS) {
  bool found = false;
  portENTER_CRITICAL(&ramMux);
  for (size_t k = ramCount; k-- > 0;) {
    const RamSample &r = ramHistory[(ramHead + k) % WEB_RAM_HISTORY_SLOTS];
    if (isfinite(r.v[metricIndex])) { value = r.v[metricIndex]; epochS = r.epochS; found = true; break; }
  }
  portEXIT_CRITICAL(&ramMux);
  return found;
}

static void sendRamHistory(int metricIndex, int range, uint64_t startMs, uint64_t endMs) {
  static uint32_t ts[WEB_RAM_HISTORY_SLOTS]; // static: keeps ~1.4 KB off the loop task stack
  static float vals[WEB_RAM_HISTORY_SLOTS];
  size_t n = 0;
  const WebMetric &spec = WEB_METRICS[metricIndex];
  portENTER_CRITICAL(&ramMux);
  for (size_t k = 0; k < ramCount; ++k) {
    const RamSample &r = ramHistory[(ramHead + k) % WEB_RAM_HISTORY_SLOTS];
    uint64_t t = (uint64_t)r.epochS * 1000ULL;
    float v = r.v[metricIndex];
    if (t < startMs || t > endMs || !isfinite(v) || v < spec.min || v > spec.max) continue;
    ts[n] = r.epochS;
    vals[n] = v;
    n++;
  }
  portEXIT_CRITICAL(&ramMux);
  JsonDocument result;
  result["metric"] = spec.id;
  result["field"] = spec.field;
  result["source"] = "gateway-ram";
  result["hours"] = historyHours[range];
  result["aggregation"] = "raw";
  result["start_ms"] = startMs;
  result["end_ms"] = endMs;
  result["next_after"] = nullptr;
  result["state"] = "ready";
  result["http"] = 200;
  JsonArray points = result["points"].to<JsonArray>();
  for (size_t k = 0; k < n; ++k) {
    JsonArray point = points.add<JsonArray>();
    point.add((uint64_t)ts[k] * 1000ULL);
    point.add(vals[k]);
  }
  String body;
  serializeJson(result, body);
  server.sendHeader("Cache-Control", "no-store");
  server.send(200, "application/json; charset=utf-8", body);
}

static void historyResponse() {
  if (time(nullptr) < 1600000000) {
    server.sendHeader("Cache-Control", "no-store");
    server.send(202, "application/json", "{\"state\":\"loading\"}");
    return; // wait for NTP before querying absolute history timestamps
  }
  String hours = server.arg("hours");
  int range = -1;
  for (size_t i = 0; i < HISTORY_RANGE_COUNT; ++i)
    if (hours == historyRangeValues[i]) range = i;
  if (range < 0) {
    server.send(400, "application/json", "{\"error\":\"hours must be 0.08333333333333333, 0.25, 1, 72, 168, 360 or 720\"}");
    return;
  }
  String metricId = server.hasArg("metric") ? server.arg("metric") : "mq135";
  int metricIndex = -1;
  for (size_t i = 0; i < WEB_METRIC_COUNT; ++i)
    if (metricId == WEB_METRICS[i].id) metricIndex = i;
  if (metricIndex < 0) {
    server.send(400, "application/json", "{\"error\":\"unknown metric\"}");
    return;
  }
  int slot = metricIndex * HISTORY_RANGE_COUNT + range;
  uint64_t nowMs = (uint64_t)time(nullptr) * 1000;
  uint64_t rangeMs = (uint64_t)(historyHours[range] * 3600000.0f);
  uint64_t startMs = 0, endMs = 0;
  auto parseTime = [](const String &text, uint64_t &value) {
    if (text.length() < 10 || text.length() > 16) return false;
    value = 0;
    for (size_t i = 0; i < text.length(); ++i) {
      if (text[i] < '0' || text[i] > '9') return false;
      value = value * 10 + text[i] - '0';
    }
    return true;
  };
  bool absolute = server.hasArg("after") || server.hasArg("until");
  if (absolute && (!parseTime(server.arg("after"), startMs) || !parseTime(server.arg("until"), endMs) ||
                   startMs >= endMs || endMs - startMs > rangeMs + 1000 || endMs > nowMs + 300000)) {
    server.send(400, "application/json", "{\"error\":\"invalid time window\"}");
    return;
  }
  if (range <= 1) { // 5 min and 15 min: answer from RAM, no TLS session
    if (!absolute) { endMs = nowMs; startMs = endMs - rangeMs; }
    sendRamHistory(metricIndex, range, startMs, endMs);
    return;
  }
  String body;
  {
    Lock l;
    HistoryCache &cache = historyCache[slot];
    uint32_t ttl = cache.ok ? 60000 : 15000;
    if (!absolute) {
      if (cache.endMs && ((!cache.body.isEmpty() && millis() - cache.storedAt < ttl) || (historyPending & (1ULL << slot)))) {
        startMs = cache.startMs; endMs = cache.endMs;
      } else { endMs = nowMs; startMs = endMs - rangeMs; }
    }
    bool matches = cache.startMs == startMs && cache.endMs == endMs;
    if (matches && !cache.body.isEmpty() && millis() - cache.storedAt < ttl) {
      body = cache.body;
      // The page never asks for the same after/until window twice: free the copy now
      // instead of holding up to 24 KB of heap that TLS and Wi-Fi need.
      if (absolute) cache.body = String();
    }
    else {
      cache.startMs = startMs; cache.endMs = endMs; cache.body = "";
      historyPending |= 1ULL << slot;
    }
  }
  server.sendHeader("Cache-Control", "no-store");
  if (body.isEmpty()) server.send(202, "application/json", "{\"state\":\"loading\"}");
  else server.send(200, "application/json; charset=utf-8", body);
}

static void sendControlState(int code) {
  JsonDocument d;
  {
    Lock l;
    d["ok"] = code == 200;
    d["fan_mode"] = fanModeName(fanMode);
    d["fan_on"] = gasFanOutputOn;
    d["estop"] = webEstop || hardwareEstop();
  }
  if (code != 200) d["error"] = "ปลดหยุดฉุกเฉินก่อนสั่งเปิดพัดลม";
  String body;
  serializeJson(d, body);
  server.sendHeader("Cache-Control", "no-store");
  server.send(code, "application/json; charset=utf-8", body);
}

// POST /api/fan  mode=auto|on|off
static void fanCommandResponse() {
  const String mode = server.arg("mode");
  FanMode next;
  if (mode == "auto") next = FanMode::AUTO;
  else if (mode == "on") next = FanMode::ON;
  else if (mode == "off") next = FanMode::OFF;
  else {
    server.send(400, "application/json", "{\"error\":\"mode must be auto, on or off\"}");
    return;
  }
  loadControlState();
  const bool hwStop = hardwareEstop();
  bool refused = false;
  {
    Lock l;
    refused = (webEstop || hwStop) && next == FanMode::ON;
    if (!refused) {
      fanMode = next;
      // Manual commands act at once; AUTO keeps the output until the model decides.
      if (next != FanMode::AUTO) driveFanLocked(next == FanMode::ON && !webEstop && !hwStop, millis());
      gasFanCandidateCount = 0;
    }
  }
  Serial.printf("[web] fan command %s%s\n", mode.c_str(), refused ? " refused (E-stop)" : "");
  sendControlState(refused ? 409 : 200);
}

// POST /api/estop  action=stop|reset
static void estopCommandResponse() {
  const String action = server.arg("action");
  if (action != "stop" && action != "reset") {
    server.send(400, "application/json", "{\"error\":\"action must be stop or reset\"}");
    return;
  }
  loadControlState();
  const bool stop = action == "stop";
  {
    Lock l;
    webEstop = stop;
    if (stop) driveFanLocked(false, millis());
    else fanMode = FanMode::AUTO; // never resume a manual ON after a stop
    gasFanCandidateCount = 0;
  }
  saveEstop(stop);
  Serial.printf("[web] emergency stop %s\n", stop ? "PRESSED: fan off" : "released: back to AI auto");
  raiseAlert(stop ? "estop" : "estop_reset", stop ? "EMERGENCY STOP pressed on web: fan off" : "Emergency stop released on web");
  sendControlState(200);
}

static void sampleLight() {
  static uint32_t lastMs = 0;
  if (lightSampled && millis() - lastMs < 1000) return;
  lastMs = millis();
  uint32_t sum = 0;
  for (int i = 0; i < 8; ++i) sum += analogRead(PIN_LIGHT_AO);
  lightRaw = sum / 8;
  lightSampled = true;
  static uint32_t lastLogMs = 0;
  if (millis() - lastLogMs >= 10000) { // serial proof that the LDR is wired
    lastLogMs = millis();
    Serial.printf("[light] raw=%u bright=%u%%\n", (unsigned)lightRaw, (unsigned)lightPercent(lightRaw));
  }
}

static void statusResponse() {
  String cached;
  bool netpieOk, cloudOk;
  int status;
  bool r0Ready;
  bool fanOutputOn, estopOn;
  FanMode modeNow;
  double r0Factor;
  uint16_t r0Raw;
  uint32_t fetchedAt, published, failed, buffered;
  LatestFeedValue latestValues[WEB_METRIC_COUNT] = {};
  {
    Lock l;
    cached = shadowCache;
    netpieOk = readOk;
    fetchedAt = readAtMs;
    status = httpStatus;
    cloudOk = g.cloudOk;
    published = g.stats.published;
    failed = g.stats.publishFailed;
    buffered = g.stats.buffered;
    r0Ready = mq135R0Ready;
    fanOutputOn = gasFanOutputOn;
    estopOn = webEstop;
    modeNow = fanMode;
    r0Factor = mq135R0Factor;
    r0Raw = mq135R0Raw;
    for (size_t i = 0; i < WEB_METRIC_COUNT; ++i) latestValues[i] = latestFeedValues[i];
  }
  netpieOk = netpieOk && millis() - fetchedAt < 15000;
  JsonDocument shadow;
  if (!cached.isEmpty()) deserializeJson(shadow, cached);
  JsonDocument d;
  d["source"] = "netpie";
  d["netpie_connected"] = netpieOk;
  d["netpie_http"] = status;
  d["node_id"] = shadow["mq135_node"] | MQ135_NODE_ID;
  d["node_online"] = false;
  d["mq135_raw"] = nullptr;
  d["mq135_r0_ready"] = r0Ready;
  d["mq135_r0_factor"] = r0Ready ? r0Factor : 0;
  d["mq135_r0_adc"] = r0Ready ? r0Raw : 0;
  d["last_mq135_raw"] = shadow["mq135_raw"];
  d["sample_age_s"] = nullptr;
  d["shadow_age_s"] = nullptr;
  d["sequence"] = shadow["mq135_seq"];
  d["sample_id"] = shadow["mq135_sample_id"];
  d["warmed_up"] = shadow["mq135_warmed_up"] | false;
  d["temperature"] = nullptr;
  d["humidity"] = nullptr;
  d["gas_fan_model_ready"] = false;
  d["gas_fan_probability"] = nullptr;
  d["gas_fan_should_open"] = nullptr;
  d["gas_fan_threshold"] = GAS_FAN_THRESHOLD;
  d["gas_fan_output_on"] = fanOutputOn;
  d["fan_mode"] = fanModeName(modeNow);
  d["estop"] = estopOn || hardwareEstop();
  d["estop_hw"] = GATEWAY_HW_ESTOP != 0;
  d["light_raw"] = nullptr;
  d["light_pct"] = nullptr;
  if (lightSampled) {
    // Relative brightness only: an LDR module is not calibrated in lux.
    d["light_raw"] = (uint16_t)lightRaw;
    d["light_pct"] = lightPercent(lightRaw);
  }
  d["pm25"] = nullptr;
  d["pm10"] = nullptr;
  uint32_t ts = shadow["ts"] | 0U;
  time_t now = time(nullptr);
  uint32_t shadowAge = UINT32_MAX, mqSampleAge = UINT32_MAX;
  uint32_t mqAgeAtSnapshot = 0;
  bool shadowFresh = false, mqSampleAgeKnown = false;
  if (ts > 1600000000U && now > 1600000000 && (int64_t)now - ts >= -5) {
    shadowAge = now > ts ? (uint32_t)(now - ts) : 0;
    d["shadow_age_s"] = shadowAge;
    shadowFresh = shadowAge < 45;
    if (shadow["mq135_ts"].is<uint32_t>()) {
      uint32_t sampleTs = shadow["mq135_ts"].as<uint32_t>();
      if ((int64_t)now - sampleTs >= -5) {
        mqSampleAge = now > sampleTs ? (uint32_t)(now - sampleTs) : 0;
        mqSampleAgeKnown = true;
      }
    } else if (shadow["mq135_age_s"].is<uint32_t>()) {
      mqAgeAtSnapshot = shadow["mq135_age_s"].as<uint32_t>();
      mqSampleAge = shadowAge + mqAgeAtSnapshot;
      mqSampleAgeKnown = true;
    }
  }
  bool sourceMatches = strcmp(shadow["mq135_node"] | "", MQ135_NODE_ID) == 0;
  JsonVariantConst mqShadowValue = shadow["mq135_raw"];
  double mqShadowNumber = 0;
  bool mqShadowValid = sourceMatches && mqShadowValue.is<double>();
  if (mqShadowValid) {
    mqShadowNumber = mqShadowValue.as<double>();
    mqShadowValid = isfinite(mqShadowNumber) && mqShadowNumber >= 0 && mqShadowNumber <= 4095;
  }
  bool nodeFresh = netpieOk && shadowFresh && sourceMatches &&
                   (shadow["mq135_online"] | 0) == 1 && mqShadowValid &&
                   mqSampleAgeKnown && mqSampleAge < 45;
  d["node_online"] = nodeFresh;
  if (nodeFresh) {
    d["temperature"] = shadow["mq135_temp"];
    d["humidity"] = shadow["mq135_rh"];
    d["pm25"] = shadow["mq135_pm25"];
    d["pm10"] = shadow["mq135_pm10"];
  }

  JsonObject measurements = d["measurements"].to<JsonObject>();
  JsonObject ages = d["measurement_age_s"].to<JsonObject>();
  uint64_t nowMs = now > 1600000000 ? (uint64_t)now * 1000ULL : 0;
  for (size_t i = 0; i < WEB_METRIC_COUNT; ++i) {
    const WebMetric &metric = WEB_METRICS[i];
    measurements[metric.id] = nullptr;
    ages[metric.id] = nullptr;
    bool isMq135 = strcmp(metric.id, "mq135") == 0;
    bool hasValue = false;
    double value = 0;
    uint64_t sampleMs = 0;
    if (isMq135 && mqShadowValid) {
      hasValue = true;
      value = mqShadowNumber;
      if (shadow["mq135_ts"].is<uint32_t>()) {
        sampleMs = (uint64_t)shadow["mq135_ts"].as<uint32_t>() * 1000ULL;
      } else if (ts > 1600000000U && shadow["mq135_age_s"].is<uint32_t>() &&
                 ts >= mqAgeAtSnapshot) {
        sampleMs = (uint64_t)(ts - mqAgeAtSnapshot) * 1000ULL;
      }
    } else if (strcmp(metric.id, "light") == 0) {
      // LDR is wired to this board: show the local reading, not a delayed cloud copy.
      if (lightSampled && nowMs) {
        hasValue = true;
        value = lightPercent(lightRaw);
        sampleMs = nowMs;
      }
    } else if (!isMq135) {
      JsonVariantConst shadowValue = shadow[metric.field];
      if (shadowValue.is<double>()) {
        double candidate = shadowValue.as<double>();
        if (isfinite(candidate) && candidate >= metric.min && candidate <= metric.max) {
          hasValue = true;
          value = candidate;
          String timestampField = String(metric.field) + "_ts";
          uint32_t sampleTs = shadow[timestampField] | 0U;
          if (sampleTs > 1600000000U) sampleMs = (uint64_t)sampleTs * 1000ULL;
          else if (strcmp(metric.id, "humidity") == 0 && ts > 1600000000U &&
                   shadow["mq135_age_s"].is<uint32_t>() && ts >= mqAgeAtSnapshot)
            sampleMs = (uint64_t)(ts - mqAgeAtSnapshot) * 1000ULL;
        }
      }
    }
    const LatestFeedValue &feedValue = latestValues[i];
    if (feedValue.valid && (!hasValue || !sampleMs || feedValue.timestampMs >= sampleMs)) {
      hasValue = true;
      value = feedValue.value;
      sampleMs = feedValue.timestampMs;
    }
    // Shadow reads are skipped when the heap is low: the snapshot kept in RAM is newer.
    double ramValue;
    uint32_t ramEpoch;
    if (ramLatest(i, ramValue, ramEpoch) && (!hasValue || !sampleMs || (uint64_t)ramEpoch * 1000ULL > sampleMs)) {
      hasValue = true;
      value = ramValue;
      sampleMs = (uint64_t)ramEpoch * 1000ULL;
    }
    if (hasValue) {
      measurements[metric.id] = value;
      if (nowMs && sampleMs && sampleMs <= nowMs + 5000ULL) {
        uint64_t age = nowMs > sampleMs ? (nowMs - sampleMs) / 1000ULL : 0;
        ages[metric.id] = age > UINT32_MAX ? UINT32_MAX : (uint32_t)age;
      }
    }
  }
  d["mq135_raw"] = measurements["mq135"];
  d["sample_age_s"] = ages["mq135"];
  if (!nodeFresh && !measurements["mq135"].isNull() && (ages["mq135"] | 999U) < 45) d["node_online"] = true; // fresh RAM sample
  d["temperature"] = measurements["temperature"];
  d["humidity"] = measurements["humidity"];
  JsonVariantConst modelTemp = measurements["temperature"];
  JsonVariantConst modelRh = measurements["humidity"];
  JsonVariantConst modelRaw = measurements["mq135"];
  uint32_t tempAge = ages["temperature"] | UINT32_MAX;
  uint32_t rhAge = ages["humidity"] | UINT32_MAX;
  uint32_t gasAge = ages["mq135"] | UINT32_MAX;
  if (GAS_FAN_MODEL_READY && r0Ready && modelTemp.is<double>() && modelRh.is<double>() &&
      modelRaw.is<double>() && tempAge <= 45 && rhAge <= 45 && gasAge <= 45) {
    const double raw = modelRaw.as<double>();
    const double vOut = raw * MQ135_ADC_VREF / 4095.0 * MQ135_ADC_DIVIDER_GAIN;
    const double gasRsR0 = vOut > 0 && vOut < MQ135_SENSOR_SUPPLY_V
        ? (MQ135_SENSOR_SUPPLY_V / vOut - 1.0) / r0Factor : NAN;
    const float temp = modelTemp.as<float>();
    const float rh = modelRh.as<float>();
    if (isfinite(temp) && isfinite(rh) && isfinite(gasRsR0) && gasRsR0 >= 0) {
      const float probability = predictGasFan(temp, rh, gasRsR0);
      d["gas_fan_model_ready"] = true;
      d["gas_fan_probability"] = probability;
      d["gas_fan_should_open"] = probability >= GAS_FAN_THRESHOLD;
      d["gas_fan_temperature_c"] = temp;
      d["gas_fan_humidity_rh"] = rh;
      d["gas_fan_rs_r0"] = gasRsR0;
    }
  }
  JsonVariantConst node = shadow["nodes"][MQ135_NODE_ID];
  d["received"] = node["rx"] | 0U;
  d["gaps"] = node["gaps"] | 0U;
  d["duplicates"] = node["dup"] | 0U;
  d["nodes_online"] = shadow["nodes_online"] | 0;
  {
    // Every node the gateway has heard (live, from ESP-NOW): Scalability panel.
    Lock l;
    JsonArray list = d["node_list"].to<JsonArray>();
    int online = 0;
    for (int i = 0; i < g.nodeCount; i++) {
      const NodeState &n = g.nodes[i];
      const SensorPacket &p = n.last;
      uint32_t age = (millis() - n.lastSeenMs) / 1000;
      bool on = n.received && millis() - n.lastSeenMs < NODE_OFFLINE_MS;
      if (on) online++;
      JsonObject o = list.add<JsonObject>();
      o["id"] = n.id;
      o["online"] = on;
      o["sim"] = n.simulated;
      o["age_s"] = age;
      o["rx"] = n.received;
      o["gaps"] = n.gaps;
      if ((p.sensor_flags & SF_SHT) && isfinite(p.temp_c)) { o["temp"] = p.temp_c; o["rh"] = p.rh; }
      if (p.sensor_flags & SF_SMOKE) o["gas"] = p.smoke_raw;
      if (p.sensor_flags & SF_SOUND) o["sound"] = p.sound_raw;
    }
    d["nodes_online"] = online;
  }
  d["mqtt_connected"] = cloudOk;
  if (cloudOk) d["netpie_connected"] = true; // publishing over MQTT/TLS works even when the REST read is skipped
  d["ip"] = WiFi.localIP().toString();
  d["rssi"] = WiFi.RSSI();
  d["uptime_s"] = millis() / 1000;
  d["published"] = published;
  d["publish_failed"] = failed;
  d["buffered"] = buffered;
  alertsStatus(d);
  String body;
  serializeJson(d, body);
  server.sendHeader("Cache-Control", "no-store");
  server.send(200, "application/json; charset=utf-8", body);
}

// ---------------------------------------------------------- browser OTA (E6)
// Second OTA path next to ArduinoOTA: any phone/PC on the same Wi-Fi opens
// http://<gateway-ip>/update, logs in (user "admin", password OTA_PASSWORD)
// and uploads firmware.bin. The new image goes to the inactive OTA slot and is
// only booted after Update verifies it, so a failed upload keeps the old firmware.
static const char OTA_PAGE[] PROGMEM = R"HTML(<!doctype html><meta charset=utf-8>
<meta name=viewport content="width=device-width,initial-scale=1">
<title>Gateway OTA</title><body style="font-family:sans-serif;max-width:420px;margin:2em auto">
<h2>Firmware update (OTA)</h2><p>Select <code>.pio/build/gateway/firmware.bin</code></p>
<form method=POST action=/update enctype=multipart/form-data>
<input type=file name=fw accept=.bin required><button>Upload</button></form>
<p id=s></p><script>document.forms[0].onsubmit=()=>{s.textContent='Uploading... do not close';}</script>)HTML";

static bool otaAuthOk() {
  if (server.authenticate("admin", OTA_PASSWORD)) return true;
  server.requestAuthentication(BASIC_AUTH, "gateway-ota");
  return false;
}

static bool otaPrevEstop = false; // E-stop state before the upload froze the fan

static void otaUploadChunk() {
  static bool authorized = false;
  HTTPUpload &up = server.upload();
  if (up.status == UPLOAD_FILE_START) {
    authorized = server.authenticate("admin", OTA_PASSWORD);
    if (!authorized) return;
    Serial.printf("[ota] web upload %s\n", up.filename.c_str());
    { Lock l; otaPrevEstop = webEstop; webEstop = true; driveFanLocked(false, millis()); } // fan off during update (RAM only)
    if (!Update.begin(UPDATE_SIZE_UNKNOWN, U_FLASH)) Update.printError(Serial);
  } else if (!authorized) {
    return;
  } else if (up.status == UPLOAD_FILE_WRITE) {
    taskHeartbeat(HB_LOOP); // browser OTA holds the loop task for the whole upload
    if (Update.write(up.buf, up.currentSize) != up.currentSize) Update.printError(Serial);
  } else if (up.status == UPLOAD_FILE_END) {
    if (Update.end(true)) Serial.printf("[ota] web upload OK, %u bytes\n", up.totalSize);
    else Update.printError(Serial);
  } else if (up.status == UPLOAD_FILE_ABORTED) {
    Update.abort();
    Serial.println("[ota] web upload aborted");
  }
}

static void otaUploadDone() {
  if (!otaAuthOk()) return;
  const bool ok = !Update.hasError() && Update.isFinished();
  if (!ok) {
    { Lock l; webEstop = otaPrevEstop; } // old firmware keeps running; restore the E-stop state
    server.send(500, "text/plain", String("OTA failed: ") + Update.errorString());
    return;
  }
  // The hold was never saved to flash, so the new firmware boots with the saved E-stop state.
  server.send(200, "text/plain", "OTA OK - rebooting into new firmware");
  delay(500);
  ESP.restart();
}

void webPoll() {
  static bool started = false;
  if (!started) {
    if (WiFi.status() != WL_CONNECTED) return;
    loadMQ135Calibration();
    server.on("/", HTTP_GET, [] {
      server.sendHeader("Cache-Control", "no-cache");
      server.send_P(200, "text/html; charset=utf-8", WEB_PAGE);
    });
    server.on("/api/status", HTTP_GET, statusResponse);
    server.on("/api/calibrate/mq135", HTTP_POST, calibrateMQ135Response);
    server.on("/api/fan", HTTP_POST, fanCommandResponse);
    server.on("/api/estop", HTTP_POST, estopCommandResponse);
    server.on("/api/history", HTTP_GET, historyResponse);
    server.on("/update", HTTP_GET, [] {
      if (otaAuthOk()) server.send_P(200, "text/html; charset=utf-8", OTA_PAGE);
    });
    server.on("/update", HTTP_POST, otaUploadDone, otaUploadChunk);
    server.onNotFound([] { server.send(404, "text/plain", "Not found"); });
    server.begin();
    started = true;
    Serial.printf("[web] http://%s/ (port 80), data source=NETPIE\n", WiFi.localIP().toString().c_str());
  }
  sampleLight();
  server.handleClient();
}
