# Test plan

Hardware under test (Dec 2026):

- **Node `out-01`:** DHT22 (own driver) and MQ-2/MQ-135 gas, sending over ESP-NOW with ACK.
- **Node `out-02`** (second physical board, from 2026-12-07): KY-037 sound on GPIO36.
- **Gateway:** flame sensor (DO interrupt + AO), LDR light, and a fan relay controlled by the AI, web buttons and the web E-stop. It talks to NETPIE (MQTT/TLS), Discord (two webhooks), and serves a web dashboard and the `/update` OTA page.

Record a **Result** for every row: the date, pass/fail, the numbers and the log line seen.
"TODO" means the test has not been run yet.

How to watch: `pio device monitor` on COM5 (gateway) and COM3 (node), the web page at `http://<gateway-ip>/`, and the Discord channels.

## A. Normal use

| # | Steps | Expected | Result |
|---|---|---|---|
| A1 | Power node and gateway, open the dashboard | Node log shows `DHT22 OK`. Gateway shows `[espnow] new node out-01` and `NETPIE shadow read OK HTTP=200`. Cards update | PASS 2026-12-06: DHT22 30.0 C / 65.4 %, MQ raw ~1350, sound p2p 64-112, seq 1..17 with no gaps |
| A2 | All 5 sensor types report | temp/RH, gas ADC, sound, flame AO, LDR % are all non-null on the web and in Discord | PASS 2026-12-05: all 5 checked over serial. Discord readings message lists all of them |
| A3 | Web fan **ON** button | Relay LED and fan on within 1 s, mode `on` | PASS 2026-12-05, after the active-high polarity fix |
| A4 | Web fan **OFF** button | Relay off, mode `off` | PASS 2026-12-05 |
| A5 | Web **AUTO**, then raise gas (alcohol or incense near the MQ, after warm-up) | AI p(on) rises above 0.40. After 3 agreeing evaluations (and at least 30 s since the last switch) the fan turns ON. Discord alerts "AI turned the fan ON" | TODO |
| A6 | Cover / light the LDR | Light % moves 0..100 within 1 s | PASS 2026-12-05: the card no longer freezes at 312 |
| A7 | Readings channel | One Discord message per minute with every value | PASS 2026-12-05: `[discord] HTTP 204` every 60 s |
| A8 | **Scalability:** power `out-01` and `out-02` together, open the dashboard | Panel "โหนดทั้งหมด" shows 2 / 2 online, each node with its own values and rx/gaps. `sound_raw` comes from `out-02` | PASS 2026-12-07: `node_list` = out-01 (temp/RH/gas) + out-02 (sound), both gaps 0. 04:11-04:16 on power banks: out-02 seq 10 -> 162, gaps 0 |
| A9 | Unplug one node for 3 min | That node turns offline after 2 min; the other keeps reporting | PASS 2026-12-07 15:44-15:49: out-02 unplugged; at 123 s silent the dashboard showed 1/2 (out-02 offline) and Discord got "Sensor node out-02 offline for 122 s"; out-01 kept reporting (age 0-1 s, rx kept counting, no gateway reboot). Plugged back: 2/2 within seconds, sound value back. First tries failed: all 3 boards shared one multi-port power bank, which cut every port when one cable was pulled (see C9). Fixed on the gateway side too: expected nodes listed from boot (shows 1/2, not 1/1, after a reboot), offline alert now sent in the web-only build, software watchdog |

## B. Edge cases

| # | Steps | Expected | Result |
|---|---|---|---|
| B1 | Lighter flame about 20 cm from the flame sensor | DO interrupt -> `flame` alert on Discord within 1 s, `flame_events` +1 | TODO |
| B2 | Flame sensor at power-up with no flame | No false "FLAME" at boot | PASS 2026-12-05, after the DO polarity fix (`FLAME_DO_ACTIVE_LOW 0`) |
| B3 | Press fan ON/OFF/AUTO quickly 10 times | No crash; the last command wins | TODO |
| B4 | Gas around the AI threshold (p about 0.40) | No relay chatter: 3-vote filter and at least 30 s between switches | TODO |
| B5 | Same alert repeats | Discord receives it at most once per 15 min per key (cooldown) | TODO |

