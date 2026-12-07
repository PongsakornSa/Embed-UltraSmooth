// cloud.cpp - Wi-Fi, NETPIE (MQTT over TLS, E5), store-and-forward (E4),
// dashboard commands, Discord/Telegram alerts (M6) and OTA updates (E6).
#include "app.h"
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>
#include <PubSubClient.h>
#include <ArduinoJson.h>
#include <ArduinoOTA.h>
#include <LittleFS.h>
#include <time.h>
#include <stdarg.h>
#include <esp_heap_caps.h>

#if __has_include("secrets.h")
#include "secrets.h"
#else
#warning "include/secrets.h not found - using secrets.example.h placeholders (copy and fill it in)"
#include "secrets.example.h"
#endif
#ifndef DISCORD_WEBHOOK_URL
#define DISCORD_WEBHOOK_URL "" // older secrets.h without Discord: alerts stay local
#endif
#ifndef DISCORD_READINGS_URL
#define DISCORD_READINGS_URL "" // second webhook: periodic readings; "" = off
#endif
#ifndef DISCORD_READINGS_MS
#define DISCORD_READINGS_MS 60000UL // Discord rate-limits webhooks; keep >= 10 s
#endif

static WiFiClientSecure tlsClient;
static PubSubClient mqtt(tlsClient);

// ------------------------------------------------------------------ alerts
static portMUX_TYPE alertMux = portMUX_INITIALIZER_UNLOCKED;
static struct { char key[16]; uint32_t lastMs; } cooldown[16];
// Last alerts for the web page (newest first) and the Discord link state.
struct AlertRecord { char kind[16]; char text[160]; uint32_t at; bool sent; };
static AlertRecord recentAlerts[5];
static uint8_t recentCount = 0;
static int8_t discordState = -1; // -1 unknown, 0 last send failed, 1 last send OK

// Alerts that must reach people as fast as possible (fire).
static bool alertUrgent(const char *key) { return strcmp(key, "flame") == 0; }

void raiseAlert(const char *key, const char *fmt, ...) {
  uint32_t now = millis();
  bool send = false;
  portENTER_CRITICAL(&alertMux);
  int slot = -1, freeSlot = -1;
  for (int i = 0; i < 16; i++) {
    if (cooldown[i].key[0] == 0) { if (freeSlot < 0) freeSlot = i; continue; }
    if (strncmp(cooldown[i].key, key, 15) == 0) { slot = i; break; }
  }
  if (slot < 0 && freeSlot >= 0) {
    slot = freeSlot;
    strncpy(cooldown[slot].key, key, 15);
    cooldown[slot].lastMs = 0;
  }
  if (slot >= 0 && (cooldown[slot].lastMs == 0 || now - cooldown[slot].lastMs > ALERT_COOLDOWN_MS)) {
    cooldown[slot].lastMs = now;
    send = true;
  }
  portEXIT_CRITICAL(&alertMux);
  if (!send) return;

  AlertMsg m;
  strncpy(m.key, key, sizeof(m.key) - 1);
  m.key[sizeof(m.key) - 1] = 0;
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(m.text, sizeof(m.text), fmt, ap);
  va_end(ap);
  Serial.printf("[alert] %s\n", m.text);
  // Fire jumps the queue: it is sent before any alert already waiting.
  if (alertUrgent(m.key)) xQueueSendToFront(qAlerts, &m, 0);
  else xQueueSend(qAlerts, &m, 0); // dropped if the queue is full
}

static bool sendTelegram(const char *text) {
  if (strchr(TELEGRAM_BOT_TOKEN, ':') == nullptr || strstr(TELEGRAM_BOT_TOKEN, "...")) return false;
  TlsLock tls;
  if (!tls.ok) return false;
  WiFiClientSecure tg;
  tg.setInsecure(); // encrypted; Telegram certificate not pinned (see README)
  HTTPClient http;
  String url = String("https://api.telegram.org/bot") + TELEGRAM_BOT_TOKEN + "/sendMessage";
  if (!http.begin(tg, url)) return false;
  http.addHeader("Content-Type", "application/json");
  JsonDocument doc;
  doc["chat_id"] = TELEGRAM_CHAT_ID;
  doc["text"] = String("[Smart Classroom] ") + text;
  String body;
  serializeJson(doc, body);
  int code = http.POST(body);
  http.end();
  return code == 200;
}

