"""Field-test metrics for the Smart Classroom project (test plan section IV).

1) Record both boards' serial output with PC timestamps (run for the field test):
     python tools/metrics.py log --gw COM5 --node COM3 --hours 24
   Files go to progress/metrics/<start>_gateway.log and _node.log. Ctrl+C stops early.
   Opening the port resets the board; that first boot is not counted as a reboot.

   Boards on a power bank (no USB)? Record from NETPIE instead; the PC only needs internet:
     python tools/metrics.py cloud --hours 24
   Polls the gateway's shadow every 10 s into progress/metrics/<start>_cloud.jsonl.

2) Summarise one or more recordings into a Markdown table (mean / min / max):
     python tools/metrics.py summary progress/metrics/<start>_gateway.log progress/metrics/<start>_node.log
     python tools/metrics.py summary progress/metrics/<start>_cloud.jsonl

Metrics:
  PDR             node: deliveryPDR / linkPDR from [stats]; gateway: rx / (rx + gaps)
  Latency         end-to-end sensor -> dashboard (cloud mode, e2e_latency_ms), ESP-NOW ACK round trip (node [stats] rtt), cloud latency
                  (gateway publish -> NETPIE shadow -> REST read back, [metrics] cloud_latency_ms)
  Uptime          gateway Wi-Fi / MQTT connected time %, reboots, log coverage
  Sensor health   DHT22 checksum-valid reads %, min free heap
Only pyserial is needed: pip install pyserial
"""
import argparse
import datetime as dt
import os
import re
import statistics
import sys
import threading
import time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
OUT_DIR = os.path.join(ROOT, "progress", "metrics")


# ------------------------------------------------------------------ logging
def record(port, path, stop_at, stop_event):
    import serial  # pyserial

    with serial.Serial(port, 115200, timeout=1) as ser, open(path, "a", encoding="utf-8") as out:
        while time.time() < stop_at and not stop_event.is_set():
            try:
                raw = ser.readline()
            except serial.SerialException as exc:  # USB unplugged: note it and retry
                out.write(f"{dt.datetime.now().isoformat(timespec='seconds')} [logger] {exc}\n")
                out.flush()
                time.sleep(2)
                continue
            line = raw.decode(errors="ignore").rstrip()
            if line:
                out.write(f"{dt.datetime.now().isoformat(timespec='milliseconds')} {line}\n")
                out.flush()


def cmd_log(args):
    os.makedirs(OUT_DIR, exist_ok=True)
    stamp = dt.datetime.now().strftime("%Y%m%d_%H%M")
    stop_at = time.time() + args.hours * 3600
    stop = threading.Event()
    threads = []
    for port, name in ((args.gw, "gateway"), (args.node, "node")):
        if not port:
            continue
        path = os.path.join(OUT_DIR, f"{stamp}_{name}.log")
        print(f"recording {port} -> {path}")
        t = threading.Thread(target=record, args=(port, path, stop_at, stop), daemon=True)
        t.start()
        threads.append(t)
    try:
        while any(t.is_alive() for t in threads):
            time.sleep(1)
    except KeyboardInterrupt:
        stop.set()
    print("done")


# ------------------------------------------------------------------ summary
TS = re.compile(r"^(\d{4}-\d\d-\d\dT[\d:.]+) (.*)$")
KV = re.compile(r"(\w+)=([-\d.]+)%?")


def parse(path):
    for line in open(path, encoding="utf-8", errors="ignore"):
        m = TS.match(line.rstrip("\n"))
        if m:
            yield dt.datetime.fromisoformat(m.group(1)), m.group(2)


def mmm(values, fmt="{:.1f}"):
    if not values:
        return ("-", "-", "-", "0")
    return (fmt.format(statistics.fmean(values)), fmt.format(min(values)),
            fmt.format(max(values)), str(len(values)))