## C. Failure conditions

| # | Steps | Expected | Result |
|---|---|---|---|
| C1 | **Internet down:** turn mobile data off on the hotspot phone (Wi-Fi stays) for 5 min, then back on | Gateway logs `[gas-fan] input source: local ESP-NOW (cloud unavailable)` and AI keeps driving the fan. `pub_fail` and `buffered` rise. After reconnect `flushed` rises and alerts are delivered | TODO |
| C2 | **Wi-Fi down:** turn the hotspot off for 5 min | ESP-NOW node -> gateway continues. Data buffered to LittleFS. After reconnect `MQTT connected (TLS)` and the buffer is flushed | TODO |
| C3 | **Unplug a sensor:** DHT22 data wire off for 1 min | Node logs `DHT22 MISSING/no checksum`. Temp/RH go null. AI goes fail-safe (fan off in AUTO). Other sensors keep working. Recovers when re-plugged | TODO |
| C4 | **Unplug the node** for 3 min | Gateway marks `out-01` offline after 2 min. AI inputs are stale, so the fan is off (fail-safe) | TODO |
| C5 | **Power loss:** pull gateway USB/power, plug back | Boots with relay OFF and `boots` +1. Reconnects Wi-Fi/MQTT. Discord "Gateway online (boot #N)". A latched E-stop stays latched | PARTIAL 2026-12-07 05:10 (unplanned unplug during the field test): `boots` 171 -> 172, shadow fresh again at `uptime_s` 9, both nodes online, no logger gap > 20 s. PASS 2026-12-07 (planned): fan ON from web, E-stop pressed (fan off), gateway unplugged ~10 s and plugged back: after boot E-stop still latched (stored in NVS) and fan stayed off. Discord boot message not recorded |
| C6 | **Web E-stop** pressed, then reset | Fan off immediately, ON/AUTO ignored, survives a reboot. Reset -> back to AUTO | TODO |
| C7 | Restart the hotspot (channel may change) | Node hops channels and finds the gateway again (ACKs resume) | TODO |
| C8 | **Weak supply:** node on a power bank with a thin / charge-only USB cable | Node keeps sending; if the supply sags, the boot log shows `reset reason 9 (BROWNOUT ...)` | FOUND 2026-12-07: out-02 sent 6-12 packets after each power-up, then stopped (red LED flickering, no ACKs). The same cable did not enumerate on the PC (charge-only/poor cable). Fixed by a proper cable and by lowering node TX power to 8.5 dBm (`NODE_TX_POWER`). After the fix: 100 % PDR on USB, 5 min continuous on a power bank, RTT avg 6.8 ms | 
| C9 | **Shared power bank:** gateway + both nodes on one multi-port power bank, pull one node's cable | Other boards keep running | FOUND 2026-12-07: the power bank cut every port on unplug; all boards rebooted (`boots` 174 -> 177) and the gateway sometimes froze (red LED on, off Wi-Fi) until EN was pressed. Fix: gateway gets its own supply (PC/charger); firmware now reboots itself if a task is silent 90 s (esp_timer heartbeat check) or Wi-Fi stays down 3 min |

## D. OTA and security (E5, E6)

| # | Steps | Expected | Result |
|---|---|---|---|
| D1 | `pio run -e gateway_ota -t upload` (PC on the same hotspot) | `Result: OK`, gateway reboots into the new firmware | PASS 2026-12-06 |
| D2 | `pio run -e node_out01_ota -t upload` | `Result: OK` | PASS 2026-12-06 |
| D3 | Browser `http://<gateway-ip>/update`, upload `firmware.bin` | `[ota] web upload OK, 1210560 bytes` and reboot | PASS 2026-12-06 |
| D4 | `/update` without a password or with a wrong one | HTTP 401, nothing flashed | PASS 2026-12-06: 401 / 401, correct password 200 |
| D5 | Upload a truncated / wrong file on `/update` | `OTA failed`, old firmware keeps running, fan hold released | TODO |

## E. Field test and metrics (24 h)

1. Run `python tools/metrics.py log --gw COM5 --node COM3 --hours 24`.
2. Run `python tools/metrics.py summary progress/metrics/<start>_gateway.log progress/metrics/<start>_node.log`.
3. Paste the table below.

