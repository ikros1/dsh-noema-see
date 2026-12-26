"""Mechanical deadband / backlash probe for the pan servo (2026-11-15).

At pan 60/tilt 35 (level, textured view) it commands +-2/3/4/5/8/12 deg steps and
measures the resulting frame shift with phase correlation on a 240x320 image.
Result on this gimbal: 2 deg does not move the camera at all, 3 deg moves it, i.e.
a ~2.5 deg mechanical deadband (MG90S deadband + gear backlash).  Matters for the PD
follow loop: corrections below ~2.5 deg are silently swallowed.

Run with the camera and the Pico connected:  python scripts/deadband_probe.py
"""
import sys, os, time
_HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(_HERE, "..", "firmware"))
sys.path.insert(0, os.environ.get("PYLIBS", os.path.join(_HERE, "..", "pylibs")))
import cv2, numpy as np
from pico_lib import Pico

ROT = cv2.ROTATE_90_CLOCKWISE
p = Pico()
p.set_limits(12, 168, 22, 158)
p.set_invert(True)
cap = cv2.VideoCapture(0, cv2.CAP_DSHOW)
cap.set(cv2.CAP_PROP_FRAME_WIDTH, 640)
cap.set(cv2.CAP_PROP_FRAME_HEIGHT, 480)
for _ in range(8):
    cap.read()


def prep(f):
    g = cv2.rotate(f, ROT)
    g = cv2.cvtColor(g, cv2.COLOR_BGR2GRAY)
    g = cv2.resize(g, (240, 320), interpolation=cv2.INTER_AREA)
    g = cv2.Laplacian(g, cv2.CV_32F)
    return g * cv2.createHanningWindow((240, 320), cv2.CV_32F)


def grab_med(n=5):
    fs = []
    for _ in range(n):
        ok, f = cap.read()
        if ok:
            fs.append(prep(f))
    return fs[-1], fs


def pair_shift(a, b):
    (dx, dy), r = cv2.phaseCorrelate(a, b)
    return float(dx), float(dy), float(r)


print("start pose 60,35")
p.goto(60, 35, 45, 140); p.wait_done(8000); time.sleep(0.8)

for d in (2, 3, 4, 5, 8, 12, -2, -3, -5):
    a, _ = grab_med(6)
    p.goto(60 + d, 35, 30, 120)
    p.wait_done(6000)
    time.sleep(0.8)
    b, _ = grab_med(6)
    dx, dy, r = pair_shift(a, b)
    print("pan step %+3d deg -> dx=%+7.2f px dy=%+6.2f px  resp=%.3f" % (d, dx, dy, r))
    p.goto(60, 35, 30, 120)
    p.wait_done(6000)
    time.sleep(0.8)

p.goto(90, 35, 60, 200); p.wait_done(8000)
p.close(); cap.release()
