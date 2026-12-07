// config.h - Sensor node settings (pins, timing). No secrets here.
// Maintainer: Tun (node firmware, out-01/out-02)
#pragma once

#ifndef NODE_ID
#define NODE_ID "out-01"
#endif
#ifndef SIM_EXTRA_NODES
#define SIM_EXTRA_NODES 0
#endif
#ifndef MOCK_SENSORS
#define MOCK_SENSORS 0 // 1 = fake PMS/DHT22/rain values (env node_out01_mock)
#endif
#define DEMO_FAN_TEST 0 // use physical sensor readings; set 1 only for fan demo

// ---- Pins (ESP32 DevKit v1) ----
#define PIN_DHT 18       // DHT22 DATA (GPIO18)
#define PIN_PMS_RX 16      // ESP32 RX2 <- PMS5003 TX
#define PIN_PMS_TX 17      // ESP32 TX2 -> PMS5003 RX
#define PIN_SMOKE_AO 34    // MQ-2 analog out through 10k/20k divider (5 V -> 3.3 V)
#define PIN_SOUND_AO 36    // KY-037 AO on VP (ADC1), sensor powered from 3V3
#define PIN_RAIN_AO 35     // rain module analog out (ADC1 only: ADC2 is blocked by radio)
#define PIN_LED 2          // on-board LED: blinks on every ACK

// Wi-Fi/ESP-NOW transmit power. 8.5 dBm reaches a gateway in the same room and
// draws much smaller current peaks than the 19.5 dBm default.
#ifndef NODE_TX_POWER
#define NODE_TX_POWER WIFI_POWER_8_5dBm
#endif

// ---- Timing ----
#define SEND_INTERVAL_MS 2000  // one reading every 2 s
#define ACK_TIMEOUT_MS 150     // wait this long for the gateway ACK
#define MAX_RETRIES 3          // re-send attempts per packet
#define FAILS_BEFORE_HOP 2     // failed packets before trying the next Wi-Fi channel

// ---- Sensors ----
#define SOUND_WINDOW_MS 50   // sample the mic this long; peak-to-peak = loudness
#define RAIN_WET_THRESHOLD 2500 // ADC below this = raining (calibrate with water)
#ifndef USE_RAIN
#define USE_RAIN 0              // rain module not fitted: skip GPIO35, send rain as unknown (no SF_RAIN)
#endif
#ifndef USE_PMS
#define USE_PMS 0               // PMS5003 not fitted: skip UART, send PM as unknown (no SF_PMS)
#endif
// Which sensors this board carries (set per env in platformio.ini).
// out-01: DHT22 + MQ gas. out-02: KY-037 sound.
#ifndef HAS_DHT
#define HAS_DHT 1
#endif
#ifndef HAS_MQ
#define HAS_MQ 1
#endif
#ifndef HAS_SOUND
#define HAS_SOUND 1
#endif
#define PMS_STALE_MS 30000     // PMS frame older than this = sensor fault
#define SMOKE_WARMUP_MS 60000   // MQ-2 heater needs time before readings are valid
#define SMOKE_THRESHOLD 1800    // ADC above this = smoke (calibrate: clean air vs. incense)

// ---- Node-side buffer (packets kept while gateway is unreachable) ----
#define BACKLOG_SIZE 100       // ~3 min of readings at 2 s if the gateway is unreachable
