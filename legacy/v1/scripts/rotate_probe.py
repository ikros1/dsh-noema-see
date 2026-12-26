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

cap = cv2.VideoCapture(0, cv2.CAP_DSHOW)
cap.set(cv2.CAP_PROP_FRAME_WIDTH, 1280)
cap.set(cv2.CAP_PROP_FRAME_HEIGHT, 720)
for _ in range(12):
    ok, frame = cap.read()
    if not ok:
        time.sleep(0.05)
cap.release()

if frame is None:
    print("no frame")
    sys.exit(1)

cv2.imwrite(os.path.join(OUT, "raw.png"), frame)

variants = [
    ("0", frame),
    ("90CW", cv2.rotate(frame, cv2.ROTATE_90_CLOCKWISE)),
    ("180", cv2.rotate(frame, cv2.ROTATE_180)),
    ("90CCW", cv2.rotate(frame, cv2.ROTATE_90_COUNTERCLOCKWISE)),
]

tiles = []
for name, img in variants:
    t = cv2.resize(img, (480, 270))
    cv2.rectangle(t, (0, 0), (130, 26), (0, 0, 0), -1)
    cv2.putText(t, name, (6, 19), cv2.FONT_HERSHEY_SIMPLEX, 0.6, (0, 255, 0), 1, cv2.LINE_AA)
    tiles.append(t)

sheet = np.vstack([np.hstack(tiles[0:2]), np.hstack(tiles[2:4])])
cv2.imwrite(os.path.join(OUT, "rotations.png"), sheet)
print("saved", os.path.join(OUT, "rotations.png"), sheet.shape)
