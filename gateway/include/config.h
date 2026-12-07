// config.h - Gateway settings (pins, thresholds, timing). No secrets here:
// Wi-Fi / NETPIE / Telegram credentials live in secrets.h (git-ignored).
#pragma once

#define GW_HOSTNAME "smart-classroom-gw"

// Receiver/web-server role: no local sensor reads or actuator control.
#ifndef GATEWAY_WEB_ONLY
#define GATEWAY_WEB_ONLY 1
#endif
#define GATEWAY_GAS_FAN_CONTROL 1 // trained model drives only PIN_FAN_PWM; fail-safe off on stale inputs
#define SOUND_NODE_ID "out-02" // KY-037 lives on the second physical node
#define MQ135_NODE_ID "out-01" // existing protocol v2 smoke_raw carries this node's MQ-135 ADC
#define MQ135_STALE_MS 30000UL

// ---- Pins (ESP32 DevKit v1) ----
#define PIN_I2C_SDA 21        // SCD40, SHT31, BH1750, OLED share this bus
#define PIN_I2C_SCL 22
#define PIN_PRESENCE 27       // PIR / LD2410 OUT (HIGH = person detected)
#define PIN_BTN_AC 32         // manual AC (fan) toggle, to GND, internal pull-up
#define PIN_BTN_WINDOW 33     // manual window toggle, to GND
#define PIN_BTN_ESTOP 25      // emergency stop, to GND
#define GATEWAY_HW_ESTOP 0    // 0 = E-stop lives on the web page only; 1 = also read PIN_BTN_ESTOP
#define PIN_LIMIT_OPEN 26     // window fully-open limit switch, to GND
#define PIN_LIMIT_CLOSED 14   // window fully-closed limit switch, to GND
#define PIN_FAN_RELAY 18      // relay module IN for the fan
#define PIN_FAN_PWM PIN_FAN_RELAY // legacy name; output is binary when using a relay
#define FAN_RELAY_ACTIVE_LOW 0 // this module is active-high (relay LED on when IN is HIGH)
#define PIN_SERVO 19          // window servo signal
#define PIN_LED_STATUS 2      // on-board LED: solid = cloud OK, blink = offline
// Flame sensor module (3V3). DO shares GPIO27 with PIN_PRESENCE, which is only
// used when GATEWAY_WEB_ONLY is 0 - pick another pin before re-enabling that mode.
#define PIN_FLAME_DO 27       // digital out -> GPIO interrupt (E2), polarity: FLAME_DO_ACTIVE_LOW
#define PIN_FLAME_AO 39       // analog out on VN (ADC1), lower = stronger IR
#define FLAME_DO_ACTIVE_LOW 0 // this module drives DO HIGH on flame (DO LED off + LOW = no flame)
// LDR light module (VCC from 3V3, never 5V). D0 is not used.
#define PIN_LIGHT_AO 35       // A0 -> ADC1 (ADC2 is blocked while Wi-Fi runs)
#define LIGHT_INVERT 1        // most LDR modules: brighter light = lower voltage
#define FLAME_PERIOD_MS 1000  // AO sampled at least this often even without an edge
#define FLAME_DEBOUNCE_MS 50
#define FLAME_REARM_MS 10000 // a new flame alert only after DO stayed clear this long (flicker = one fire)

// ---- LEDC (PWM) channels: different timers so frequencies do not clash ----
#define LEDC_CH_SERVO 0       // timer 0, 50 Hz
#define LEDC_CH_FAN 2         // timer 1, 25 kHz

// ---- Window servo ----
#define SERVO_MIN_US 500
#define SERVO_MAX_US 2500
#define WINDOW_ANGLE_CLOSED 0
#define WINDOW_ANGLE_OPEN 90
#define WINDOW_STEP_DEG 2         // degrees per step
#define WINDOW_STEP_MS 25         // ms per step (smooth, slow motion)
#define WINDOW_MOVE_TIMEOUT_MS 6000 // safety: stop if a move takes longer

// ---- Fan ("AC") ----
#define FAN_MIN_PCT 40            // below this most 12 V fans stall
#define FAN_TEMP_LOW 26.0f        // fan speed ramps from FAN_MIN_PCT at this temp...
#define FAN_TEMP_HIGH 32.0f       // ...to 100 % at this temp