def cmd_summary(args):
    if all(p.endswith(".jsonl") for p in args.logs):
        for p in args.logs:
            summary_cloud(p)
        return
    rows = []
    first = last = None
    for path in args.logs:
        cloud_lat, wifi, mqtt, heap = [], [], [], []
        rtt_avg, deliv, link = [], [], []
        dht_ok = dht_bad = boots = 0
        gw_last = node_last = None
        for t, text in parse(path):
            first = t if first is None or t < first else first
            last = t if last is None or t > last else last
            kv = dict(KV.findall(text))
            if text.startswith("[metrics] cloud_latency_ms="):
                cloud_lat.append(float(kv["cloud_latency_ms"]))
            elif text.startswith("[metrics] up_s="):
                wifi.append(float(kv["wifi_pct"]))
                mqtt.append(float(kv["mqtt_pct"]))
                heap.append(float(kv["heap_min"]))
                gw_last = kv
            elif text.startswith("[stats]"):
                # "rtt(ms) avg=.." -> KV sees avg/min/max after the rtt label
                rtt_avg.append(float(kv.get("avg", 0)))
                deliv.append(float(kv.get("deliveryPDR", 0)))
                link.append(float(kv.get("linkPDR", 0)))
                node_last = kv
            elif "DHT22" in text and " OK " in text:
                dht_ok += 1
            elif "DHT22" in text and "MISSING" in text:
                dht_bad += 1
            elif "gateway booting" in text or "[node] booting" in text:
                boots += 1
        name = os.path.basename(path)
        if cloud_lat:
            rows.append(("Latency", "Cloud round trip (ms)", *mmm(cloud_lat, "{:.0f}"), name))
        if rtt_avg:
            rows.append(("Latency", "ESP-NOW ACK RTT, running avg (ms)", *mmm(rtt_avg), name))
            rows.append(("Latency", "ESP-NOW ACK RTT min / max over run (ms)",
                         "-", node_last.get("min", "-"), node_last.get("max", "-"), "1", name))
        if deliv:
            rows.append(("PDR", "Node delivery PDR (%)", *mmm(deliv), name))
            rows.append(("PDR", "Node link PDR, 1st try (%)", *mmm(link), name))
        if gw_last:
            rx, gaps = float(gw_last["rx"]), float(gw_last["gaps"])
            pdr = 100.0 * rx / (rx + gaps) if rx + gaps else 0.0
            rows.append(("PDR", f"Gateway rx/(rx+gaps) = {int(rx)}/{int(rx + gaps)} (%)",
                         f"{pdr:.2f}", "-", "-", "1", name))
            rows.append(("Uptime", "Wi-Fi connected (%)", *mmm(wifi, "{:.2f}"), name))
            rows.append(("Uptime", "MQTT/TLS connected (%)", *mmm(mqtt, "{:.2f}"), name))
            rows.append(("Robustness", "Min free heap (bytes)", *mmm(heap, "{:.0f}"), name))
            rows.append(("Robustness", "Publishes ok / failed / buffered / flushed",
                         f"{gw_last['pub_ok']}/{gw_last['pub_fail']}/{gw_last['buffered']}/{gw_last['flushed']}",
                         "-", "-", "1", name))
        if dht_ok + dht_bad:
            rows.append(("Sensors", "DHT22 valid reads (%)",
                         f"{100.0 * dht_ok / (dht_ok + dht_bad):.2f}", "-", "-", str(dht_ok + dht_bad), name))
        if boots > 1:
            rows.append(("Uptime", "Unexpected reboots (after first boot)", str(boots - 1), "-", "-", "1", name))
    if first:
        hours = (last - first).total_seconds() / 3600
        print(f"Recording {first:%Y-%m-%d %H:%M} -> {last:%Y-%m-%d %H:%M} ({hours:.2f} h)\n")
    print("| Group | Metric | Mean | Min | Max | Samples | Source |")
    print("|---|---|---|---|---|---|---|")
    for r in rows:
        print("| " + " | ".join(r) + " |")


