"""Step-response validation of the non-blocking gimbal firmware.

For every case it records, simultaneously:
  * the 20 ms command profile from the Pico's trace ring (position / target),
  * the physical motion of the camera that sits on the gimbal (25 fps at 640x480):
    frame-to-frame shift by phase correlation and frame-difference energy.

The optical cumulative displacement is fitted to the commanded profile (time offset +
px/deg gain); the residual is what tells us the gimbal really follows the command.
Outputs summary.csv, one PNG and raw trace/optical CSVs per case in data/out/steps/.

Run with the camera and the Pico connected.
"""
import sys, os, time, csv, math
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
import plot_util

OUT = os.environ.get("OUTDIR", os.path.join(_HERE, "..", "data", "out", "steps"))
os.makedirs(OUT, exist_ok=True)
ROT = cv2.ROTATE_90_CLOCKWISE
PAN_LO, PAN_HI, TILT_LO, TILT_HI = 12, 168, 22, 158


def t_ideal(dist, vmax, amax):
    """Continuous trapezoid (accelerate at amax, cruise at vmax, decelerate at amax)."""
    dist = abs(dist)
    if dist < 0.02:
        return 0.0
    ta = vmax / amax
    da = 0.5 * amax * ta * ta
    if 2.0 * da > dist:
        return 2.0 * (dist / amax) ** 0.5
    return 2.0 * ta + (dist - 2.0 * da) / vmax


def t_model(dist, vmax, amax, dt=0.02):
    """The exact discrete law the firmware runs (20 ms, trapezoidal integration,
    terminal snap at 0.06 deg).  Should match the Pico trace to well under 1 %."""
    dist = abs(dist)
    pos = 0.0
    vel = 0.0
    t = 0.0
    while t < 60.0:
        err = dist - pos
        if abs(err) < 1e-9 and abs(vel) < 1e-9:
            break
        adt = amax * dt
        vc = -adt + math.sqrt(adt * adt + 2.0 * amax * abs(err))
        if vc > vmax:
            vc = vmax
        vd = vc if err > 0 else -vc
        dv = max(-adt, min(adt, vd - vel))
        v0 = vel
        vel += dv
        pos += 0.5 * (v0 + vel) * dt
        t += dt
        if (dist - pos) <= 0.06 and vel <= 2.0:
            pos = dist
            vel = 0.0
    return t


def prep(f):
    """(laplacian-windowed 240x320 for phase correlation, 160x120 int16 gray for the
    frame-difference motion detector)."""
    g = cv2.rotate(f, ROT)
    g = cv2.cvtColor(g, cv2.COLOR_BGR2GRAY)
    small = cv2.resize(g, (160, 120)).astype(np.int16)
    g = cv2.resize(g, (240, 320), interpolation=cv2.INTER_AREA)
    g = cv2.Laplacian(g, cv2.CV_32F)
    return g * cv2.createHanningWindow((240, 320), cv2.CV_32F), small


def shift(a, b):
    (dx, dy), resp = cv2.phaseCorrelate(a, b)
    return float(dx), float(dy), float(resp)


def frame_diff(a, b):
    return float(np.mean(np.abs(a - b)))


CASES = [
    dict(name="pan 50deg", start=(30, 35), target=(80, 35), v=45, a=140, axis="pan",
         theory_deg=50.0, note="README case 1, pan leg"),
    dict(name="tilt 30deg", start=(80, 35), target=(80, 65), v=45, a=140, axis="tilt",
         theory_deg=30.0, note="README case 1, tilt leg"),
    dict(name="pan 50 + tilt 30", start=(30, 35), target=(80, 65), v=45, a=140, axis="both",
         theory_deg=50.0, note="README case 1 combined, axes independent"),
    dict(name="pan 80deg slow", start=(25, 35), target=(105, 35), v=25, a=80, axis="pan",
         theory_deg=80.0, note="README case 2"),
    dict(name="pan 2deg small", start=(75, 35), target=(77, 35), v=45, a=140, axis="pan",
         theory_deg=2.0, note="below servo deadband: camera does not move"),
    dict(name="pan 3deg small", start=(75, 35), target=(78, 35), v=45, a=140, axis="pan",
         theory_deg=3.0, note="smallest step that moved the camera"),
    dict(name="retarget ahead", start=(30, 35), target=(90, 35), v=45, a=140, axis="pan",
         retarget=(0.45, 70), theory_deg=None, note="0->90, new target 70 at 0.45 s"),
]


