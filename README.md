# Smart Classroom - Embedded Systems Final Project 2026

Smart classroom that measures air quality and room conditions and runs the "air
conditioner" (a 12 V fan behind a relay in this prototype). In the current
`GATEWAY_WEB_ONLY=1` build, a trained on-device model switches the fan from
temperature, humidity and gas (MQ-135 Rs/R0). The gateway's web page can override
it (auto / on / off) and has a latched emergency stop.

```
 [Node out-01]                          [Gateway]                                [Cloud]
  DHT22    temp/RH      --ESP-NOW-->     Flame sensor (DO interrupt + AO)         NETPIE (MQTT/TLS)
  MQ-2/MQ-135 gas       <---ACK---       LDR light (GPIO35)               --->    shadow + feed (storage)
                                         on-device gas-fan model                  Discord alerts + readings
 [Node out-02]                           Fan "AC" (relay GPIO18)
  KY-037   sound        --ESP-NOW-->     web page: fan auto/on/off + E-stop,
                        <---ACK---       all nodes online/offline
```

Full diagram and data flow: [docs/system_diagram.md](docs/system_diagram.md).

PMS5003 and the rain sensor are no longer fitted (`USE_PMS 0`, `USE_RAIN 0` in
`node/include/config.h`). The SCD40/SHT31/BH1750/PIR, OLED, window servo, limit
switches and physical buttons are only used with `GATEWAY_WEB_ONLY=0`.

## Folder layout

| Path | What |
|---|---|
| `common/include/protocol.h` | node <-> gateway message format |
| `common/include/drivers/` | **our own** drivers: DHT22 single-wire (used by the node), plus SHT31, SCD4x, BH1750 (I2C), PMS5003 (UART) from the earlier hardware |
| `node/` | PlatformIO project, sensor node firmware |
| `gateway/` | PlatformIO project, gateway firmware |
| `ai/train_model.py` | trains the AC-prediction model, writes `gateway/include/ac_model.h` |
| `ai/serial_logger.py` | records the gateway's training data from USB serial |
| `dashboard/` | our own web dashboard (live values, history charts, control buttons) |
| `docs/` | wiring, message format, cloud/dashboard setup, test plan |

## Quick start

1. Install VS Code + PlatformIO (or `pip install platformio`).
2. Copy `gateway/include/secrets.example.h` to `gateway/include/secrets.h` and fill in
   Wi-Fi, NETPIE and Telegram values ([docs/cloud_setup.md](docs/cloud_setup.md)).
   `secrets.h` is git-ignored - never commit it.
3. Wire the boards ([docs/wiring.md](docs/wiring.md)).
4. Flash:
   ```
   cd gateway && pio run -t upload && pio device monitor
   cd node    && pio run -e node_out01 -t upload && pio device monitor
   ```
   ```
   cd node    && pio run -e node_out02 -t upload     # second board: KY-037 AO on GPIO36 (VP), VCC 3V3
   ```
   `node_out01` carries DHT22 + MQ (`HAS_SOUND=0`); `node_out02` carries only the KY-037
   (`HAS_DHT=0 HAS_MQ=0`). The gateway takes `sound_raw` from `SOUND_NODE_ID` (`out-02`).
   `node_out01_sim` = real node that also sends two simulated nodes (`sim-02`, `sim-03`).
   Power each node from a good USB cable: a thin or charge-only cable browned out `out-02`
   on a power bank. Nodes transmit at 8.5 dBm (`NODE_TX_POWER`) to keep current peaks low.
5. Local ESP32 dashboard: connect your phone/computer to the same Wi-Fi as the
   gateway and open the address printed as `[web] http://<IP>/` in Serial Monitor.
   The board serves the page itself on port 80, with no external assets or NETPIE
   keys in the browser. It shows MQ-135 ADC read back from NETPIE Shadow, sensor availability, connection
   and device status, refreshing every 5 seconds. `GET /api/status` returns JSON;
   unavailable sensor measurements are `null`. The page controls the fan:
   `POST /api/fan` with `mode=auto|on|off`, and `POST /api/estop` with
   `action=stop|reset` (the stop is saved in flash, so a reboot keeps it; reset
   returns the fan to AI auto). These endpoints have no password: anyone on the
   same Wi-Fi can use them. The LDR on gateway GPIO35 is shown as relative
   brightness (`light_raw`, `light_pct`), not lux. Network client isolation on
   some hotspots can prevent access between devices.
   The default `GATEWAY_WEB_ONLY=1` role receives ESP-NOW and serves HTTP; local
   sensor, OLED, control, AI and actuator tasks are disabled. NETPIE forwarding
   remains enabled. MQ-135 is connected to GPIO34 on the **node**, not the gateway.
   Existing protocol v2 `smoke_raw` is interpreted as MQ-135 raw ADC for
   `MQ135_NODE_ID` (`out-01`, configurable in `gateway/include/config.h`). The node
   must run `node_out01` with real readings. Mock mode cannot provide real MQ-135
   measurements. The data flow is node -> ESP-NOW -> gateway -> MQTT/TLS -> NETPIE -> HTTPS REST
   -> board web server -> browser. The board reads NETPIE every 5 seconds; all
   sensor values in `/api/status` come from that response, never directly from
   local ESP-NOW state. Keys stay on the board. An unavailable API or stale
   shadow clears current readings to null. A warm-up flag is shown separately
   from ADC counts.
   The page also queries NETPIE Feed for 1/6/24-hour MQ-135 history. Enable Feed
   and create an enabled Number Datatag with Attr `mq135_raw` to start recording.
   The shared chart also prepares temperature, light, sound and flame fields;
   raw history preserves recorded peaks and can be downloaded as CSV.