# ------------------------------------------------------------------ cloud recording
def netpie_auth():
    text = open(os.path.join(ROOT, "gateway", "include", "secrets.h"), encoding="utf-8").read()
    get = lambda k: re.search(r'#define\s+' + k + r'\s+"([^"]*)"', text).group(1)
    return "Device " + get("NETPIE_CLIENT_ID") + ":" + get("NETPIE_TOKEN")


def cmd_cloud(args):
    import json
    import urllib.request

    os.makedirs(OUT_DIR, exist_ok=True)
    path = os.path.join(OUT_DIR, dt.datetime.now().strftime("%Y%m%d_%H%M") + "_cloud.jsonl")
    auth = netpie_auth()
    stop_at = time.time() + args.hours * 3600
    print(f"polling NETPIE shadow every {args.every}s -> {path} (Ctrl+C stops)")
    polls = errors = 0
    with open(path, "a", encoding="utf-8") as out:
        try:
            while time.time() < stop_at:
                t0 = time.time()
                rec = {"pc_ts": round(t0, 3)}
                try:
                    req = urllib.request.Request("https://api.netpie.io/v2/device/shadow/data",
                                                 headers={"Authorization": auth})
                    with urllib.request.urlopen(req, timeout=10) as resp:
                        data = json.load(resp).get("data", {})
                    data.pop("alerts", None)
                    rec["shadow"] = data
                except Exception as exc:  # PC internet down: recorded, not counted as system downtime
                    rec["error"] = str(exc)[:120]
                    errors += 1
                out.write(json.dumps(rec) + "\n")
                out.flush()
                polls += 1
                if polls % 60 == 0:
                    print(f"{dt.datetime.now():%H:%M} polls={polls} pc_errors={errors}", flush=True)
                time.sleep(max(0.0, args.every - (time.time() - t0)))
        except KeyboardInterrupt:
            pass
    print("done")


