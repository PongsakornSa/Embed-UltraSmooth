# System diagram

GitHub renders the Mermaid diagrams below. For the report or slides, paste them into
<https://mermaid.live> and export PNG/SVG.

## Architecture

```mermaid
flowchart LR
  subgraph N1["Node out-01 (ESP32)"]
    DHT["DHT22<br/>temp / RH<br/>own driver, GPIO18"]
    MQ["MQ-2 / MQ-135<br/>gas ADC, GPIO34"]
  end
  subgraph N2["Node out-02 (ESP32)"]
    KY["KY-037<br/>sound p2p, GPIO36"]
  end
  subgraph GW["Gateway (ESP32, FreeRTOS)"]
    RX["ESP-NOW rx + ACK<br/>node table, PDR"]
    FL["Flame sensor<br/>DO interrupt GPIO27 + AO GPIO39"]
    LDR["LDR light<br/>GPIO35"]
    AI["Gas-fan model<br/>logistic regression, p >= 0.40"]
    FAN["Relay GPIO18<br/>12 V fan"]
    WEB["Web server :80<br/>dashboard, /api, /update OTA"]
    BUF["LittleFS buffer<br/>store-and-forward"]
  end
  subgraph CLOUD["Internet"]
    NP["NETPIE<br/>MQTT/TLS shadow + Feed"]
    DC["Discord<br/>alerts + readings"]
  end
  USER["Phone / PC browser<br/>same Wi-Fi"]

  DHT --> N1
  MQ --> N1
  KY --> N2
  N1 -- "ESP-NOW SensorPacket" --> RX
  N2 -- "ESP-NOW SensorPacket" --> RX
  RX -- "AckPacket" --> N1
  RX -- "AckPacket" --> N2
  RX --> AI
  FL --> AI
  AI --> FAN
  RX --> BUF --> NP
  FL --> NP
  LDR --> NP
  NP -- "REST shadow / Feed history" --> WEB
  WEB --> USER
  USER -- "fan auto/on/off, E-stop" --> WEB --> FAN
  GW -- "HTTPS webhook" --> DC
```

## Data path of one reading

```mermaid
sequenceDiagram
  participant N as Node
  participant G as Gateway
  participant P as NETPIE
  participant B as Browser
  N->>G: SensorPacket (node_id, seq, flags, values) over ESP-NOW
  G-->>N: AckPacket (node_id, seq), ~7 ms round trip
  Note over N: no ACK in 150 ms: retry up to 3 times, then keep in backlog (100)
  G->>P: shadow update over MQTT/TLS (every 5 s)
  Note over G: MQTT down: record kept in LittleFS, flushed on reconnect
  P-->>P: Feed datatags store each field (5 s points)
  B->>G: GET /api/status every 5 s
  G->>P: HTTPS REST read of the shadow
  G-->>B: JSON with values, node_list, fan state, alerts
```

## Who does what

| Part | Runs on | Code |
|---|---|---|
| Sensor reading, ACK/retry, backlog, channel hop, OTA | node | `node/src/main.cpp`, `common/include/drivers/dht22.h` |
| Packet format | both | `common/include/protocol.h`, [message_format.md](message_format.md) |
| ESP-NOW receive, node table | gateway | `gateway/src/espnow_link.cpp` |
| NETPIE publish, buffer, Discord, metrics | gateway | `gateway/src/cloud.cpp` |
| Flame interrupt | gateway | `gateway/src/flame.cpp` |
| AI fan control, web dashboard, browser OTA | gateway | `gateway/src/web.cpp`, `gateway/include/web_page.h`, `gateway/include/gas_fan_model.h` |
| Field-test logger and summary | PC | `tools/metrics.py` |
