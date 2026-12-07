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
| A5 | Web **AUTO**, then raise gas (alcohol or incense near the MQ, after warm-up) | AI p(on) rises above 0.40. After 3 agreeing evaluations (and at least 30 s since the last switch) the fan turns ON. Discord alerts "AI turned the fan ON" | PASS 2026-12-07 (manual, observed by the team) |
| A6 | Cover / light the LDR | Light % moves 0..100 within 1 s | PASS 2026-12-05: the card no longer freezes at 312 |
| A7 | Readings channel | One Discord message per minute with every value | PASS 2026-12-05: `[discord] HTTP 204` every 60 s |
| A8 | **Scalability:** power `out-01` and `out-02` together, open the dashboard | Panel "โหนดทั้งหมด" shows 2 / 2 online, each node with its own values and rx/gaps. `sound_raw` comes from `out-02` | PASS 2026-12-07: `node_list` = out-01 (temp/RH/gas) + out-02 (sound), both gaps 0. 04:11-04:16 on power banks: out-02 seq 10 -> 162, gaps 0 |
| A9 | Unplug one node for 3 min | That node turns offline after 2 min; the other keeps reporting | PASS 2026-12-07 15:44-15:49: out-02 unplugged; at 123 s silent the dashboard showed 1/2 (out-02 offline) and Discord got "Sensor node out-02 offline for 122 s"; out-01 kept reporting (age 0-1 s, rx kept counting, no gateway reboot). Plugged back: 2/2 within seconds, sound value back. First tries failed: all 3 boards shared one multi-port power bank, which cut every port when one cable was pulled (see C9). Fixed on the gateway side too: expected nodes listed from boot (shows 1/2, not 1/1, after a reboot), offline alert now sent in the web-only build, software watchdog |

## B. Edge cases

| # | Steps | Expected | Result |
|---|---|---|---|
| B1 | Lighter flame about 20 cm from the flame sensor | DO interrupt -> `flame` alert on Discord within 1 s, `flame_events` +1 || PASS (after fix) 2026-12-07. Run 1 (20:18): DO fired (AO 3800 -> 396, flame_events 0 -> 14 from flicker) and the alert was raised, but its single Discord POST failed and the alert was lost (`sent: false`; earlier gas alerts too). Cause: each Discord POST opens a new TLS session and the largest free heap block swings 4-35 KB while MQTT/REST TLS is busy. Fix: failed alerts are retried (fire every 2 s for about 1 min, others every 30 s x5), `flame` jumps the alert queue, `discord_last_code` and `heap_max_block` added to /api/status. Run 2 (20:34:37): AO 319, flame_events 0 -> 9, Discord got the alert in the same second as the first snapshot showing the flame (HTTP 204) |
| B2 | Flame sensor at power-up with no flame | No false "FLAME" at boot | PASS 2026-12-05, after the DO polarity fix (`FLAME_DO_ACTIVE_LOW 0`) |
| B3 | Press fan ON/OFF/AUTO quickly 10 times | No crash; the last command wins | PASS 2026-12-07 (manual, observed by the team) |
| B4 | Gas around the AI threshold (p about 0.40) | No relay chatter: 3-vote filter and at least 30 s between switches | PASS 2026-12-07 (manual, observed by the team) |
| B5 | Same alert repeats: flame held for a long time (flickering), then a new flame after it was clear for 10 s | No time cooldown. One Discord alert per fire however long it burns; a new fire (DO clear >= 10 s first) alerts again at once | PASS 2026-12-07 (old 15 min cooldown rule: 2nd flame at 20:38:41 sent nothing). Rule then changed to once per fire, re-armed after 10 s clear; deployed to the gateway, not re-run separately |

## C. Failure conditions

