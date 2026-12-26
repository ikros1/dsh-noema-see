import sys, os, time
_HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, _HERE)
sys.path.insert(0, os.path.join(_HERE, "..", "firmware"))
sys.path.insert(0, os.environ.get("PYLIBS", os.path.join(_HERE, "..", "pylibs")))
try:
    sys.stdout.reconfigure(encoding="utf-8", errors="replace")
except Exception:
    pass
import serial
import cv2
import numpy as np

OUT = os.environ.get("OUTDIR", os.path.join(_HERE, "..", "data", "out"))
os.makedirs(OUT, exist_ok=True)
MODEL = os.path.join(_HERE, "..", "models", "yunet.onnx")
PORT = "COM8"
PAN, TILT = 3, 4
ROT = cv2.ROTATE_90_CLOCKWISE

s = serial.Serial(PORT, 115200, timeout=0.25, write_timeout=2)
time.sleep(0.3)
s.write(b"\x03\x03"); time.sleep(0.3); s.reset_input_buffer()
s.write(b"\x01"); time.sleep(0.2); s.reset_input_buffer()


def ex(code):
    s.write(code.encode() + b"\x04")
    t0 = time.time(); buf = b""
    while time.time() - t0 < 1.2:
        c = s.read(512)
        if c:
            buf += c
            if b"\x04>" in buf:
                break
    return buf.decode("utf-8", "replace")


# This script drives the servos directly, so it must stop the non-blocking firmware's
# 20 ms timer first (otherwise the timer would overwrite these duty values).  Angles
# here are physical servo angles, not the pico_lib API convention (tilt is inverted).
ex("""
try:
    _tm.deinit()
except Exception:
    pass
""")

ex(f"""
from machine import Pin, PWM
import time
p = PWM(Pin({PAN})); p.freq(50)
t = PWM(Pin({TILT})); t.freq(50)
def s(pwm, deg):
    us = 500.0 + max(0.0, min(180.0, deg)) * (2000.0/180.0)
    pwm.duty_u16(int(us / 20000.0 * 65535))
""")

cap = cv2.VideoCapture(0, cv2.CAP_DSHOW)
cap.set(cv2.CAP_PROP_FRAME_WIDTH, 640)
cap.set(cv2.CAP_PROP_FRAME_HEIGHT, 480)
for _ in range(6):
    cap.read()

det = cv2.FaceDetectorYN.create(MODEL, "", (480, 640), 0.6, 0.3, 5000)


def grab(pan, tilt, settle=0.55):
    ex("s(p,%.1f); s(t,%.1f)" % (pan, tilt))
    time.sleep(settle)
    f = None
    for _ in range(3):
        ok, f = cap.read()
    if not ok:
        return None, None
    img = cv2.rotate(f, ROT)
    det.setInputSize((img.shape[1], img.shape[0]))
    _, faces = det.detect(img)
    if faces is None or len(faces) == 0:
        return img, None
    best = max(faces, key=lambda r: r[2] * r[3])
    cx, cy = best[0] + best[2] / 2, best[1] + best[3] / 2
    return img, (cx, cy)


pan, tilt = 65.0, 120.0
img, c = grab(pan, tilt)
if c is None:
    print("lost face at start")
    sys.exit(1)
W, H = img.shape[1], img.shape[0]
print("start pan=%.1f tilt=%.1f center=(%.0f,%.0f) off=(%.0f,%.0f)" % (pan, tilt, c[0], c[1], c[0] - W / 2, c[1] - H / 2))

# calibrate pan
img2, c2 = grab(pan + 10, tilt)
if c2:
    gx = (c2[0] - c[0]) / 10.0
    print("pan gain %.2f px/deg" % gx)
    if abs(gx) > 0.3:
        pan = max(20, min(160, pan - (c[0] - W / 2) / gx))
        print("-> pan=%.1f" % pan)
        img, c = grab(pan, tilt)

# calibrate tilt
if c:
    img3, c3 = grab(pan, tilt + 8)
    if c3:
        gy = (c3[1] - c[1]) / 8.0
        print("tilt gain %.2f px/deg" % gy)
        if abs(gy) > 0.3:
            tilt = max(45, min(135, tilt - (c[1] - H / 2) / gy))
            print("-> tilt=%.1f" % tilt)
            img, c = grab(pan, tilt)

# one refinement pass
if c:
    img, c = grab(pan, tilt)
    print("final pan=%.1f tilt=%.1f off=(%.0f,%.0f)" % (pan, tilt, c[0] - W / 2, c[1] - H / 2))

cv2.imwrite(os.path.join(OUT, "looking_at_you.png"), img)
print("saved looking_at_you.png", img.shape)

cap.release()
s.write(b"\x02")
s.close()
