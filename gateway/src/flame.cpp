// flame.cpp - Flame sensor on the gateway (E2: interrupt-driven I/O).
//
// The module's DO line changes when IR from a flame crosses its pot threshold.
// The ISR does the minimum: it only notifies flameTask. The task debounces DO,
// samples AO (strength), updates shared state and raises the alert. Without an
// edge the task still wakes every FLAME_PERIOD_MS so AO keeps flowing to the cloud.
#include "app.h"

static TaskHandle_t hFlameTask = nullptr;

static void IRAM_ATTR isrFlame() {
  BaseType_t woken = pdFALSE;
  if (hFlameTask) vTaskNotifyGiveFromISR(hFlameTask, &woken);
  if (woken) portYIELD_FROM_ISR();
}

static bool readFlameDo() {
  int level = digitalRead(PIN_FLAME_DO);
  return FLAME_DO_ACTIVE_LOW ? level == LOW : level == HIGH;
}

static uint16_t readFlameAo() {
  uint32_t sum = 0;
  for (int i = 0; i < 8; i++) sum += analogRead(PIN_FLAME_AO);
  return sum / 8;
}

void flameTask(void *) {
  uint32_t lastLogMs = 0;
  // One alert per fire: a flickering flame toggles DO many times (B1: 14 edges in 1 min).
  // The alarm re-arms only after DO has stayed clear for FLAME_REARM_MS.
  bool alarmed = false;
  uint32_t clearSinceMs = millis();
  for (;;) {
    bool edge = ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(FLAME_PERIOD_MS)) > 0;
    if (edge) vTaskDelay(pdMS_TO_TICKS(FLAME_DEBOUNCE_MS)); // let the comparator settle

    bool detected = readFlameDo();
    uint16_t raw = readFlameAo();
    bool changed;
    uint32_t events;
    {
      Lock l;
      // First sample counts as a change when it already sees flame, so a fire
      // present at boot still raises the alert (no prior "clear" edge exists).
      changed = g.flame.valid ? detected != g.flame.detected : detected;
      if (changed) {
        g.flame.lastChangeMs = millis();
        if (detected) g.flame.events++;
      }
      g.flame.detected = detected;
      g.flame.raw = raw;
      g.flame.valid = true;
      events = g.flame.events;
    }

    if (changed) {
      Serial.printf("[flame] %s (AO=%u, events=%lu)\n", detected ? "FLAME DETECTED" : "clear", raw,
                    (unsigned long)events);
      if (detected && !alarmed) {
        alarmed = true;
        raiseAlert("flame", "Flame sensor triggered at the gateway (AO=%u)", raw);
      }
      if (!detected) clearSinceMs = millis();
    }
    if (alarmed && !detected && millis() - clearSinceMs >= FLAME_REARM_MS) {
      alarmed = false;
      Serial.println("[flame] clear, alarm re-armed");
    }
    if (millis() - lastLogMs >= 10000) {
      lastLogMs = millis();
      Serial.printf("[flame] AO=%u DO=%s\n", raw, detected ? "FLAME" : "clear");
    }
  }
}

void flameBegin() {
  // Pull-up: an unplugged/loose DO wire reads HIGH = "no flame" instead of
  // floating LOW and raising false flame alarms. The module still drives it LOW.
  pinMode(PIN_FLAME_DO, INPUT_PULLUP);
  pinMode(PIN_FLAME_AO, INPUT);
  //                   function    name    stack  arg  prio  handle       core
  xTaskCreatePinnedToCore(flameTask, "flame", 3072, nullptr, 4, &hFlameTask, 1);
  attachInterrupt(digitalPinToInterrupt(PIN_FLAME_DO), isrFlame, CHANGE);
  Serial.printf("[gw] flame sensor: DO GPIO%d (interrupt), AO GPIO%d\n", PIN_FLAME_DO, PIN_FLAME_AO);
}
