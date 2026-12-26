"""Hold-still drift check: does the camera stay put while the firmware holds an angle?"""
import sys, os, time
_HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, _HERE)
sys.path.insert(0, os.path.join(_HERE, "..", "firmware"))
sys.path.insert(0, os.environ.get("PYLIBS", os.path.join(_HERE, "..", "pylibs")))
import cv2, numpy as np
from pico_lib import Pico
from step_response import prep, shift, flush

p = Pico()
p.set_limits(12, 168, 22, 158)
p.set_invert(True)
cap = cv2.VideoCapture(0, cv2.CAP_DSHOW)
cap.set(cv2.CAP_PROP_FRAME_WIDTH, 640)
cap.set(cv2.CAP_PROP_FRAME_HEIGHT, 480)
flush(cap, 8)

for pose in ((90, 35), (90, 65)):
    p.goto(pose[0], pose[1], 60, 200)
    p.wait_done(8000)
    time.sleep(1.0)
    flush(cap, 4)
    p.trace_reset()
    prev = None
    dxs, dys = [], []
    t0 = time.time()
    while time.time() - t0 < 12.0:
        ok, f = cap.read()
        if not ok:
            continue
        g, _ = prep(f)
        if prev is not None:
            dx, dy, r = shift(prev, g)
            if r > 0.5:
                dxs.append(dx)
                dys.append(dy)
        prev = g
    tr = p.trace()
    cps = [r[1] for r in tr]
    cts = [r[2] for r in tr]
    print("pose %s: %d frames  net drift dx=%+.2f px dy=%+.2f px  max |shift| %.2f px  "
          "trace pan range %.4f deg  tilt range %.4f deg"
          % (pose, len(dxs), sum(dxs), sum(dys),
             max(max(abs(v) for v in dxs), max(abs(v) for v in dys)),
             max(cps) - min(cps), max(cts) - min(cts)))
p.goto(90, 35, 60, 200)
p.wait_done(8000)
p.close()
cap.release()
