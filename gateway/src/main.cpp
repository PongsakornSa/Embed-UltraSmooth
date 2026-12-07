// Gateway - Smart Classroom
// Creates shared state, queues and the FreeRTOS tasks. All work happens in tasks;
// loop() serves the local web dashboard independently of blocking cloud I/O.
#include <Arduino.h>
#include <Wire.h>
#include <LittleFS.h>
#include <Preferences.h>
#include <esp_task_wdt.h>
#include "app.h"

Shared g;
SemaphoreHandle_t gMutex, gTlsMutex;
QueueHandle_t qEvents, qIsr, qPackets, qAlerts;
TaskHandle_t hWindowTask;

static volatile uint32_t heartbeatMs[HB_COUNT];
static const char *const kHeartbeatName[HB_COUNT] = {"cloud", "node", "webdata", "loop"};

void taskHeartbeat(HeartbeatId id) { heartbeatMs[id] = millis(); }

// Survives a software reset (not power loss): which of our watchdogs rebooted last.
static RTC_NOINIT_ATTR uint32_t rtcRebootWhy;
uint32_t gLastRebootWhy = 0; // read once at boot, published as "reboot_why"

void markReboot(uint32_t why) { rtcRebootWhy = 0xB0070000u | (why & 0xFFFF); }

static void watchdogReboot(const char *why, uint32_t silentMs, uint32_t code) {
  markReboot(code);
  Serial.printf("[wdt] %s silent for %lu s, rebooting\n", why, (unsigned long)(silentMs / 1000));
  Serial.flush();
  esp_restart();
}

// Last line of defence, whatever the cause: a highest-priority task on core 1 (the
// Wi-Fi stack and cloud I/O live on core 0) checks every second that
//  1. every worker task still loops (heartbeat within TASK_STALL_MS), and
//  2. a snapshot still reaches NETPIE (published count rose within HEALTH_REBOOT_MS).
// The task itself is on the hardware task watchdog (10 s, panic = reboot), so a hung
// checker or a CPU stuck with interrupts on also ends in a reboot.
// Only a supply dip that stops the whole chip is out of reach (brownout detector's job).
static void watchdogTask(void *) {
  esp_task_wdt_add(nullptr);
  uint32_t lastPublished = 0, lastProgressMs = millis();
  for (;;) {
    esp_task_wdt_reset();
    const uint32_t now = millis();
    for (int i = 0; i < HB_COUNT; i++) {
      const uint32_t last = heartbeatMs[i];
      if (last != 0 && now - last > TASK_STALL_MS) watchdogReboot(kHeartbeatName[i], now - last, REBOOT_TASK_CLOUD + i);
    }
    const uint32_t published = g.stats.published; // single 32-bit read, no lock needed
    if (published != lastPublished) { lastPublished = published; lastProgressMs = now; }
    else if (now - lastProgressMs > HEALTH_REBOOT_MS) watchdogReboot("NETPIE publish", now - lastProgressMs, REBOOT_HEALTH);
    vTaskDelay(pdMS_TO_TICKS(1000));
  }
}

void setup() {
  Serial.begin(115200);
  delay(200);
  Serial.println("\n[gw] Smart Classroom gateway booting");

  Preferences prefs;
  prefs.begin("gw", false);
  g.stats.bootCount = prefs.getUInt("boots", 0) + 1;
  prefs.putUInt("boots", g.stats.bootCount);
  prefs.end();

  if (!LittleFS.begin(true)) Serial.println("[gw] LittleFS mount failed");
#if !GATEWAY_WEB_ONLY
  Wire.begin(PIN_I2C_SDA, PIN_I2C_SCL);
  Wire.setClock(100000);
#endif

  gMutex = xSemaphoreCreateMutex();
  gTlsMutex = xSemaphoreCreateMutex();
  qEvents = xQueueCreate(16, sizeof(Event));
  qIsr = xQueueCreate(16, sizeof(uint8_t));
  qPackets = xQueueCreate(16, sizeof(SensorPacket) + 6);
  qAlerts = xQueueCreate(8, sizeof(AlertMsg));

  // Task watchdog: a stuck control/window task reboots the board (robustness)
  esp_task_wdt_init(10, true);
  // Do NOT watch the core 0 idle task. Core 0 runs Wi-Fi and the TLS work; after a hotspot
  // outage the reconnect (Wi-Fi scan + TLS handshake + buffer flush) kept idle0 busy for
  // over 10 s and the panic rebooted the gateway again and again (C2 2026-12-07:
  // reset_reason 6, boots 187 -> 201). Real hangs are still caught by watchdogTask
  // (heartbeats, NETPIE publish) and by this watchdog on watchdogTask itself.
  esp_task_wdt_delete(xTaskGetIdleTaskHandleForCPU(0));

#if !GATEWAY_WEB_ONLY
  actuatorsBegin(); // first: put fan off and window in a known state
  inputsBegin();
  sensorsBegin();
  displayBegin();

  //                       function      name       stack  arg   prio  handle       core
  xTaskCreatePinnedToCore(windowTask,  "window",  3072, nullptr, 5, &hWindowTask, 1);
  xTaskCreatePinnedToCore(inputTask,   "input",   3072, nullptr, 4, nullptr, 1);
  xTaskCreatePinnedToCore(controlTask, "control", 4096, nullptr, 4, nullptr, 1);
  xTaskCreatePinnedToCore(sensorTask,  "sensor",  4096, nullptr, 2, nullptr, 1);
  xTaskCreatePinnedToCore(aiTask,      "ai",      4096, nullptr, 2, nullptr, 1);
#else
  Serial.printf("[gw] receiver + web server; MQ-135 source node=%s, local sensors/window actuator disabled\n", MQ135_NODE_ID);
#endif
#if GATEWAY_GAS_FAN_CONTROL
#if GATEWAY_HW_ESTOP
  pinMode(PIN_BTN_ESTOP, INPUT_PULLUP);
#endif
  fanBegin(); // fan relay: AI auto mode, or manual / emergency stop from the web page
  Serial.printf("[gw] gas fan model enabled: GPIO%d relay active-%s, E-stop %s\n",
                PIN_FAN_RELAY, FAN_RELAY_ACTIVE_LOW ? "low" : "high",
                GATEWAY_HW_ESTOP ? "web + GPIO25" : "web only");
#endif
  nodesRegisterExpected(); // before nodeTask: dashboard shows 1/2, not 1/1, when a node is missing
  xTaskCreatePinnedToCore(watchdogTask, "swdt", 3072, nullptr, configMAX_PRIORITIES - 1, nullptr, 1);
  pinMode(PIN_LIGHT_AO, INPUT); // LDR A0, sampled by the web server loop
  flameBegin(); // flame task (prio 4) + DO edge interrupt
  xTaskCreatePinnedToCore(nodeTask,    "node",    4096, nullptr, 3, nullptr, 1);
  // cloud task on core 0 next to the Wi-Fi stack; it also starts ESP-NOW
  xTaskCreatePinnedToCore(cloudTask,   "cloud",  12288, nullptr, 1, nullptr, 0);
  xTaskCreatePinnedToCore(webDataTask, "webdata",12288, nullptr, 1, nullptr, 0);
}

void loop() {
  taskHeartbeat(HB_LOOP);
  webPoll();
  delay(5);
}