def summary_cloud(path):
    import json

    rows, fresh, stale = [], 0, 0
    lat, e2e, age, heap, heap_min = {}, {}, [], [], []
    temp, gas, light, sound = [], [], [], []
    segments = []  # one dict per gateway boot: last snapshot seen in that boot
    last_up = None
    first = last = None
    pc_err = 0
    flame_max = 0
    for line in open(path, encoding="utf-8"):
        rec = json.loads(line)
        t = rec["pc_ts"]
        first = t if first is None else first
        last = t
        d = rec.get("shadow")
        if d is None:
            pc_err += 1
            continue
        a = t - d.get("ts", 0)
        if a <= 20:
            fresh += 1  # gateway published within the last 20 s
        else:
            stale += 1
            continue
        age.append(a)
        boot = d.get("boots")  # NVS boot counter: changes only on a real reboot
        if last_up is None or boot != last_up:
            segments.append({})
        last_up = boot
        segments[-1] = d
        if "e2e_latency_ms" in d:
            e2e[(d.get("boots"), d.get("mq135_seq"))] = d["e2e_latency_ms"]  # one value per node packet
        if "cloud_latency_ms" in d:
            lat[d.get("pub_ms")] = d["cloud_latency_ms"]  # dedupe repeated reads of one snapshot
        heap.append(d.get("heap", 0))
        if "heap_min" in d:
            heap_min.append(d["heap_min"])
        if d.get("mq135_online") == 1:
            if isinstance(d.get("temperature_c"), (int, float)):
                temp.append(d["temperature_c"])
            if isinstance(d.get("mq135_raw"), (int, float)):
                gas.append(d["mq135_raw"])
            if isinstance(d.get("sound_raw"), (int, float)):
                sound.append(d["sound_raw"])
        if isinstance(d.get("light_pct"), (int, float)):
            light.append(d["light_pct"])
        flame_max = max(flame_max, d.get("flame_events", 0))

    hours = (last - first) / 3600 if first else 0
    print(f"Recording {dt.datetime.fromtimestamp(first):%Y-%m-%d %H:%M} -> "
          f"{dt.datetime.fromtimestamp(last):%Y-%m-%d %H:%M} ({hours:.2f} h), "
          f"{fresh + stale} polls, {pc_err} PC-side errors (not counted)\n")
    rx = sum(s.get("nodes", {}).get("out-01", {}).get("rx", 0) for s in segments)
    gaps = sum(s.get("nodes", {}).get("out-01", {}).get("gaps", 0) for s in segments)
    dup = sum(s.get("nodes", {}).get("out-01", {}).get("dup", 0) for s in segments)
    pub_ok = sum(s.get("pub_ok", 0) for s in segments)
    pub_fail = sum(s.get("pub_fail", 0) for s in segments)
    flushed = sum(s.get("flushed", 0) for s in segments)
    wifi = [float(s["wifi_pct"]) for s in segments if "wifi_pct" in s]
    mqtt = [float(s["mqtt_pct"]) for s in segments if "mqtt_pct" in s]
    total = fresh + stale
    rows.append(("Uptime", "System availability: fresh data in cloud (%)",
                 f"{100.0 * fresh / total:.2f}" if total else "-", "-", "-", str(total)))
    rows.append(("Uptime", "Gateway boots during run (1 = no reboot)", str(len(segments)), "-", "-", "1"))
    if wifi:
        rows.append(("Uptime", "Wi-Fi connected per boot (%)", *mmm(wifi, "{:.2f}")))
        rows.append(("Uptime", "MQTT/TLS connected per boot (%)", *mmm(mqtt, "{:.2f}")))
    rows.append(("PDR", f"Node out-01 rx/(rx+gaps) = {rx}/{rx + gaps} (%)",
                 f"{100.0 * rx / (rx + gaps):.2f}" if rx + gaps else "-", "-", "-", "1"))
    rows.append(("PDR", "Duplicate packets (ACK lost, re-sent)", str(dup), "-", "-", "1"))
    rows.append(("PDR", "Cloud publishes ok / failed / flushed from buffer", f"{pub_ok}/{pub_fail}/{flushed}", "-", "-", "1"))
    if e2e:
        rows.append(("Latency", "End-to-end: sensor -> ESP-NOW -> gateway -> NETPIE -> dashboard (ms)",
                     *mmm(list(e2e.values()), "{:.0f}")))
    if lat:
        rows.append(("Latency", "Cloud round trip: publish -> NETPIE -> read back (ms)", *mmm(list(lat.values()), "{:.0f}")))
    rows.append(("Latency", "Data age seen by PC: poll time - snapshot ts (s)", *mmm(age)))
    rows.append(("Robustness", "Free heap (bytes)", *mmm(heap, "{:.0f}")))
    if heap_min:
        rows.append(("Robustness", "Lowest free heap since boot (bytes)", *mmm(heap_min, "{:.0f}")))
    rows.append(("Sensors", "Temperature DHT22 (C)", *mmm(temp)))
    rows.append(("Sensors", "Gas MQ ADC", *mmm(gas, "{:.0f}")))
    rows.append(("Sensors", "Sound KY-037 p2p ADC", *mmm(sound, "{:.0f}")))
    rows.append(("Sensors", "Light LDR (%)", *mmm(light, "{:.0f}")))
    rows.append(("Sensors", "Flame events (max counter)", str(flame_max), "-", "-", "1"))
    print("| Group | Metric | Mean | Min | Max | Samples |")
    print("|---|---|---|---|---|---|")
    for r in rows:
        print("| " + " | ".join(r) + " |")


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest="cmd", required=True)
    lg = sub.add_parser("log")
    lg.add_argument("--gw", default="COM5")
    lg.add_argument("--node", default="COM3")
    lg.add_argument("--hours", type=float, default=24)
    cl = sub.add_parser("cloud")
    cl.add_argument("--hours", type=float, default=24)
    cl.add_argument("--every", type=float, default=10)
    sm = sub.add_parser("summary")
    sm.add_argument("logs", nargs="+")
    args = ap.parse_args()
    {"log": cmd_log, "cloud": cmd_cloud, "summary": cmd_summary}[args.cmd](args)


if __name__ == "__main__":
    sys.exit(main())