def flush(cap, n=3):
    for _ in range(n):
        cap.read()


def measure_noise(cap, n=18):
    prev_g = prev_s = None
    vals = []
    diffs = []
    for _ in range(n):
        ok, f = cap.read()
        if not ok:
            continue
        g, s = prep(f)
        if prev_g is not None:
            dx, dy, resp = shift(prev_g, g)
            if resp > 0.4:
                vals.append(max(abs(dx), abs(dy)))
            diffs.append(frame_diff(prev_s, s))
        prev_g, prev_s = g, s
    return (float(np.percentile(vals, 95)) if vals else 0.05,
            float(np.percentile(diffs, 95)) if diffs else 1.5)


def run_case(pico, cap, c):
    sx, sy = c["start"]
    tx, ty = c["target"]
    pico.goto(sx, sy, c["v"], c["a"])
    pico.wait_done(10000)
    start_cur = pico.cur()          # clamped actual pose, not the requested one
    time.sleep(0.5)
    flush(cap, 4)
    pico.trace_reset()
    time.sleep(0.15)

    t0 = time.time()
    t_est = pico.goto(tx, ty, c["v"], c["a"])
    retarget_at = c.get("retarget")
    retarget_sent = None
    total = t_est + 1.4
    shifts = []
    prev_g = prev_s = None
    while True:
        el = time.time() - t0
        if retarget_at is not None and retarget_sent is None and el >= retarget_at[0]:
            pico.goto(retarget_at[1], ty, c["v"], c["a"])
            retarget_sent = el
            total = max(total, el + t_ideal(retarget_at[1] - sx, c["v"], c["a"]) + 1.6)
        ok, f = cap.read()
        t = time.time() - t0
        if ok:
            g, s = prep(f)
            if prev_g is not None:
                dx, dy, resp = shift(prev_g, g)
                shifts.append(dict(t=t, dx=dx, dy=dy, resp=resp, diff=frame_diff(prev_s, s)))
            prev_g, prev_s = g, s
        if el >= total:
            break
    pico.wait_done(4000)
    tr = pico.trace()
    cur = pico.cur()
    return shifts, tr, start_cur, cur, t_est, retarget_sent


