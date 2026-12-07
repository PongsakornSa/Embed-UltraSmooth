// Gateway - Smart Classroom
// Creates shared state, queues and the FreeRTOS tasks. All work happens in tasks;
// loop() serves the local web dashboard independently of blocking cloud I/O.
#include <Arduino.h>
#include <Wire.h>
#include <LittleFS.h>
#include <Preferences.h>
#include <esp_task_wdt.h>
#include <esp_timer.h>
#include "app.h"

Shared g;
SemaphoreHandle_t gMutex, gTlsMutex;
QueueHandle_t qEvents, qIsr, qPackets, qAlerts;
TaskHandle_t hWindowTask;

static volatile uint32_t heartbeatMs[HB_COUNT];
static const char *const kHeartbeatName[HB_COUNT] = {"cloud", "node", "webdata", "loop"};

void taskHeartbeat(HeartbeatId id) { heartbeatMs[id] = millis(); }

// Runs every 1 s in the esp_timer task, not in loop(), so a stuck loop task is caught too.
// A task stuck in a network call or after a supply dip used to leave the gateway frozen
// until someone replugged it; now it reboots by itself.
static void watchdogCheck(void *) {
  const uint32_t now = millis();
  for (int i = 0; i < HB_COUNT; i++) {
    const uint32_t last = heartbeatMs[i];
    if (last == 0 || now - last <= TASK_STALL_MS) continue; // 0 = task not started yet
    Serial.printf("[wdt] task %s silent for %lu s, rebooting\n", kHeartbeatName[i],
                  (unsigned long)((now - last) / 1000));
    Serial.flush();
    esp_restart();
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
  {
    const esp_timer_create_args_t args = {.callback = watchdogCheck, .arg = nullptr,
                                          .dispatch_method = ESP_TIMER_TASK, .name = "swdt"};
    esp_timer_handle_t t;
    if (esp_timer_create(&args, &t) == ESP_OK) esp_timer_start_periodic(t, 1000000); // 1 s
  }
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