static bool discordConfigured() { return strncmp(DISCORD_WEBHOOK_URL, "https://", 8) == 0; }
static bool readingsConfigured() { return strncmp(DISCORD_READINGS_URL, "https://", 8) == 0; }

// Last Discord result for /api/status: HTTP code, or <0 = HTTPClient error
// (-1 connect/TLS failed, e.g. no heap block big enough for a handshake), -100 = TLS lock busy.
static volatile int discordLastCode = 0;

static bool postDiscord(const char *url, const String &content) {
  TlsLock tls; // declared first: released after dc has freed its TLS buffers
  if (!tls.ok) { discordLastCode = -100; Serial.println("[discord] TLS busy, skipped"); return false; }
  WiFiClientSecure dc;
  dc.setInsecure(); // encrypted; certificate not pinned (same policy as Telegram)
  dc.setHandshakeTimeout(5);
  HTTPClient http;
  http.setConnectTimeout(4000);
  http.setTimeout(4000);
  if (!http.begin(dc, url)) return false;
  http.addHeader("Content-Type", "application/json");
  JsonDocument doc;
  doc["username"] = "Smart Classroom";
  doc["content"] = content;
  String body;
  serializeJson(doc, body);
  int code = http.POST(body);
  http.end();
  discordLastCode = code;
  Serial.printf("[discord] HTTP %d\n", code);
  return code == 204 || code == 200; // webhooks answer 204 No Content
}

static bool sendDiscord(const char *text) {
  if (!discordConfigured()) return false;
  return postDiscord(DISCORD_WEBHOOK_URL, String("**[Smart Classroom · Cloud]** ") + text);
}

// Every measured value in one code block, for the readings channel.
static String buildReadingsText() {
  String s = "```\n";
  char line[112];
  {
    Lock l;
    const NodeState *mq = mq135Node();
    if (mq && millis() - mq->lastSeenMs < MQ135_STALE_MS) {
      const SensorPacket &p = mq->last;
      if ((p.sensor_flags & SF_SHT) && isfinite(p.temp_c) && isfinite(p.rh)) {
        snprintf(line, sizeof(line), "Temp      %.1f C\nHumidity  %.1f %%RH\n", p.temp_c, p.rh);
        s += line;
      }
      snprintf(line, sizeof(line), "Gas ADC   %u%s\n", p.smoke_raw,
               (p.sensor_flags & SF_SMOKE) ? "" : " (warming up)");
      s += line;
    } else {
      s += "Node      offline\n";
    }
    const NodeState *sn = soundNode();
    if (sn) {
      snprintf(line, sizeof(line), "Sound     %u ADC p2p (%s)\n", sn->last.sound_raw, sn->id);
      s += line;
    }
    if (g.flame.valid) {
      snprintf(line, sizeof(line), "Flame     %s (AO %u)\n", g.flame.detected ? "DETECTED" : "clear", g.flame.raw);
      s += line;
    }
  }
  uint8_t pct;
  if (webLightPct(pct)) {
    snprintf(line, sizeof(line), "Light     %u %%\n", pct);
    s += line;
  }
  webFanSummary(line, sizeof(line));
  s += line;
  s += "```";
  return s;
}

// Sends to every configured channel and remembers the result for the web page.
// Returns false when no channel took it, so the caller can retry.
static bool deliverAlert(const char *key, const char *text) {
  const bool discordOk = sendDiscord(text);
  const bool telegramOk = sendTelegram(text);
  portENTER_CRITICAL(&alertMux);
  if (discordConfigured()) discordState = discordOk ? 1 : 0;
  for (int i = (recentCount < 5 ? recentCount : 4); i > 0; --i) recentAlerts[i] = recentAlerts[i - 1];
  AlertRecord &r = recentAlerts[0];
  strncpy(r.kind, key, sizeof(r.kind) - 1); r.kind[sizeof(r.kind) - 1] = 0;
  strncpy(r.text, text, sizeof(r.text) - 1); r.text[sizeof(r.text) - 1] = 0;
  time_t now = time(nullptr);
  r.at = now > 1600000000 ? (uint32_t)now : 0;
  r.sent = discordOk || telegramOk;
  const bool sent = r.sent;
  if (recentCount < 5) recentCount++;
  portEXIT_CRITICAL(&alertMux);
  return sent;
}