| Metric | Source |
|---|---|
| Packet delivery ratio (node delivery PDR, first-try link PDR, gateway rx/(rx+gaps)) | node `[stats]`, gateway `[metrics]` |
| Latency: ESP-NOW ACK round trip, cloud round trip (publish -> NETPIE -> read back) | node `[stats] rtt`, gateway `[metrics] cloud_latency_ms` |
| Uptime: Wi-Fi %, MQTT/TLS %, unexpected reboots | gateway `[metrics]`, boot lines |
| Sensor health: DHT22 valid reads %, min free heap | node log, gateway `[metrics] heap_min` |
| AI quality: holdout accuracy / precision / recall | `python ai/train_gas_fan_model.py <dataset.csv>` |

### Results

**Short run 2026-12-06 19:17-19:32 (15 min, 449 packets)**: this is a sample run, not the 24 h test. Raw logs are in `progress/metrics/` on the test PC (git-ignored because of their size).

| Group | Metric | Mean | Min | Max | Samples |
|---|---|---|---|---|---|
| PDR | Node delivery PDR (%) | 100.0 | 100.0 | 100.0 | 15 |
| PDR | Node link PDR, first try (%) | 100.0 | 100.0 | 100.0 | 15 |
| PDR | Gateway rx/(rx+gaps) = 419/419 (%) | 100.00 | - | - | 1 |
| Latency | ESP-NOW ACK round trip (ms) | 7.4 | 6 | 28 | 449 pkts |
| Latency | Cloud round trip: publish -> NETPIE -> read back (ms) | 1095 | 114 | 4379 | 175 |
| Uptime | Wi-Fi connected (%), cumulative since boot | 99.57 | 98.17 | 99.87 | 14 |
| Uptime | MQTT/TLS connected (%), cumulative since boot | 99.55 | 98.08 | 99.86 | 14 |
| Robustness | Publishes ok / failed / buffered | 165 / 0 / 0 | - | - | 1 |
| Robustness | Min free heap (bytes) | 66956 | - | - | 14 |
| Sensors | DHT22 checksum-valid reads (%) | 98.89 | - | - | 449 |
| Alerts | Discord posts HTTP 204 | 17 / 17 | - | - | 17 |

Notes:
- The uptime minimum (about 98 %) is the first minute after boot, while Wi-Fi/MQTT are still connecting.
- The cloud latency includes up to 2 s of shadow polling (`WEB_SHADOW_POLL_MS`).
- **Bug found by this test and fixed:** the first run (18:58-19:13) had only 7/16 Discord posts succeed (`SSL - Memory allocation failed`). The cause was a Discord HTTPS handshake running at the same time as a NETPIE REST handshake, next to the always-open MQTT/TLS link. A TLS mutex (`TlsLock`, `gateway/include/app.h`) now serialises HTTPS sessions. Min free heap went from 55 720 to 66 956 bytes and posts went to 17/17.
- **Robustness seen during the run:** 4 short NETPIE REST read failures. Each time the AI switched to `input source: local ESP-NOW (cloud unavailable)` and back within 2-4 s, so the fan was never forced off. This is evidence for C1; the full 5-minute internet-off test is still TODO.

**24 h run:** TODO: paste the `tools/metrics.py summary` table here.
The run is split into two files: `20261206_2050_cloud.jsonl` (20:50-02:40) and `20261207_0424_cloud.jsonl` (from 04:24). The first logger froze at 02:40 (console window paused) and was restarted hidden; NETPIE Feed still holds the 02:40-04:24 data (one point per 5 s).
Events during the run: OTA of all boards on 2026-12-07 01:13-01:15 (multi-node update), gateway moved between USB and power bank 01:30-02:45 (`boots` 152 -> 171, each a deliberate re-plug or reset), out-02 supply problem (C8).
Note on the "stale" samples around 01:17-01:33: the gateway's `uptime_s` kept counting in the shadow, so the gateway was running; the logger's REST reads returned old shadow data. Do not count that window as gateway downtime.

**AI quality:** TODO. The dataset the model was trained on (35 360 rows) is not on this PC. Run `python ai/train_gas_fan_model.py <dataset.csv>` and paste the `holdout accuracy / precision / recall` line.