| # | Steps | Expected | Result |
|---|---|---|---|
| C1 | **Internet down:** turn mobile data off on the hotspot phone (Wi-Fi stays) for 5 min, then back on | Gateway logs `[gas-fan] input source: local ESP-NOW (cloud unavailable)` and AI keeps driving the fan. `pub_fail` and `buffered` rise. After reconnect `flushed` rises and alerts are delivered | PASS (after fixes). Run 1 PARTIAL 2026-12-07 17:35-17:40: mobile data off ~4 min. No reboot (`boots` 186), MQTT back by itself (disconnect noticed after ~175 s, under MQTT_REBOOT_MS), fan stayed under AI control, both nodes online, `pub_fail` 0 -> 35, then `flushed` 20 and buffer emptied. Gaps found: (1) NETPIE Feed shows a 245 s hole 17:35:33-17:39:38 because flushed snapshots are stamped with arrival time, not sample time; (2) 35 failed publishes but only 20 flushed, so some records are not reaching the buffer. Both fixed the same evening (buffer copied file-to-file, records stamped with sample time, MQTT keepalive 10 s) and verified in C2 run 2: 4 min outage, 27 records buffered, all reached the Feed at their own time, no hole |
| C2 | **Wi-Fi down:** turn the hotspot off for 5 min | ESP-NOW node -> gateway continues. Data buffered to LittleFS. After reconnect `MQTT connected (TLS)` and the buffer is flushed | PASS (after fixes). Run 1 PARTIAL 2026-12-07 ~18:05-18:17 (hotspot off, then restarted): gateway came back by itself (boot 201, MQTT up, 2/2 nodes) and records buffered before the drop reached the Feed at their sample time (new `timestamp` field: no hole there). Found: `boots` 187 -> 201 during the outage (14 reboots in a few minutes, cause unknown: our 3 min Wi-Fi reboot explains 1-2), and a Feed hole 18:13:10-18:16:26 (196 s). Added `reset_reason` + `reboot_why` to the shadow to explain it on the next run  Run 2 18:54-18:59: no data lost (27 records buffered, `flushed` 29 after reconnect) but 2 more reboots, `reset_reason` 6 = hardware task watchdog on the core 0 idle task (Wi-Fi reconnect + TLS + flush kept core 0 busy over 10 s). Fixed 19:01: idle0 no longer on the panic watchdog (our heartbeat/publish watchdog still covers hangs). Run 3 19:02-19:04 after the fix (short drop ~20 s): no reboot (`boots` 205), 1 record buffered and flushed, both nodes online. Feed check 18:53-19:05: the 4 min outage of run 2 has no hole (buffered records stored at sample time); only 32 s at each reboot and 15 s at run 3. The reboot-loop fix was checked on a short drop only |
| C3 | **Unplug a sensor:** DHT22 data wire off for 1 min | Node logs `DHT22 MISSING/no checksum`. Temp/RH go null. AI goes fail-safe (fan off in AUTO). Other sensors keep working. Recovers when re-plugged | PASS 2026-12-07 16:20-16:40 after a fix: first run the fan did not go off, because NETPIE merges shadow keys and kept the last `mq135_temp`/`mq135_rh`, so the AI kept using a stale reading. Gateway now sends explicit null when the DHT22 is missing. Re-test: shadow temp/RH null, `gas_fan_probability` null, fan off in AUTO, gas still reported; re-plugged: temp 28.8 C / RH 58.2 % back and the model running again within 5 s |
| C4 | **Unplug the node** for 3 min | Gateway marks `out-01` offline after 2 min. AI inputs are stale, so the fan is off (fail-safe) | PASS 2026-12-07 17:17-17:20: out-01 unplugged (on its own supply). Fan went off by fail-safe at ~45 s silence (age 42 s fan on, 47 s fan off), at 2 min the dashboard showed 1/2 and Discord got "Sensor node out-01 offline for 121 s"; re-plugged: back to 2/2 |
| C5 | **Power loss:** pull gateway USB/power, plug back | Boots with relay OFF and `boots` +1. Reconnects Wi-Fi/MQTT. Discord "Gateway online (boot #N)". A latched E-stop stays latched | PASS (2 runs). Run 1, 2026-12-07 05:10 (unplanned unplug during the field test): `boots` 171 -> 172, shadow fresh again at `uptime_s` 9, both nodes online, no logger gap > 20 s. PASS 2026-12-07 (planned): fan ON from web, E-stop pressed (fan off), gateway unplugged ~10 s and plugged back: after boot E-stop still latched (stored in NVS) and fan stayed off. Discord boot message not recorded |
| C6 | **Web E-stop** pressed, then reset | Fan off immediately, ON/AUTO ignored, survives a reboot. Reset -> back to AUTO | PASS 2026-12-07 (manual, observed by the team) |
| C7 | Restart the hotspot (channel may change) | Node hops channels and finds the gateway again (ACKs resume) | PASS 2026-12-07 18:36: hotspot off/on. Shadow paused ~16 s (18:36:28-18:36:44), 1 failed publish was buffered and flushed (`pub_fail` 1, `flushed` 1), no gateway reboot (`boots` 202), both nodes online with `gaps` 0, MQTT back by itself. The hotspot came back on the same channel, so the node channel hop was not exercised |
| C8 | **Weak supply:** node on a power bank with a thin / charge-only USB cable | Node keeps sending; if the supply sags, the boot log shows `reset reason 9 (BROWNOUT ...)` | FOUND 2026-12-07: out-02 sent 6-12 packets after each power-up, then stopped (red LED flickering, no ACKs). The same cable did not enumerate on the PC (charge-only/poor cable). Fixed by a proper cable and by lowering node TX power to 8.5 dBm (`NODE_TX_POWER`). After the fix: 100 % PDR on USB, 5 min continuous on a power bank, RTT avg 6.8 ms | 
| C9 | **Shared power bank:** gateway + both nodes on one multi-port power bank, pull one node's cable | Other boards keep running | PASS (after fix) 2026-12-07. First run: the power bank cut every port on unplug; all boards rebooted (`boots` 174 -> 177) and the gateway sometimes froze (red LED on, off Wi-Fi) until EN was pressed. Fix: the gateway gets its own supply, and the firmware reboots itself if a task is silent 90 s or Wi-Fi stays down 3 min (software watchdog). After the fix, unplugging a node left the gateway and the other node running (A9, C4). Note: one shared power bank still cuts all ports when a cable is pulled or its charger is plugged in (boots 172 and 207 in the 24 h run) |

