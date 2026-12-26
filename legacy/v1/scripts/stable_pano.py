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

OUT = os.environ.get("OUTDIR", os.path.join(_HERE, "..", "data", "out"))
os.makedirs(OUT, exist_ok=True)

pico = Pico()
pico.set_limits(12, 168, 22, 158)

cap = cv2.VideoCapture(0, cv2.CAP_DSHOW)
cap.set(cv2.CAP_PROP_FRAME_WIDTH, 1280)
cap.set(cv2.CAP_PROP_FRAME_HEIGHT, 720)
for _ in range(6):
    cap.read()


def gray_small(f):
    return cv2.resize(cv2.cvtColor(f, cv2.COLOR_BGR2GRAY), (160, 120)).astype(np.int16)


def measure_noise(n=15):
    prev = None
    ds = []
    for _ in range(n):
        ok, f = cap.read()
        if not ok:
            continue
        g = gray_small(f)
        if prev is not None:
            ds.append(float(np.mean(np.abs(g - prev))))
        prev = g
    ds.sort()
    return ds[len(ds) // 2] if ds else 1.5


NOISE = measure_noise()
TH = max(1.8, 1.6 * NOISE)
print("noise floor %.2f -> settle threshold %.2f" % (NOISE, TH))


def wait_until_stable(maxt=6.0, need=3, th=None):
    th = TH if th is None else th
    prev = None
    stable = 0
    t0 = time.time()
    while time.time() - t0 < maxt:
        ok, f = cap.read()
        if not ok:
            continue
        g = gray_small(f)
        if prev is not None:
            d = float(np.mean(np.abs(g - prev)))
            if d < th:
                stable += 1
            else:
                stable = 0
        prev = g
        if stable >= need:
            return time.time() - t0
    return -1.0


def grab_median(n=15):
    frames = []
    for _ in range(n):
        ok, f = cap.read()
        if ok:
            frames.append(f)
    if not frames:
        return None, 0
    stack = np.stack(frames).astype(np.float32)
    ref = np.median(stack, axis=0)
    keep = [fr for fr, raw in zip(frames, stack)
            if float(np.mean(np.abs(raw - ref))) < 6.0]
    if len(keep) < 3:
        keep = frames
    out = np.median(np.stack(keep).astype(np.float32), axis=0)
    return out.astype(np.uint8), len(keep)


def enhance(img):
    lab = cv2.cvtColor(img, cv2.COLOR_BGR2LAB)
    l, a, b = cv2.split(lab)
    l = cv2.createCLAHE(clipLimit=1.6, tileGridSize=(8, 8)).apply(l)
    out = cv2.cvtColor(cv2.merge([l, a, b]), cv2.COLOR_LAB2BGR)
    out = cv2.bilateralFilter(out, 5, 30, 30)
    return out


pan_list = [15, 37, 59, 81, 103, 125, 147, 165]
tiles = []
for i, pan in enumerate(pan_list):
    pico.goto(pan, 35, 45, 140)      # 35 = level in the API convention (tilt up = larger)
    pico.wait_done(10000)
    st = wait_until_stable()
    img, kept = grab_median(15)
    en = enhance(cv2.rotate(img, cv2.ROTATE_90_CLOCKWISE))
    cv2.imwrite(os.path.join(OUT, "spano_%d.png" % i), en)
    t = cv2.resize(en, (240, 320))
    cv2.rectangle(t, (0, 0), (128, 22), (0, 0, 0), -1)
    cv2.putText(t, "pan %d  st%.1f" % (pan, st), (4, 16), cv2.FONT_HERSHEY_SIMPLEX, 0.45, (0, 255, 0), 1, cv2.LINE_AA)
    tiles.append(t)
    print("pan %3d  settle=%.2fs  kept=%d/15" % (pan, st, kept))

sheet = np.vstack([np.hstack(tiles[0:4]), np.hstack(tiles[4:8])])
cv2.imwrite(os.path.join(OUT, "panorama_stable.png"), sheet)
print("saved panorama_stable.png", sheet.shape)

pico.goto(90, 35, 45, 140)
pico.wait_done(10000)
pico.close()
cap.release()