def analyze_trace(tr, start, final):
    i_cmd = None
    for i, r in enumerate(tr):
        if abs(r[3] - start[0]) > 0.01 or abs(r[4] - start[1]) > 0.01:
            i_cmd = i
            break
    if i_cmd is None:
        return dict(T=float("nan"), i_cmd=0, i_last=0, i_reach=0, dev=0.0, ovs=0.0,
                    tail_nonzero=0, vmax_seen=0.0)
    # last target change: a retarget case may pass through the final value on its way
    # somewhere else, so "reached" must be searched for after the last change.
    i_last = i_cmd
    for i in range(i_cmd + 1, len(tr)):
        if abs(tr[i][3] - tr[i - 1][3]) > 0.01 or abs(tr[i][4] - tr[i - 1][4]) > 0.01:
            i_last = i
    i_reach = len(tr) - 1
    for i in range(i_last, len(tr)):
        if abs(tr[i][1] - final[0]) < 1e-6 and abs(tr[i][2] - final[1]) < 1e-6:
            i_reach = i
            break
    T = (tr[i_reach][0] - tr[i_cmd][0]) / 1000.0
    dp = final[0] - tr[i_last][1]
    dt = final[1] - tr[i_last][2]
    sp = 1.0 if dp >= 0 else -1.0
    st = 1.0 if dt >= 0 else -1.0
    ovs_p = max([sp * (r[1] - final[0]) for r in tr[i_last:i_reach + 1]] + [0.0])
    ovs_t = max([st * (r[2] - final[1]) for r in tr[i_last:i_reach + 1]] + [0.0])
    tail = tr[i_reach:]
    dev = max([max(abs(r[1] - final[0]), abs(r[2] - final[1])) for r in tail] + [0.0])
    nz = sum(1 for r in tail if abs(r[1] - final[0]) > 1e-6 or abs(r[2] - final[1]) > 1e-6)
    vmax_seen = 0.0
    for a, b in zip(tr[i_cmd:i_reach], tr[i_cmd + 1:i_reach + 1]):
        d = (b[0] - a[0]) / 1000.0
        if d > 0:
            vmax_seen = max(vmax_seen, abs(b[1] - a[1]) / d, abs(b[2] - a[2]) / d)
    return dict(T=T, i_cmd=i_cmd, i_last=i_last, i_reach=i_reach, dev=dev, ovs=max(ovs_p, ovs_t),
                ovs_p=ovs_p, ovs_t=ovs_t, tail_nonzero=nz, vmax_seen=vmax_seen)


def analyze_opt(shifts, shift_noise):
    """Global motion window from the frame-to-frame shift (insensitive to somebody
    moving in the room, unlike the frame difference)."""
    if len(shifts) < 6:
        return dict(ok=False)
    th = max(0.8, 4.0 * shift_noise)
    comp = [max(abs(s["dx"]), abs(s["dy"])) for s in shifts]
    good = [i for i, s in enumerate(shifts) if s["resp"] > 0.35]
    moving = [i for i in good if comp[i] > th and shifts[i]["t"] > 0.10]
    t_last = shifts[-1]["t"]
    tshift = [comp[i] for i in good if shifts[i]["t"] > t_last - 0.5]
    tail_px = float(np.max(tshift)) if tshift else 0.0
    if not moving:
        return dict(ok=False, th=th, shift_noise=shift_noise, tail_px=tail_px, tail_shift=tail_px)
    onset = shifts[moving[0]]["t"]
    end = shifts[moving[-1]]["t"]
    dts = [shifts[i]["t"] - shifts[i - 1]["t"] for i in range(1, len(shifts))]
    frame_dt = float(np.median(dts)) if dts else 0.04
    return dict(ok=True, T=end - onset + frame_dt, onset=onset, end=end, th=th,
                shift_noise=shift_noise, tail_px=tail_px, tail_shift=tail_px,
                frame_dt=frame_dt, diff=[s["diff"] for s in shifts], t=[s["t"] for s in shifts],
                comp=comp, good=good)


def fit_optical(tr, an, shifts):
    """Fit the optical cumulative displacement to the commanded displacement:
    latency (camera pipeline) and px/deg gain by grid search, residual in % of full
    scale.  The gain is not fitted as a free shape: the *shape* comes from the trace."""
    if an["i_reach"] <= an["i_cmd"] or len(shifts) < 8:
        return None
    seg = tr[an["i_cmd"]:an["i_reach"] + 1]
    t_cmd = seg[0][0]
    t_rel = [(r[0] - t_cmd) / 1000.0 for r in seg]
    dp = seg[-1][1] - seg[0][1]
    dtl = seg[-1][2] - seg[0][2]
    use_tilt = abs(dtl) > abs(dp)
    p = [(r[2] - seg[0][2]) if use_tilt else (r[1] - seg[0][1]) for r in seg]
    comp = [(s["dy"] if use_tilt else s["dx"]) for s in shifts]
    C = np.cumsum(comp)
    t_op = np.array([s["t"] for s in shifts])
    best = None
    for delta in np.arange(-0.10, 0.65, 0.01):
        P = np.interp(t_op - delta, t_rel, p, left=0.0, right=p[-1])
        den = float((P * P).sum())
        if den < 1e-6:
            continue
        g = float((C * P).sum() / den)
        if abs(g) < 0.5:
            continue
        res = float(np.sqrt(np.mean((C - g * P) ** 2))) / (abs(g) * max(abs(v) for v in p))
        if best is None or res < best[0]:
            best = (res, float(delta), g)
    if best is None:
        return None
    res, delta, g = best
    # sanity: a real move must displace at least a few px and have a plausible gain
    if abs(C[-1]) < 8.0 or not (1.5 <= abs(g) <= 12.0):
        return None
    return dict(axis="tilt" if use_tilt else "pan", latency=delta, gain=g, resid=res,
                t=[float(x - delta) for x in t_op], y=[float(v / g) for v in C],
                t_ref=t_rel, y_ref=p)