// ---- Decision thresholds ----
#define PM25_BAD 37.5f            // ug/m3, Thai PCD "starts to affect health"
#define PM25_GOOD 25.0f           // hysteresis: reopen only below this
#define CO2_HIGH 1000             // ppm, open window / ventilate
#define CO2_OK 800                // ppm, hysteresis
#define CO2_ALERT 1500            // ppm, Telegram alert
#define TEMP_RULE_AC_ON 30.0f     // fallback rule if AI unavailable
#define FREE_COOL_MIN_IN 27.0f    // open window for cooling if inside >= this...
#define FREE_COOL_DELTA 1.5f      // ...and outside is at least this much cooler
#define AI_ON_THRESHOLD 0.70f     // probability -> pre-cool (turn AC on)

// ---- Timing ----
#define MANUAL_HOLD_MS (30UL * 60 * 1000)   // manual command beats automation for 30 min
#define OCCUPANCY_HOLD_MS (5UL * 60 * 1000) // room "occupied" for 5 min after last motion
#define EMPTY_AC_OFF_MS (10UL * 60 * 1000)  // AC off after 10 min empty
#define NODE_OFFLINE_MS (2UL * 60 * 1000)   // node silent this long = offline
#define SENSOR_PERIOD_MS 5000
#define PUBLISH_PERIOD_MS 5000  // publish the latest snapshot every 5 s
#define WEB_SHADOW_POLL_MS 2000 // read NETPIE shadow every 2 s
#define WEB_RAM_HISTORY_SLOTS 180 // 15 min of 5 s snapshots kept in RAM for the dashboard (~5 KB)
#define WEB_TLS_MIN_BLOCK 20000 // skip dashboard HTTPS reads below this largest free block (TLS needs ~16 KB in one piece)
// Node -> gateway one-way ESP-NOW time, = half the ACK round trip measured by the
// node ([stats] rtt avg 6.6-7.4 ms on 2026-12-06). Added to the sensor -> dashboard latency.
#define ESPNOW_ONEWAY_MS 4
#define METRICS_PERIOD_MS 60000UL // [metrics] serial line for the test plan
#define AI_PERIOD_MS 60000
#define LOG_PERIOD_MS 60000                 // Serial LOG line (AI training data)
#define ALERT_RETRY_MS 30000UL // failed Discord alert: retry every 30 s ...
#define ALERT_RETRIES 5       // ... up to 5 more times, then drop it
#define ALERT_RETRY_URGENT_MS 2000UL // fire alert: retry every 2 s ...
#define ALERT_RETRIES_URGENT 30      // ... for about 1 min
#define DEBOUNCE_MS 60

// ---- Cloud (NETPIE 2020) ----
#define MQTT_HOST "mqtt.netpie.io"
#define MQTT_PORT_TLS 8883
#define TOPIC_SHADOW "@shadow/data/update"
#define TOPIC_CMD "@msg/cmd"
#define TOPIC_EVENT "@msg/event"
#define TOPIC_ALERT "@msg/alert"

// ---- Store-and-forward buffer (LittleFS) ----
#define BUFFER_FILE "/buffer.jsonl"
#define BUFFER_TMP_FILE "/buffer.tmp" // rest of the buffer while flushing
#define BUFFER_MAX_BYTES (256 * 1024)
#define BUFFER_FLUSH_PER_LOOP 20

#define MAX_NODES 6
// Nodes the gateway expects. They are listed from boot (offline until heard), so the
// dashboard shows 1/2 when one is missing instead of only counting nodes heard since boot.
#ifndef EXPECTED_NODES
#define EXPECTED_NODES {"out-01", "out-02"}
#endif
// Software watchdog: cloud/node/web task silent this long = stuck, reboot the board.
// Longer than the slowest blocking call (TLS connect, Discord post, OTA chunk).
#define TASK_STALL_MS 90000UL
#define WIFI_REBOOT_MS (3UL * 60 * 1000) // Wi-Fi not back after this long = reboot
#define MQTT_REBOOT_MS (3UL * 60 * 1000) // Wi-Fi up but MQTT down this long = reboot
#define HEALTH_REBOOT_MS (5UL * 60 * 1000) // no snapshot reached NETPIE this long, any cause = reboot
#define USE_OLED 1