// Called by the web server for /api/status.
void alertsStatus(JsonDocument &d) {
  AlertRecord copy[5];
  uint8_t count;
  int8_t state;
  portENTER_CRITICAL(&alertMux);
  count = recentCount;
  state = discordState;
  for (uint8_t i = 0; i < count; ++i) copy[i] = recentAlerts[i];
  portEXIT_CRITICAL(&alertMux);
  JsonArray list = d["alerts"].to<JsonArray>();
  for (uint8_t i = 0; i < count; ++i) {
    JsonObject a = list.add<JsonObject>();
    a["kind"] = copy[i].kind;
    a["message"] = copy[i].text;
    a["at"] = copy[i].at;
    a["sent"] = copy[i].sent;
  }
  if (state < 0) d["discord_ok"] = nullptr;
  else d["discord_ok"] = state == 1;
  d["discord_configured"] = discordConfigured();
  d["discord_cooldown_s"] = ALERT_COOLDOWN_MS / 1000;
  d["discord_last_code"] = discordLastCode;
  d["heap_max_block"] = heap_caps_get_largest_free_block(MALLOC_CAP_8BIT);
}

// ------------------------------------------------------------------ snapshot
// Connection-time metrics, written by cloudTask, published in every snapshot so a
// field test can be recorded from the cloud with the boards on battery power.
static float metricWifiPct = 0, metricMqttPct = 0;