def plot_case(c, tr, an, opt, fit, noise):
    panels = []
    if tr and an["i_reach"] > an["i_cmd"]:
        t_cmd = tr[an["i_cmd"]][0]
        tt = [(r[0] - t_cmd) / 1000.0 for r in tr]
        panels.append(dict(
            title="commanded profile (Pico 20 ms trace), T=%.3f s" % an["T"],
            ylabel="angle (deg)", series=[
                dict(t=tt, y=[r[1] for r in tr], color=(0, 220, 255), label="pan", width=2),
                dict(t=tt, y=[r[3] for r in tr], color=(0, 120, 255), label="pan target", width=1),
                dict(t=tt, y=[r[2] for r in tr], color=(120, 255, 120), label="tilt", width=2),
                dict(t=tt, y=[r[4] for r in tr], color=(0, 180, 0), label="tilt target", width=1),
            ],
            vlines=[(an["T"], (80, 80, 80))]))
    if fit:
        panels.append(dict(
            title="commanded vs optical displacement: residual %.1f%%, camera latency %.2f s, "
                  "gain %.2f px/deg" % (100 * fit["resid"], fit["latency"], fit["gain"]),
            ylabel="%s (deg)" % fit["axis"], series=[
                dict(t=fit["t_ref"], y=fit["y_ref"], color=(0, 220, 255),
                     label="commanded", width=2),
                dict(t=fit["t"], y=fit["y"], color=(255, 190, 0),
                     label="optical / gain", width=2),
            ]))
    if opt.get("ok"):
        gt = [opt["t"][i] for i in opt["good"]]
        gy = [opt["comp"][i] for i in opt["good"]]
        panels.append(dict(
            title="global frame shift (camera on gimbal), window %.2f s, "
                  "last 0.5 s max %.2f px" % (opt["T"], opt["tail_px"]),
            ylabel="px/frame", series=[
                dict(t=gt, y=gy, color=(180, 120, 255), label="shift", width=2)],
            hlines=[(opt["th"], (0, 140, 255))],
            windows=[(opt["onset"], opt["end"] + opt["frame_dt"], (26, 30, 26))]))
    if not panels:
        return None
    return plot_util.draw(panels, os.path.join(OUT, c["name"].replace(" ", "_") + ".png"),
                          title=c["name"] + "   " + c.get("note", ""))