## D. OTA and security (E5, E6)

| # | Steps | Expected | Result |
|---|---|---|---|
| D1 | `pio run -e gateway_ota -t upload` (PC on the same hotspot) | `Result: OK`, gateway reboots into the new firmware | PASS 2026-12-06 |
| D2 | `pio run -e node_out01_ota -t upload` | `Result: OK` | PASS 2026-12-06 |
| D3 | Browser `http://<gateway-ip>/update`, upload `firmware.bin` | `[ota] web upload OK, 1210560 bytes` and reboot | PASS 2026-12-06 |
| D4 | `/update` without a password or with a wrong one | HTTP 401, nothing flashed | PASS 2026-12-06: 401 / 401, correct password 200 |
| D5 | Upload a truncated / wrong file on `/update` | `OTA failed`, old firmware keeps running, fan hold released | PASS 2026-12-07 ~18:45: the page only accepts `.bin` (a `.txt` cannot be picked). A 21-byte text file renamed `.bin` and a firmware cut to 400 KB both gave "OTA failed: Could Not Activate The Firmware"; the gateway kept running the old firmware (`boots` 202, MQTT up, 2/2 nodes, fan still AUTO) |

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
- **Robustness seen during the run:** 4 short NETPIE REST read failures. Each time the AI switched to `input source: local ESP-NOW (cloud unavailable)` and back within 2-4 s, so the fan was never forced off. This is evidence for C1; the full 5-minute internet-off test was run later and passed (see C1).

**24 h run (2026-12-06 20:50 -> 2026-12-07 21:24, 24.6 h):** `tools/metrics.py cloud` polled the NETPIE shadow every 10 s from the PC (files `progress/metrics/20261206_2050_cloud.jsonl` and `20261207_0424_cloud.jsonl`; the PC logger was off 02:40-04:24, so 22.8 h were recorded, 8 135 polls). The failure tests (A9, C1-C7, C9, D5), firmware flashing and OTA all ran during this window, so it is a "system in use" run, not an idle one.

