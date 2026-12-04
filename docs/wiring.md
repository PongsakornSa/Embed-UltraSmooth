# Wiring

All boards: ESP32 DevKit v1 (30/38-pin). Sensors run on 3.3 V unless noted.
Fan and servo use their own supply; **connect all grounds together**.

## Sensor node

| Part | Part pin | ESP32 pin | Note |
|---|---|---|---|
| DHT22 | VCC / GND | 3V3 / GND | use a 3.3 V compatible module |
| | DATA | GPIO18 | bare sensor needs a 4.7–10 kΩ pull-up from DATA to 3V3 |
| KY-037 sound | VCC / GND | 3V3 / GND | |
| | AO | GPIO36 (VP) | ADC1 |
| MQ-2 / MQ-135 gas | VCC / GND | 5V (VIN) / GND | heater needs 5 V, warm-up ~1 min |
| | AO | GPIO34 **via divider** | AO -> 10 k -> GPIO34 -> 20 k -> GND (5 V -> 3.3 V max). **Never connect AO directly** |

PMS5003 (GPIO16/17) and the rain module (GPIO35) are not fitted: `USE_PMS 0` and
`USE_RAIN 0` in `node/include/config.h`. Set them to 1 if the parts come back.

## Gateway - used now (`GATEWAY_WEB_ONLY=1`)

| Part | Part pin | ESP32 pin | Note |
|---|---|---|---|
| Fan relay module | IN | GPIO18 | default input is active-low |
| Fan relay module | VCC / GND | 5V (VIN) / GND | do not power the relay coil from an ESP32 GPIO |
| Relay contacts | COM / NO | in series with fan + | 12 V + to COM, NO to fan +, fan - to supply -; NC unused |
| Flame sensor | VCC / GND | 3V3 / GND | |
| | DO | GPIO27 | interrupt, LOW = flame |
| | AO | GPIO39 (VN) | ADC1, lower = stronger IR |
| LDR light module | VCC / GND | **3V3** / GND | never 5 V: A0 would exceed the ADC input |
| | A0 | GPIO35 | ADC1; D0 not used |

The emergency stop and fan on/off/auto buttons are on the gateway web page. No
physical button is needed (`GATEWAY_HW_ESTOP 0`); set it to 1 to also read a
button on GPIO25.

## Gateway - only with `GATEWAY_WEB_ONLY=0`

GPIO27 is shared by the presence sensor and the flame DO: move one of them first.

| Part | Part pin | ESP32 pin | Note |
|---|---|---|---|
| SCD40 | VDD / GND | 3V3 / GND | I2C addr 0x62 |
| SHT31 | VIN / GND | 3V3 / GND | I2C addr 0x44 |
| BH1750 | VCC / GND | 3V3 / GND | I2C addr 0x23 (ADDR pin to GND) |
| OLED SSD1306 | VCC / GND | 3V3 / GND | I2C addr 0x3C |
| all I2C | SDA / SCL | GPIO21 / GPIO22 | one shared bus |
| PIR or LD2410 | OUT | GPIO27 | HIGH = person |
| Button AC | one leg | GPIO32 | other leg to GND (internal pull-up) |
| Button window | one leg | GPIO33 | other leg to GND |
| Button E-stop | one leg | GPIO25 | other leg to GND |
| Limit switch OPEN | COM / NO | GPIO26 / GND | pressed when window fully open |
| Limit switch CLOSED | COM / NO | GPIO14 / GND | pressed when window fully closed |
| Servo MG996R | signal | GPIO19 | power from 5 V buck, **not** from the ESP32 |

## Power

```
12 V 2 A adapter ──┬── relay COM/NO ── 12 V fan
                   └── LM2596 buck (set to 5.0 V) ──┬── servo V+
                                                     └── ESP32 VIN
GND of adapter, buck, relay module, servo and ESP32 all tied together
```

- Put a 470-1000 uF capacitor across the servo supply (servo start current).
- Set `FAN_RELAY_ACTIVE_LOW` in `gateway/include/config.h` to match the relay module.
- The relay contacts must be rated for the fan's startup current; a DC motor fan can
  draw several times its running current when it starts.

## Receiver/web-server configuration

The current gateway role has no locally connected sensor/window tasks; the fan relay
is controlled from the NETPIE-fed model.
Connect MQ-135 AO to **node GPIO34** with a divider that keeps the ESP32 input at
or below 3.3 V, plus a common GND and the module's required heater supply.
The node's existing analog `smoke_raw` field carries this reading over ESP-NOW.
The gateway selects `MQ135_NODE_ID` (default `out-01`) and publishes to NETPIE.
The web server reads NETPIE Shadow back through HTTPS REST and exposes those
cloud values, their age and source status at `/api/status` and `/`.