def main():
    pico = Pico()
    pico.set_limits(PAN_LO, PAN_HI, TILT_LO, TILT_HI)
    pico.set_invert(True)
    print("firmware:", pico.fw_version(), " port:", pico.port)
    cap = cv2.VideoCapture(0, cv2.CAP_DSHOW)
    cap.set(cv2.CAP_PROP_FRAME_WIDTH, 640)
    cap.set(cv2.CAP_PROP_FRAME_HEIGHT, 480)
    flush(cap, 8)
    time.sleep(0.5)
    flush(cap, 4)
    noise, diff_noise = measure_noise(cap)
    print("optical noise floor: shift p95 %.3f px, frame-diff p95 %.2f -> motion threshold %.2f"
          % (noise, diff_noise, max(2.2, 2.0 * diff_noise)))

    rows = []
    for c in CASES:
        print("\n== %s ==" % c["name"])
        shifts, tr, start_cur, final_cur, t_est, rt = run_case(pico, cap, c)
        an = analyze_trace(tr, start_cur, final_cur)
        opt = analyze_opt(shifts, noise)
        fit = fit_optical(tr, an, shifts)
        Tth = t_ideal(c["theory_deg"], c["v"], c["a"]) if c.get("theory_deg") else None
        Tmod = t_model(c["theory_deg"], c["v"], c["a"]) if c.get("theory_deg") else None
        png = plot_case(c, tr, an, opt, fit, noise)
        row = dict(name=c["name"], axis=c["axis"], dist_deg=c.get("theory_deg", ""),
                   vmax=c["v"], amax=c["a"],
                   T_theory=(round(Tth, 3) if Tth else ""),
                   T_model=(round(Tmod, 3) if Tmod else ""),
                   T_trace=round(an["T"], 3),
                   T_optical=(round(opt["T"], 3) if opt.get("ok") else ""),
                   opt_latency_s=(round(fit["latency"], 2) if fit else ""),
                   opt_gain_px_deg=(round(fit["gain"], 2) if fit else ""),
                   opt_resid_pct=(round(100 * fit["resid"], 1) if fit else ""),
                   vmax_seen=round(an["vmax_seen"], 1),
                   overshoot_deg=round(an["ovs"], 3), tail_dev_deg=round(an["dev"], 4),
                   tail_nonzero=an["tail_nonzero"],
                   opt_tail_energy=round(opt.get("tail_px", 0.0), 2),
                   opt_tail_shift_px=round(opt.get("tail_shift", 0.0), 3),
                   opt_peak_energy=(round(max(opt["diff"]), 1) if opt.get("ok") else ""),
                   note=c.get("note", ""), final_cur=str(final_cur))
        rows.append(row)
        print("   T: theory %s  model %s  trace %.3f  optical-window %s"
              % (("%.3f" % Tth) if Tth else "n/a", ("%.3f" % Tmod) if Tmod else "n/a",
                 an["T"], ("%.3f" % opt["T"]) if opt.get("ok") else "none"))
        print("   overshoot %.3f deg   tail dev %.4f deg   vmax %.1f"
              % (an["ovs"], an["dev"], an["vmax_seen"]))
        if fit:
            print("   optical fit: latency %.2f s  gain %.2f px/deg  residual %.1f%%"
                  % (fit["latency"], fit["gain"], 100 * fit["resid"]))
        print("   residual motion after stop: max frame shift %.2f px in the last 0.5 s "
              "(static noise %.2f px)" % (opt.get("tail_shift", 0.0), noise))
        stem = c["name"].replace(" ", "_")
        with open(os.path.join(OUT, "trace_%s.csv" % stem), "w", newline="") as fh:
            w = csv.writer(fh)
            w.writerow(["t_ms", "pan", "tilt", "target_pan", "target_tilt"])
            w.writerows(tr)
        with open(os.path.join(OUT, "opt_%s.csv" % stem), "w", newline="") as fh:
            w = csv.writer(fh)
            w.writerow(["t_s", "dx_px", "dy_px", "resp", "frame_diff"])
            for s in shifts:
                w.writerow(["%.4f" % s["t"], "%.3f" % s["dx"], "%.3f" % s["dy"],
                            "%.3f" % s["resp"], "%.2f" % s["diff"]])
        if png:
            print("   plot", png)

    path = os.path.join(OUT, "summary.csv")
    with open(path, "w", newline="") as fh:
        w = csv.DictWriter(fh, fieldnames=list(rows[0].keys()))
        w.writeheader()
        w.writerows(rows)
    print("\nsummary:", path)

    pico.goto(90, 35, 60, 200)
    pico.wait_done(8000)
    pico.close()
    cap.release()


if __name__ == "__main__":
    main()
