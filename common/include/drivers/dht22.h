// dht22.h - Own single-wire driver for the DHT22 / AM2302 (E8).
//
// Protocol (AM2302 datasheet):
//   1. host pulls DATA low >= 1 ms (start), then releases it (pull-up -> high)
//   2. sensor answers: ~80 us low, ~80 us high
//   3. 40 data bits, MSB first. Each bit = ~50 us low, then high for
//      ~26-28 us ("0") or ~70 us ("1"). We classify by the high-pulse width.
//   4. bytes: RH hi, RH lo, T hi, T lo, checksum = (sum of the 4 bytes) & 0xFF
//      RH = word / 10 %, T = (word & 0x7FFF) / 10 C, bit 15 = negative.
// The 40-bit read (~5 ms) runs with interrupts off on this core so Wi-Fi
// interrupts cannot stretch a pulse and corrupt a bit. The sensor may only be
// read every 2 s; faster calls return the cached result.
#pragma once
#include <Arduino.h>

class Dht22 {
 public:
  explicit Dht22(uint8_t pin) : pin_(pin) {}

  void begin() {
    pinMode(pin_, INPUT_PULLUP);
    lastReadMs_ = millis() - MIN_INTERVAL_MS; // allow an immediate first read
  }

  // Returns true when temperature/humidity hold a checksum-valid reading.
  bool read(float &tempC, float &rh) {
    const uint32_t now = millis();
    if (now - lastReadMs_ >= MIN_INTERVAL_MS) {
      lastReadMs_ = now;
      lastOk_ = sample();
      if (!lastOk_) ++errors_;
    }
    tempC = tempC_;
    rh = rh_;
    return lastOk_;
  }

  uint32_t errors() const { return errors_; }
  const char *lastError() const { return lastError_; }

 private:
  static constexpr uint32_t MIN_INTERVAL_MS = 2000;
  static constexpr uint32_t TIMEOUT_US = 100; // no DHT22 phase lasts longer
  static constexpr uint32_t ONE_THRESHOLD_US = 48; // "0" ~27 us, "1" ~70 us

  // Width (us) of the current level on the pin, or UINT32_MAX on timeout.
  uint32_t levelWidth(int level) {
    const uint32_t start = micros();
    while (digitalRead(pin_) == level) {
      if (micros() - start > TIMEOUT_US) return UINT32_MAX;
    }
    return micros() - start;
  }

  bool sample() {
    uint8_t data[5] = {0};

    // Start signal: hold low 1.1 ms, then release to the pull-up.
    pinMode(pin_, OUTPUT);
    digitalWrite(pin_, LOW);
    delayMicroseconds(1100);

    bool ok = true;
    portENTER_CRITICAL(&mux_);
    pinMode(pin_, INPUT_PULLUP);
    delayMicroseconds(40);
    // Sensor response: (rest of our pull-up high), low ~80 us, high ~80 us.
    if (levelWidth(HIGH) == UINT32_MAX || levelWidth(LOW) == UINT32_MAX || levelWidth(HIGH) == UINT32_MAX) {
      ok = false;
      lastError_ = "no response";
    }
    for (int i = 0; ok && i < 40; ++i) {
      const uint32_t low = levelWidth(LOW);
      const uint32_t high = levelWidth(HIGH);
      if (low == UINT32_MAX || high == UINT32_MAX) {
        ok = false;
        lastError_ = "bit timeout";
        break;
      }
      data[i / 8] <<= 1;
      if (high > ONE_THRESHOLD_US) data[i / 8] |= 1;
    }
    portEXIT_CRITICAL(&mux_);
    if (!ok) return false;

    if ((uint8_t)(data[0] + data[1] + data[2] + data[3]) != data[4]) {
      lastError_ = "checksum";
      return false;
    }
    const float rh = ((data[0] << 8) | data[1]) / 10.0f;
    float t = (((data[2] & 0x7F) << 8) | data[3]) / 10.0f;
    if (data[2] & 0x80) t = -t;
    if (rh > 100.0f || t < -40.0f || t > 80.0f) {
      lastError_ = "out of range";
      return false;
    }
    rh_ = rh;
    tempC_ = t;
    lastError_ = "ok";
    return true;
  }

  uint8_t pin_;
  portMUX_TYPE mux_ = portMUX_INITIALIZER_UNLOCKED;
  uint32_t lastReadMs_ = 0;
  bool lastOk_ = false;
  float tempC_ = NAN, rh_ = NAN;
  uint32_t errors_ = 0;
  const char *lastError_ = "not read";
};