static String buildSnapshot() {
  JsonDocument doc;
  JsonObject d = doc["data"].to<JsonObject>();
  Lock l;
  d["ts"] = (uint32_t)time(nullptr);
  d["pub_ms"] = millis(); // gateway clock: read back from the shadow to measure cloud latency
#if !GATEWAY_WEB_ONLY
  const IndoorState &in = g.in;
  if (!isnan(in.tempC)) d["in_temp"] = serialized(String(in.tempC, 2));
  if (!isnan(in.rh)) d["in_rh"] = serialized(String(in.rh, 1));
  if (in.scdOk) d["co2"] = in.co2;
  if (!isnan(in.lux)) d["lux"] = (int)in.lux;
  d["occupied"] = in.occupied ? 1 : 0;
#endif
  d["in_mq135_raw"] = nullptr; // clear the former local-sensor value
  d["mq135_raw"] = nullptr;
  d["mq135_node"] = MQ135_NODE_ID;
  d["mq135_online"] = 0;
  d["mq135_age_s"] = nullptr;
  d["mq135_seq"] = nullptr;
  d["mq135_sample_id"] = nullptr;
  d["mq135_warmed_up"] = false;
  d["mq135_temp"] = nullptr;
  d["temperature_c"] = nullptr;
  d["temperature_c_ts"] = nullptr;
  d["mq135_rh"] = nullptr;
  d["mq135_pm25"] = nullptr;
  d["mq135_pm10"] = nullptr;
  d["sound_raw"] = nullptr;
  d["light_lux"] = nullptr; // old BH1750 field: clear the stale shadow value
  d["light_pct"] = nullptr;
  uint8_t lightPct;
  if (webLightPct(lightPct)) d["light_pct"] = lightPct; // LDR, relative brightness
  if (g.flame.valid) {
    d["flame_raw"] = g.flame.raw;
    d["flame_detected"] = g.flame.detected ? 1 : 0;
    d["flame_events"] = g.flame.events;
  }
  const NodeState *mq = mq135Node();
  if (mq) {
    uint32_t ageMs = millis() - mq->lastSeenMs;
    d["mq135_age_s"] = ageMs / 1000;
    d["mq135_seq"] = mq->last.seq;
    d["mq135_sample_id"] = mq->received;
    d["mq135_warmed_up"] = (mq->last.sensor_flags & SF_SMOKE) != 0;
    if (ageMs < MQ135_STALE_MS) {
      d["mq135_raw"] = mq->last.smoke_raw;
      d["mq135_online"] = 1;
      d["rx_ms"] = mq->lastSeenMs; // gateway clock at packet arrival (e2e latency)
      // NETPIE merges shadow keys: a key we stop sending keeps its old value. So a missing
      // DHT22 is sent as explicit null, or the AI would keep using the last good reading.
      const bool shtOk = mq->last.sensor_flags & SF_SHT;
      if (shtOk && isfinite(mq->last.temp_c)) {
        d["mq135_temp"] = mq->last.temp_c;
        d["temperature_c"] = mq->last.temp_c;
        time_t now = time(nullptr);
        if (now > 1600000000) d["temperature_c_ts"] = (uint32_t)now - ageMs / 1000;
      } else {
        d["mq135_temp"] = nullptr;
      }
      if (shtOk && isfinite(mq->last.rh)) d["mq135_rh"] = mq->last.rh;
      else d["mq135_rh"] = nullptr;
      if (mq->last.sensor_flags & SF_PMS) {
        if (isfinite(mq->last.pm25)) d["mq135_pm25"] = mq->last.pm25;
        if (isfinite(mq->last.pm10)) d["mq135_pm10"] = mq->last.pm10;
      }
    }
  }

  if (const NodeState *sn = soundNode()) d["sound_raw"] = sn->last.sound_raw;

  const NodeState *out = primaryOutdoorNode();
  if (out) {
    const SensorPacket &p = out->last;
    if (p.sensor_flags & SF_PMS) { d["out_pm25"] = p.pm25; d["out_pm10"] = p.pm10; }
    if (p.sensor_flags & SF_SHT) {
      d["out_temp"] = serialized(String(p.temp_c, 2));
      d["out_rh"] = serialized(String(p.rh, 1));
    }
    if (p.sensor_flags & SF_RAIN) {
      d["raining"] = p.raining;
      d["rain_raw"] = p.rain_raw;
    }
    if (p.sensor_flags & SF_SMOKE) {
      d["out_smoke"] = p.smoke_raw;
      d["smoky"] = p.smoky;
    }
  }

  #if !GATEWAY_WEB_ONLY
  const ActState &a = g.act;
  d["ac_on"] = a.acOn ? 1 : 0;
  d["fan_pct"] = a.fanPct;
  d["ac_src"] = sourceName(a.acSource);
  d["ac_manual"] = millis() < a.acManualUntil ? 1 : 0;
  d["window_open"] = a.windowTarget == WindowTarget::OPEN ? 1 : 0;
  d["window_angle"] = a.windowAngle;
  d["window_src"] = sourceName(a.windowSource);
  d["window_fault"] = a.windowFault ? 1 : 0;
  d["estop"] = a.estop ? 1 : 0;
  d["ai_prob"] = serialized(String(g.ai.prob, 3));
  d["ai_valid"] = g.ai.valid ? 1 : 0;
  d["ac_presses"] = g.stats.acManualOnPresses;
  #endif

  int online = 0;
  JsonObject nodes = d["nodes"].to<JsonObject>();
  for (int i = 0; i < g.nodeCount; i++) {
    const NodeState &n = g.nodes[i];
    uint32_t age = (millis() - n.lastSeenMs) / 1000;
    if (n.received && age * 1000 < NODE_OFFLINE_MS) online++; // expected but never heard = offline
    JsonObject o = nodes[n.id].to<JsonObject>();
    o["age_s"] = age;
    o["rx"] = n.received;
    o["gaps"] = n.gaps;
    o["dup"] = n.duplicates;
    o["sim"] = n.simulated ? 1 : 0;
    o["seq"] = n.last.seq;
    const SensorPacket &np = n.last;
    if ((np.sensor_flags & SF_SHT) && isfinite(np.temp_c)) { o["temp"] = np.temp_c; o["rh"] = np.rh; }
    if (np.sensor_flags & SF_SMOKE) o["gas"] = np.smoke_raw;
    if (np.sensor_flags & SF_SOUND) o["sound"] = np.sound_raw;
  }
  d["nodes_online"] = online;
  d["uptime_s"] = millis() / 1000;
  d["boots"] = g.stats.bootCount;
  // Why the last boot happened (esp_reset_reason_t): 1 power-on, 3 software (our
  // watchdogs / OTA), 4 panic, 5-7 watchdog, 9 brownout. Lets a reboot storm be
  // explained from the shadow history without a USB cable.
  d["reset_reason"] = (int)esp_reset_reason();
  d["reboot_why"] = gLastRebootWhy; // which of our watchdogs, see RebootWhy in app.h
  d["heap"] = ESP.getFreeHeap();
  d["buffered"] = g.stats.buffered;
  d["flushed"] = g.stats.flushed;
  d["pub_ok"] = g.stats.published;
  d["pub_fail"] = g.stats.publishFailed;
  d["heap_min"] = ESP.getMinFreeHeap();
  d["heap_max_block"] = heap_caps_get_largest_free_block(MALLOC_CAP_8BIT);
  d["wifi_pct"] = serialized(String(metricWifiPct, 2));
  d["mqtt_pct"] = serialized(String(metricMqttPct, 2));
  if (webCloudLatencyMs()) d["cloud_latency_ms"] = webCloudLatencyMs();
  if (webE2eLatencyMs()) d["e2e_latency_ms"] = webE2eLatencyMs();

  String s;
  serializeJson(doc, s);
  return s;
}

