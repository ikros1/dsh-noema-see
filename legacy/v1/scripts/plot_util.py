"""Tiny dependency-free plotting helpers (OpenCV only; no matplotlib on this box)."""
import cv2
import numpy as np

WHITE = (255, 255, 255)
BLACK = (20, 20, 20)
GRID = (70, 70, 70)
AXIS = (200, 200, 200)
FONT = cv2.FONT_HERSHEY_SIMPLEX


def _nice_ticks(lo, hi, n=5):
    if hi <= lo:
        hi = lo + 1.0
    span = hi - lo
    raw = span / n
    mag = 10.0 ** np.floor(np.log10(raw))
    step = mag
    for m in (1, 2, 2.5, 5, 10):
        if span / (m * mag) <= n + 1:
            step = m * mag
            break
    start = np.ceil(lo / step) * step
    out = []
    v = start
    while v <= hi + 1e-9:
        out.append(float(v))
        v += step
    return out


def draw(panels, path, title="", width=1200, panel_h=230, xlabel="time (s)"):
    """panels: list of dicts with title, ylabel, series=[dict(t,y,color,label,width)],
    optional hlines=[(y,color)], vlines=[(x,color)], windows=[(x0,x1,color)].
    Each panel gets its own y scale; all panels share the x scale."""
    n = len(panels)
    left, right, top0, bottom = 95, 30, 46, 42
    H = top0 + n * (panel_h + 40) + bottom
    img = np.full((H, width, 3), BLACK, np.uint8)

    xs = [t for p in panels for s in p["series"] for t in s["t"]]
    if not xs:
        return None
    x0, x1 = 0.0, max(xs) * 1.02 + 1e-6

    cv2.putText(img, title, (left, 26), FONT, 0.62, WHITE, 1, cv2.LINE_AA)

    for pi, p in enumerate(panels):
        ys = [v for s in p["series"] for v in s["y"]]
        ys += [h[0] for h in p.get("hlines", [])]
        if not ys:
            continue
        y0, y1 = min(ys), max(ys)
        pad = (y1 - y0) * 0.10 + 1e-6
        y0, y1 = y0 - pad, y1 + pad
        yticks = _nice_ticks(y0, y1, 5)

        py = top0 + pi * (panel_h + 40)
        px0, px1 = left, width - right
        py0, py1 = py + 26, py + panel_h

        def X(t, px0=px0, px1=px1):
            return int(px0 + (t - x0) / (x1 - x0) * (px1 - px0))

        def Y(v, py0=py0, py1=py1, y0=y0, y1=y1):
            return int(py1 - (v - y0) / (y1 - y0) * (py1 - py0))

        for (wx0, wx1, col) in p.get("windows", []):
            cv2.rectangle(img, (X(wx0), py0), (X(wx1), py1), col, -1)
        for v in yticks:
            cv2.line(img, (px0, Y(v)), (px1, Y(v)), GRID, 1)
            lab = ("%g" % round(float(v), 2))
            cv2.putText(img, lab, (6, Y(v) + 4), FONT, 0.4, AXIS, 1, cv2.LINE_AA)
        nxt = 6
        for k in range(nxt + 1):
            t = x0 + (x1 - x0) * k / nxt
            cv2.line(img, (X(t), py0), (X(t), py1), (45, 45, 45), 1)
            cv2.putText(img, "%.2f" % t, (X(t) - 14, py1 + 20), FONT, 0.38, AXIS, 1, cv2.LINE_AA)
        cv2.rectangle(img, (px0, py0), (px1, py1), AXIS, 1)
        cv2.putText(img, p.get("title", ""), (px0 + 6, py0 - 7), FONT, 0.45, WHITE, 1, cv2.LINE_AA)

        for h in p.get("hlines", []):
            cv2.line(img, (px0, Y(h[0])), (px1, Y(h[0])), h[1], 1, cv2.LINE_AA)
        for (vx, col) in p.get("vlines", []):
            cv2.line(img, (X(vx), py0), (X(vx), py1), col, 1, cv2.LINE_AA)
        for s in p["series"]:
            pts = [(X(t), Y(v)) for t, v in zip(s["t"], s["y"]) if 0 <= t <= x1]
            if len(pts) > 1:
                cv2.polylines(img, [np.array(pts, np.int32)], False,
                              s.get("color", WHITE), s.get("width", 2), cv2.LINE_AA)
        lx = px0 + 8
        for s in p["series"]:
            if not s.get("label"):
                continue
            cv2.line(img, (lx, py0 + 12), (lx + 18, py0 + 12), s.get("color", WHITE), 2)
            cv2.putText(img, s["label"], (lx + 24, py0 + 16), FONT, 0.38, AXIS, 1, cv2.LINE_AA)
            lx += 28 + int(7.0 * len(s["label"]))
    cv2.putText(img, xlabel, (width - 150, H - 8), FONT, 0.4, AXIS, 1, cv2.LINE_AA)
    cv2.imwrite(path, img)
    return path
