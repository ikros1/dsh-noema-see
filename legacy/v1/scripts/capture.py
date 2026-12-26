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

OUT = os.environ.get("OUTDIR", os.path.join(_HERE, "..", "data", "out"))
os.makedirs(OUT, exist_ok=True)
print("OpenCV", cv2.__version__)


def fourcc_str(v):
    v = int(v)
    return "".join(chr((v >> 8 * i) & 0xFF) for i in range(4))


cap = None
used = None
for api, name in [(cv2.CAP_MSMF, "MSMF"), (cv2.CAP_DSHOW, "DSHOW")]:
    c = cv2.VideoCapture(0, api)
    if c.isOpened():
        ok, _ = c.read()
        if ok:
            cap, used = c, name
            break
        c.release()

if cap is None:
    print("RESULT: cannot open camera (privacy setting or device busy)")
    sys.exit(1)

print("backend:", used)
cap.set(cv2.CAP_PROP_FRAME_WIDTH, 1920)
cap.set(cv2.CAP_PROP_FRAME_HEIGHT, 1080)
print("actual: %.0fx%.0f @ %.1f fps fourcc=%r" % (
    cap.get(cv2.CAP_PROP_FRAME_WIDTH), cap.get(cv2.CAP_PROP_FRAME_HEIGHT),
    cap.get(cv2.CAP_PROP_FPS), fourcc_str(cap.get(cv2.CAP_PROP_FOURCC))))

frame = None
for i in range(15):
    ok, f = cap.read()
    if ok and f is not None:
        frame = f
    time.sleep(0.05)

if frame is None:
    print("RESULT: opened but no frame")
    sys.exit(1)

print("frame shape:", frame.shape, "mean:", round(float(frame.mean()), 2))
path = os.path.join(OUT, "frame.png")
ok = cv2.imwrite(path, frame)
print("saved:", path, ok, os.path.getsize(path) if ok else 0, "bytes")
cap.release()