// ------------------------------------------------------------------ store-and-forward
static void bufferAppend(const String &line) {
  File f = LittleFS.open(BUFFER_FILE, FILE_APPEND);
  if (!f) return;
  if (f.size() + line.length() + 1 > BUFFER_MAX_BYTES) { // full: keep the oldest data, drop new
    f.close();
    return;
  }
  f.println(line);
  f.close();
  Lock l;
  g.stats.buffered++;
}

// Publish buffered records (oldest first). Returns true when the buffer is empty.
static bool bufferFlush() {
  if (!LittleFS.exists(BUFFER_FILE)) return true;
  File f = LittleFS.open(BUFFER_FILE, FILE_READ);
  if (!f) return true;
  int sent = 0;
  String failed; // line that could not be published (kept for next time)
  while (f.available() && sent < BUFFER_FLUSH_PER_LOOP) {
    String line = f.readStringUntil('\n');
    line.trim();
    if (line.isEmpty()) continue;
    if (!mqtt.publish(TOPIC_SHADOW, line.c_str())) { failed = line + "\n"; break; }
    sent++;
    mqtt.loop();
  }
  // Keep what is not yet published. Copied file-to-file in small chunks: building the
  // rest as one String (~1 KB per record) failed on low heap after an outage and the
  // empty result deleted the unsent records (35 failed publishes, only 20 flushed).
  bool empty = failed.isEmpty() && !f.available();
  bool kept = true;
  if (!empty) {
    File w = LittleFS.open(BUFFER_TMP_FILE, FILE_WRITE);
    if (w) {
      w.print(failed);
      uint8_t chunk[256];
      while (f.available()) {
        const size_t n = f.read(chunk, sizeof(chunk));
        if (n == 0 || w.write(chunk, n) != n) { kept = false; break; }
      }
      w.close();
    } else {
      kept = false;
    }
  }
  f.close();
  if (empty) {
    LittleFS.remove(BUFFER_FILE);
  } else if (kept) {
    LittleFS.remove(BUFFER_FILE);
    LittleFS.rename(BUFFER_TMP_FILE, BUFFER_FILE);
  } else {
    // Could not copy: leave the buffer as it was (records already sent may go out
    // twice, which is better than losing the unsent ones).
    LittleFS.remove(BUFFER_TMP_FILE);
    sent = 0;
  }
  Lock l;
  g.stats.flushed += sent;
  if (empty) g.stats.buffered = 0;
  return empty;
}

