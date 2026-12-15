#!/usr/bin/env python3
"""Phone-side anti-lost: find the glasses by their advertising signal.

The glasses advertise as TGOS-P4 while the BLE service application is running (and, as measured, they keep
advertising even when another application takes the screen). This script watches that advertisement and reports when
the glasses are out of range or silent.

Measured on the board: RSSI readings arrive about once a second between -38 and -50 dBm at desk distance, steady
enough to threshold. The alert conditions are: no advertisement for GONE_S seconds, or RSSI below THRESHOLD.

    python find_glasses.py 30

Why RSSI and not something better: the ESP32-C5 is a Bluetooth 5.3 part, so direction finding needs an antenna array
the board does not have, and Channel Sounding is 5.4. Proximity by signal strength is what the requirement needs -
"has the phone been left behind" - and nothing more.
"""

import asyncio, sys, time
from bleak import BleakScanner

TARGET_NAME = "TGOS"
THRESHOLD = -80          # dBm
GONE_S = 8.0             # seconds without hearing it = left behind
SAMPLE_S = 1.0


async def main(seconds=30):
    last = {"rssi": None, "t": 0.0, "addr": None}
    alerts = []

    def cb(dev, adv):
        name = dev.name or (adv.local_name or "")
        if TARGET_NAME in (name or "").upper():
            last["rssi"] = adv.rssi
            last["t"] = time.time()
            last["addr"] = dev.address

    print("扫描眼镜（%.0f 秒，阈值 %d dBm，失联 %.0f 秒告警）…" % (seconds, THRESHOLD, GONE_S))
    sc = BleakScanner(detection_callback=cb)
    await sc.start()
    t0 = time.time()
    while time.time() - t0 < seconds:
        await asyncio.sleep(SAMPLE_S)
        now = time.time()
        if last["t"] == 0:
            print("  %5.1fs  未发现" % (now - t0))
            continue
        age = now - last["t"]
        state = "OK"
        if age > GONE_S:
            state = "LEFT BEHIND(失联)"
        elif last["rssi"] < THRESHOLD:
            state = "LEFT BEHIND(信号弱)"
        print("  %5.1fs  rssi=%4d dBm  距上次 %4.1fs  %s" % (now - t0, last["rssi"], age, state))
        if state.startswith("LEFT") and state not in alerts:
            alerts.append(state)
    await sc.stop()
    return alerts


if __name__ == "__main__":
    secs = int(sys.argv[1]) if len(sys.argv) > 1 else 30
    a = asyncio.run(main(secs))
    print("告警种类:", a or "无")