| Metric | Whole run (22.8 h recorded) | Unattended window 05:12-14:57 (9.8 h, no one touching it) |
|---|---|---|
| System availability: fresh data in cloud | 94.5 % (5.8 h part) / 94.8 % (17 h part) | **99.89 %** (3 501 polls) |
| Gateway reboots | 32 (see below) | **0** |
| Wi-Fi / MQTT connected | mean 94.9 % / 94.7 % per boot (min 5.2 % = boot during the hotspot-off tests) | **100 % / 100 %** |
| Node -> gateway PDR, out-01 rx/(rx+gaps) | 100 % (9 972/9 972 and 30 778/30 778), 4 duplicates (ACK lost, resent) | 100 % (17 607/17 607), 0 duplicates |
| Cloud publishes ok / failed / flushed from buffer | 3 884/0/22 and 11 946/74/171 | 6 946/1/1 |
| End-to-end latency sensor -> ESP-NOW -> gateway -> NETPIE -> dashboard | mean 2.2-2.5 s, min 0.13 s, max 50 s (max = reconnect after an outage test) | mean **2.16 s**, min 0.13 s, max 11.1 s (3 492 samples) |
| Cloud round trip publish -> NETPIE -> read back | mean 1.2-1.5 s, min 0.10 s, max 48 s | mean 1.13 s, min 0.10 s, max 9.1 s |
| Lowest free heap | 45 292 bytes | - |

Reboots during the run (boot counter 150 -> 208): almost all are deliberate. They are USB flashing and OTA of new firmware during development (night of 6-7 Dec and 15:00-16:40), unplug/power-loss tests on the shared power bank (A9, C5, C9: every board reboots), the reset button, and the C2 reboot storm (boots 187-201, `reset_reason` 6, task WDT on the core 0 idle task, fixed the same evening). Boot 172 (05:10) and boot 207 (20:32) happened when the charger was plugged into the power bank: the bank cuts its output for a moment while it switches to pass-through charging. Boot 207 reported `reset_reason` 4 (panic) rather than brownout, so the supply dip probably crashed the CPU before the brownout detector tripped. Both recovered by themselves within about 15 s. After the C2 fix (boot 202 on) no reboot came from the firmware itself.
The run is split into two files: `20261206_2050_cloud.jsonl` (20:50-02:40) and `20261207_0424_cloud.jsonl` (from 04:24). The first logger froze at 02:40 (console window paused) and was restarted hidden; NETPIE Feed still holds the 02:40-04:24 data (one point per 5 s).
Events during the run: OTA of all boards on 2026-12-07 01:13-01:15 (multi-node update), gateway moved between USB and power bank 01:30-02:45 (`boots` 152 -> 171, each a deliberate re-plug or reset), out-02 supply problem (C8).
Note on the "stale" samples around 01:17-01:33: the gateway's `uptime_s` kept counting in the shadow, so the gateway was running; the logger's REST reads returned old shadow data. Do not count that window as gateway downtime.

**AI quality (2026-12-07):** dataset `exambarier_thermal_gas_combined.csv`, 35 360 rows (fan_on=1: 17 225 = 48.7 %, fan_on=0: 18 135). Features: temperature_c, humidity_rh, gas_rs_r0. Logistic regression, threshold 0.40.

| Evaluation | Accuracy | Precision | Recall | Balanced acc. | TP / FP / FN / TN |
|---|---|---|---|---|---|
| Time split 80/20 (train first 80 %, test last 20 % = 7 072 rows) | 0.669 | 0.750 | 0.530 | 0.672 | 1919 / 639 / 1703 / 2811 |
| Random split 80/20, 3 seeds | 0.642-0.646 | - | - | 0.645-0.648 | - |
| Firmware weights (`gas_fan_model.h`, trained on all rows) on all rows | 0.646 | 0.610 | 0.760 | 0.649 | 13083 / 8366 / 4142 / 9769 |
| Baseline: always OFF (holdout) | 0.488 | - | 0 | 0.500 | - |
| Baseline: gas only, Rs/R0 < 0.71 (best threshold on train) | 0.635 | - | - | - | - |

Reading: the model beats always-off by about 18 points and the gas-only rule by about 3 points. Temperature and humidity add a little. About 65 % accuracy means the labels are noisy for these 3 features, so the firmware does not switch on one prediction: it needs 3 agreeing evaluations and 30 s between switches (B4), and turns the fan off when inputs are stale for 45 s (C4). The 0.40 threshold favours recall (0.76 on all rows): a missed fan-on is worse than an extra one. Reproduce with `python ai/train_gas_fan_model.py <dataset.csv>` (note: it also rewrites `gateway/include/gas_fan_model.h`).