// ------------------------------------------------------------------ commands
// Dashboard publishes JSON to @msg/cmd, e.g. {"ac":"on"} {"window":"auto"} {"estop":"reset"}
static void onMqtt(char *topic, byte *payload, unsigned int len) {
#if GATEWAY_WEB_ONLY
  return; // receiver role never controls local actuators
#endif
  JsonDocument doc;
  if (deserializeJson(doc, payload, len)) return;
  auto mode = [](const char *s) -> int8_t {
    if (!s) return -1;
    if (!strcmp(s, "off") || !strcmp(s, "close")) return 0;
    if (!strcmp(s, "on") || !strcmp(s, "open")) return 1;
    if (!strcmp(s, "auto")) return 2;
    return -1;
  };
  int8_t v;
  if ((v = mode(doc["ac"])) >= 0) { Event e{EvType::CMD_AC, v}; xQueueSend(qEvents, &e, 0); }
  if ((v = mode(doc["window"])) >= 0) { Event e{EvType::CMD_WINDOW, v}; xQueueSend(qEvents, &e, 0); }
  if (doc["estop"] == "reset") { Event e{EvType::CMD_ESTOP_RESET, 0}; xQueueSend(qEvents, &e, 0); }
  Serial.printf("[cloud] cmd %.*s\n", len, (const char *)payload);
}

static bool mqttConnect() {
  if (strlen(NETPIE_ROOT_CA) > 0) tlsClient.setCACert(NETPIE_ROOT_CA); // verified TLS
  else tlsClient.setInsecure();                                       // encrypted only
  mqtt.setServer(MQTT_HOST, MQTT_PORT_TLS);
  mqtt.setCallback(onMqtt);
  mqtt.setBufferSize(1536);
  // 10 s (was 30): a dead link is noticed in ~15-20 s instead of ~70 s. Until then
  // publish() still returns true, so those snapshots never reach the buffer.
  mqtt.setKeepAlive(10);
  if (!mqtt.connect(NETPIE_CLIENT_ID, NETPIE_TOKEN, NETPIE_SECRET)) {
    Serial.printf("[cloud] MQTT connect failed, state=%d\n", mqtt.state());
    return false;
  }
#if !GATEWAY_WEB_ONLY
  mqtt.subscribe(TOPIC_CMD);
#endif
  Serial.println("[cloud] MQTT connected (TLS)");
  return true;
}

static void otaBegin() {
  ArduinoOTA.setHostname(GW_HOSTNAME);
  ArduinoOTA.setPassword(OTA_PASSWORD);
  ArduinoOTA.onStart([] {
#if !GATEWAY_WEB_ONLY
    Lock l;
    g.act.estop = true; // freeze actuators during the update
    fanSet(0);
#endif
  });
  // The upload blocks cloudTask for its whole length: keep the software watchdog fed.
  ArduinoOTA.onProgress([](unsigned int, unsigned int) { taskHeartbeat(HB_CLOUD); });
  ArduinoOTA.onEnd([] { Serial.println("[ota] done, rebooting"); });
  ArduinoOTA.onError([](ota_error_t e) { Serial.printf("[ota] error %u\n", e); });
  ArduinoOTA.begin();
}