6. Later updates over Wi-Fi (OTA). The PC or phone must be on the same Wi-Fi as the boards.
   - PlatformIO: put `upload_flags = --auth=<OTA_PASSWORD>` (and the board IP as `upload_port`)
     under `[env:gateway_ota]` / `[env:node_out01_ota]` / `[env:node_out02_ota]` in the git-ignored `platformio_local.ini`, then
     `pio run -e gateway_ota -t upload` or `pio run -e node_out01_ota -t upload`.
   - Browser (gateway only): open `http://<gateway-ip>/update`, log in as `admin` / `OTA_PASSWORD`,
     upload `gateway/.pio/build/gateway/firmware.bin`. The fan is held off during the upload;
     a failed upload keeps the old firmware (inactive OTA slot).

The node finds the gateway by itself: it hops Wi-Fi channels until the gateway
ACKs (the gateway's ESP-NOW channel follows its hotspot channel).

## AI workflow

1. Run the gateway in the classroom and record data:
   `python ai/serial_logger.py COM5` (one row per minute; every manual "AC on"
   press is a label).
2. Train and export: `python ai/train_model.py ai/data/*.csv`
   (add `--synthetic` while real data is still small). It prints test-set
   precision/recall and rewrites `gateway/include/ac_model.h`.
3. Re-flash the gateway (USB or OTA).

The current `ac_model.h` was trained on **synthetic data only** (bootstrap) -
retrain on real logs before the demo.

## Requirement mapping

| Item | Where |
|---|---|
| M1 sensors (5 types fitted) | node `out-01`: DHT22 (temp/RH), MQ-2/MQ-135 gas; node `out-02`: KY-037 sound; gateway: flame, LDR light. PMS5003 and rain removed |
| M2 actuator | fan (12 V DC motor via relay, GPIO18) - `gateway/src/actuators.cpp`; window servo only with `GATEWAY_WEB_ONLY=0` |
| M3 node -> gateway | ESP-NOW + ACK - `node/src/main.cpp`, `gateway/src/espnow_link.cpp` |
| M4 AI closed loop | gas-fan model (`gateway/include/gas_fan_model.h`) in `web.cpp` switches the relay at prob >= 0.40 |
| M5 cloud + dashboard | NETPIE shadow/feed - `gateway/src/cloud.cpp`; web dashboard - `dashboard/` |
| M6 notification | Discord webhooks - alerts channel + 1-minute readings channel - `cloud.cpp` `raiseAlert()` |
| M7 safety | latched web E-stop (kept across reboots), fan off on stale inputs, relay off at boot, fan held off during OTA, 12 V only |
| M8 Git | this repo; every member commits their own part |
| Scalability | 2 physical nodes (`out-01`, `out-02`) on one gateway; `node_id` in every packet, up to 6 nodes; dashboard panel "โหนดทั้งหมด" lists every node with online/offline, values, rx/gaps (`GET /api/status` `node_list`) |
| E1 RTOS | 7 tasks, queues, mutex, task notifications - `gateway/include/app.h` |
| E2 ISR | flame sensor DO edge interrupt - `gateway/src/flame.cpp` (buttons/limit switches in `inputs.cpp` with `GATEWAY_WEB_ONLY=0`) |
| E4 reliable comm | ACK/retry + node backlog + gateway LittleFS buffer |
| E5 security | MQTT over TLS + credentials, secrets git-ignored |
| E6 OTA | ArduinoOTA on gateway and nodes (`gateway_ota`, `node_out01_ota`, `node_out02_ota`) + password-protected browser upload at `/update` |
| E7 on-device AI | MLP inference on the ESP32 - `gateway/src/ai.cpp` |
| E8 own drivers | `common/include/drivers/dht22.h`: DHT22 single-wire timing, 40-bit decode, checksum (no library) |

## Known limitations

- The fan stands in for a real air conditioner; a real deployment would send the
  AC's IR remote code instead (IR does not count as an actuator, the window does).
- Telegram HTTPS uses encryption without certificate pinning (`setInsecure`).
- If the internet drops, the gas-fan AI switches from the NETPIE shadow to the node's latest
  ESP-NOW packet in RAM, so the fan keeps working offline (`[gas-fan] input source` in the log).
- Buffered records are re-published to the shadow, so right after a reconnect the
  dashboard may briefly show older values (use `ts`).

## AI tools declaration

Firmware skeleton, drivers and scripts were drafted with Claude Code (Anthropic) and
reviewed/modified by the team. Each member must be able to explain their own part.
