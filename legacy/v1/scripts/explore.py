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

s = serial.Serial(PORT, 115200, timeout=0.25, write_timeout=2)
time.sleep(0.3)
s.write(b"\x03\x03")
time.sleep(0.3)
s.reset_input_buffer()
s.write(b"\x01")
time.sleep(0.2)
s.reset_input_buffer()


def ex(code, wait=0.05):
    s.write(code.encode() + b"\x04")
    t0 = time.time()
    buf = b""
    while time.time() - t0 < 1.2:
        chunk = s.read(512)
        if chunk:
            buf += chunk
            if b"\x04>" in buf:
                break
    return buf.decode("utf-8", "replace")


# Direct PWM driving: stop the non-blocking firmware's timer first, otherwise it
# overwrites these duty values every 20 ms.  Angles here are physical servo angles.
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
s(p, 90); s(t, 95)
time.sleep(0.6)
""")

cap = cv2.VideoCapture(0, cv2.CAP_DSHOW)
cap.set(cv2.CAP_PROP_FRAME_WIDTH, 640)
cap.set(cv2.CAP_PROP_FRAME_HEIGHT, 480)
for _ in range(6):
    cap.read()

det = cv2.FaceDetectorYN.create(MODEL, "", (640, 480), 0.6, 0.3, 5000)
ROT = [("0", None), ("90CW", cv2.ROTATE_90_CLOCKWISE),
       ("180", cv2.ROTATE_180), ("90CCW", cv2.ROTATE_90_COUNTERCLOCKWISE)]


def detect(frame):
    out = []
    for name, code in ROT:
        img = frame if code is None else cv2.rotate(frame, code)
        h, w = img.shape[:2]
        det.setInputSize((w, h))
        _, faces = det.detect(img)
        if faces is not None:
            for f in faces:
                x, y, fw, fh, sc = f[0], f[1], f[2], f[3], f[-1]
                out.append((name, img, int(x), int(y), int(fw), int(fh), float(sc)))
    return out


def goto(pan, tilt, settle=0.45):
    ex("s(p,%.1f); s(t,%.1f)" % (pan, tilt))
    time.sleep(settle)
    f = None
    for _ in range(3):
        ok, f = cap.read()
    return f if ok else None


print("=== exploring ===")
hits = []
for tilt in (120, 95, 70):
    for pan in (40, 65, 90, 115, 140):
        f = goto(pan, tilt)
        if f is None:
            continue
        res = detect(f)
        if res:
            best = max(res, key=lambda r: r[6])
            hits.append((pan, tilt) + best)
            print("  hit pan=%3d tilt=%3d rot=%-5s score=%.2f" % (pan, tilt, best[0], best[6]))
        else:
            print("  pan=%3d tilt=%3d  none" % (pan, tilt))

cap.release()
s.write(b"\x02")
s.close()

if not hits:
    print("no face found")
    sys.exit(0)

hits.sort(key=lambda h: -h[7])
pan, tilt, rot, img, x, y, w, h, sc = hits[0]
cv2.imwrite(os.path.join(OUT, "found.png"), img)
print("\nbest: pan=%d tilt=%d rot=%s score=%.2f" % (pan, tilt, rot, sc))
print("box x=%d y=%d w=%d h=%d" % (x, y, w, h))
