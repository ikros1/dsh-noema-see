import sys, os, time
_HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, _HERE)
sys.path.insert(0, os.path.join(_HERE, "..", "firmware"))
sys.path.insert(0, os.environ.get("PYLIBS", os.path.join(_HERE, "..", "pylibs")))
try:
    sys.stdout.reconfigure(encoding="utf-8", errors="replace")
except Exception:
    pass
import cv2
import numpy as np
from pico_lib import Pico

pico = Pico()
cap = cv2.VideoCapture(0, cv2.CAP_DSHOW)
cap.set(cv2.CAP_PROP_FRAME_WIDTH, 640)
cap.set(cv2.CAP_PROP_FRAME_HEIGHT, 480)
for _ in range(6):
    cap.read()


def grab():
    f = None
    for _ in range(3):
        ok, f = cap.read()
    g = cv2.cvtColor(f, cv2.COLOR_BGR2GRAY)
    return cv2.resize(g, (160, 120)).astype(np.int16)


pico.set_limits(0, 180, 0, 180)
print("start", pico.cur())

TH = 3.0
found = {}
for axis, sign in (("pan", -1), ("pan", 1), ("tilt", -1), ("tilt", 1)):
    prev = grab()
    limit = None
    low = 0
    p, t = pico.cur()
    start = p if axis == "pan" else t
    pos = start
    for i in range(40):
        p, t = pico.cur()
        if axis == "pan":
            pico.goto(p + sign * 3.0, t, 35, 160)
        else:
            pico.goto(p, t + sign * 3.0, 35, 160)
        pico.wait_done(2000)
        time.sleep(0.1)
        cur = grab()
        d = float(np.mean(np.abs(prev - cur)))
        prev = cur
        p, t = pico.cur()
        pos = p if axis == "pan" else t
        print("  %s%+d step%02d pos=%6.1f diff=%5.2f" % (axis, sign, i, pos, d))
        if d < TH:
            low += 1
        else:
            low = 0
            limit = pos
        if low >= 2 or (sign < 0 and pos <= 0.5) or (sign > 0 and pos >= 179.5):
            break
    found[(axis, sign)] = limit if limit is not None else pos
    print("   => %s%+d limit ~ %s" % (axis, sign, found[(axis, sign)]))
    p, t = pico.cur()
    if axis == "pan":
        pico.goto(p - sign * 5.0, t, 40, 160)
    else:
        pico.goto(p, t - sign * 5.0, 40, 160)
    time.sleep(0.25)

print("\n=== raw limits ===")
for k, v in found.items():
    print("  %s%+d : %.1f" % (k[0], k[1], v))

pan_lo = found[("pan", -1)] + 3
pan_hi = found[("pan", 1)] - 3
tilt_lo = found[("tilt", -1)] + 3
tilt_hi = found[("tilt", 1)] - 3
pico.set_limits(pan_lo, pan_hi, tilt_lo, tilt_hi)
print("SAFE: pan %.0f..%.0f  tilt %.0f..%.0f" % (pan_lo, pan_hi, tilt_lo, tilt_hi))
pico.close()
cap.release()