// ------------------------------------------------------------------ task
void cloudTask(void *) {
  pinMode(PIN_LED_STATUS, OUTPUT);
  WiFi.mode(WIFI_STA);
  WiFi.setHostname(GW_HOSTNAME);
  WiFi.setAutoReconnect(true);
  WiFi.setSleep(false); // keep the radio awake so ESP-NOW packets are not missed
  espnowBegin();        // works even before Wi-Fi connects (nodes hop channels)
  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
  configTzTime("ICT-7", "pool.ntp.org", "time.google.com");

  bool otaStarted = false, bootAlertSent = false;
  uint32_t lastPublish = 0, lastMqttTry = 0, wifiLostSince = 0, wifiDownSince = 0, mqttDownSince = 0;
  // Metrics (test plan IV): time with Wi-Fi / MQTT up, sampled every loop
  uint64_t wifiUpMs = 0, mqttUpMs = 0, totalMs = 0;
  uint32_t lastLoopMs = millis(), lastMetricsMs = millis();

  uint32_t lastOfflineCheck = 0;
  for (;;) {
    uint32_t now = millis();
    taskHeartbeat(HB_CLOUD);
    bool wifiUp = WiFi.status() == WL_CONNECTED;
#if GATEWAY_WEB_ONLY
    if (now - lastOfflineCheck >= 5000) { lastOfflineCheck = now; nodesCheckOffline(); } // controlTask is not running
#endif

    if (wifiUp) {
      wifiLostSince = 0;
      wifiDownSince = 0;
      if (!otaStarted) { otaBegin(); otaStarted = true; Serial.printf("[cloud] Wi-Fi %s ch %d\n", WiFi.localIP().toString().c_str(), WiFi.channel()); }
      ArduinoOTA.handle();
      if (!mqtt.connected() && now - lastMqttTry > 5000) {
        lastMqttTry = now;
        mqttConnect();
      }
      if (mqtt.connected()) {
        mqtt.loop();
        bufferFlush();
      }
    } else {
      if (wifiLostSince == 0) wifiLostSince = now;
      if (wifiDownSince == 0) wifiDownSince = now ? now : 1;
      if (now - wifiLostSince > 60000) { WiFi.reconnect(); wifiLostSince = now; }
      // Reconnect has not helped for 3 min (seen after a supply dip): reboot. The
      // LittleFS buffer and the node backlogs keep the readings meanwhile.
      if (now - wifiDownSince > WIFI_REBOOT_MS) {
        Serial.println("[cloud] Wi-Fi down too long, rebooting");
        markReboot(REBOOT_WIFI);
        Serial.flush();
        esp_restart();
      }
    }

    bool cloudOk = wifiUp && mqtt.connected();
    { Lock l; g.cloudOk = cloudOk; }
    // Wi-Fi associated but MQTT will not come back (seen 2026-12-07: wifi_pct 99.8,
    // mqtt down for minutes until EN was pressed): reboot. Unsent snapshots are in LittleFS.
    if (cloudOk || !wifiUp) mqttDownSince = 0;
    else if (mqttDownSince == 0) mqttDownSince = now ? now : 1;
    else if (now - mqttDownSince > MQTT_REBOOT_MS) {
      Serial.println("[cloud] MQTT down too long with Wi-Fi up, rebooting");
      markReboot(REBOOT_MQTT);
      Serial.flush();
      esp_restart();
    }

    const uint32_t dt = now - lastLoopMs;
    lastLoopMs = now;
    totalMs += dt;
    if (wifiUp) wifiUpMs += dt;
    if (cloudOk) mqttUpMs += dt;
    if (totalMs) { metricWifiPct = 100.0f * wifiUpMs / totalMs; metricMqttPct = 100.0f * mqttUpMs / totalMs; }
    if (now - lastMetricsMs >= METRICS_PERIOD_MS) {
      lastMetricsMs = now;
      uint32_t rx = 0, dup = 0, gaps = 0, pubOk, pubFail, buffered, flushed, boots;
      {
        Lock l;
        const NodeState *mq = mq135Node();
        if (mq) { rx = mq->received; dup = mq->duplicates; gaps = mq->gaps; }
        pubOk = g.stats.published; pubFail = g.stats.publishFailed;
        buffered = g.stats.buffered; flushed = g.stats.flushed; boots = g.stats.bootCount;
      }
      // One parseable line per minute; tools/metrics.py turns these into mean/min/max.
      Serial.printf("[metrics] up_s=%lu boots=%lu wifi_pct=%.2f mqtt_pct=%.2f pub_ok=%lu pub_fail=%lu "
                    "buffered=%lu flushed=%lu rx=%lu dup=%lu gaps=%lu heap_min=%u\n",
                    (unsigned long)(now / 1000), (unsigned long)boots,
                    totalMs ? 100.0 * wifiUpMs / totalMs : 0.0, totalMs ? 100.0 * mqttUpMs / totalMs : 0.0,
                    (unsigned long)pubOk, (unsigned long)pubFail, (unsigned long)buffered,
                    (unsigned long)flushed, (unsigned long)rx, (unsigned long)dup, (unsigned long)gaps,
                    (unsigned)ESP.getMinFreeHeap());
    }

    if (now - lastPublish >= PUBLISH_PERIOD_MS) {
      lastPublish = now;
      String snap = buildSnapshot();
      bool ok = cloudOk && mqtt.publish(TOPIC_SHADOW, snap.c_str());
      {
        Lock l;
        if (ok) g.stats.published++;
        else g.stats.publishFailed++;
      }
      if (!ok) {
        // Store-and-forward: keep it until the cloud is back. Stamp it with the sample
        // time (NETPIE shadow "timestamp", ms) so the Feed stores it at the right time;
        // without it all flushed records land at the reconnect time (C1: 245 s hole).
        struct timeval tv;
        gettimeofday(&tv, nullptr);
        if (tv.tv_sec > 1600000000 && snap.endsWith("}")) {
          char ts[40];
          snprintf(ts, sizeof(ts), ",\"timestamp\":%llu}",
                   (unsigned long long)tv.tv_sec * 1000ULL + tv.tv_usec / 1000);
          snap.remove(snap.length() - 1);
          snap += ts;
        }
        bufferAppend(snap);
      }
    }

    // Alerts: only dequeue while online so nothing is lost during an outage
    if (wifiUp) {
      if (!bootAlertSent) {
        bootAlertSent = true;
        char msg[64];
        snprintf(msg, sizeof(msg), "Gateway online (boot #%lu)", (unsigned long)g.stats.bootCount);
        deliverAlert("boot", msg);
      }
      // A failed alert is kept and retried (B1 2026-12-07: the flame alert was raised but
      // its one Discord POST failed and the alert was lost). Slot 0 = urgent (fire): retried
      // every ALERT_RETRY_URGENT_MS and never waits behind a normal alert. Slot 1 = normal:
      // retried every ALERT_RETRY_MS.
      static AlertMsg pending[2];
      static uint8_t pendingTries[2] = {0, 0};
      static uint32_t pendingAtMs[2] = {0, 0};
      static const uint32_t kRetryMs[2] = {ALERT_RETRY_URGENT_MS, ALERT_RETRY_MS};
      static const uint8_t kRetries[2] = {ALERT_RETRIES_URGENT, ALERT_RETRIES};
      AlertMsg m;
      bool busy = false;
      if (pendingTries[0] > 0) {
        busy = true;
        if (now - pendingAtMs[0] >= kRetryMs[0]) {
          pendingAtMs[0] = now;
          if (deliverAlert(pending[0].key, pending[0].text) || ++pendingTries[0] > kRetries[0]) pendingTries[0] = 0;
        }
      } else if ((pendingTries[1] == 0 || (xQueuePeek(qAlerts, &m, 0) == pdTRUE && alertUrgent(m.key))) &&
                 xQueueReceive(qAlerts, &m, 0) == pdTRUE) {
        busy = true;
        if (mqtt.connected()) mqtt.publish(TOPIC_ALERT, m.text);
        if (!deliverAlert(m.key, m.text) && discordConfigured()) {
          const int k = alertUrgent(m.key) ? 0 : 1;
          pending[k] = m;
          pendingTries[k] = 1;
          pendingAtMs[k] = now;
        }
      } else if (pendingTries[1] > 0) {
        busy = true;
        if (now - pendingAtMs[1] >= kRetryMs[1]) {
          pendingAtMs[1] = now;
          if (deliverAlert(pending[1].key, pending[1].text) || ++pendingTries[1] > kRetries[1]) pendingTries[1] = 0;
        }
      }
      if (!busy && readingsConfigured()) {
        static uint32_t lastReadingsMs = 0;
        if (lastReadingsMs == 0 || now - lastReadingsMs >= DISCORD_READINGS_MS) {
          lastReadingsMs = now ? now : 1;
          postDiscord(DISCORD_READINGS_URL, buildReadingsText());
        }
      }
    }

    digitalWrite(PIN_LED_STATUS, cloudOk ? HIGH : ((now / 500) % 2));
    vTaskDelay(pdMS_TO_TICKS(50));
  }
}
