"""Offline simulation of the exact discrete control law used by the new firmware.

Per tick (dt = 20 ms), per axis:
    err   = target - pos
    # fastest speed such that "this tick's travel + remaining stopping distance" fits in err
    vcap  = -amax*dt + sqrt((amax*dt)**2 + 2*amax*|err|)
    vdes  = sign(err) * min(vmax, vcap)
    v     = v + clamp(vdes - v, +-amax*dt)
    pos   = pos + (v_old + v)/2 * dt          # trapezoidal integration
    snap when |err| < eps and |v| < eps_v

For a fixed target this is a trapezoid (accel at amax -> vmax -> decel at amax);
because the law is state-based, changing the target mid-motion is seamless.
"""
import math


def t_ideal(dist, vmax, amax):
    dist = abs(dist)
    if dist < 1e-9:
        return 0.0
    ta = vmax / amax
    da = 0.5 * amax * ta * ta
    if 2.0 * da > dist:
        ta = math.sqrt(dist / amax)
        return 2.0 * ta
    return 2.0 * ta + (dist - 2.0 * da) / vmax


def simulate(target, vmax=45.0, amax=140.0, dt=0.02, retarget=None, tmax=15.0):
    pos = 0.0
    vel = 0.0
    t = 0.0
    rows = []
    hit = False
    while t < tmax:
        if retarget is not None and not hit and t >= retarget[0]:
            target = retarget[1]
            hit = True
        err = target - pos
        if abs(err) < 1e-9 and abs(vel) < 1e-9:
            rows.append((t, pos, vel, target))
            break
        vcap = -amax * dt + math.sqrt((amax * dt) ** 2 + 2.0 * amax * abs(err))
        vd = vmax if vcap > vmax else vcap
        if err < 0:
            vd = -vd
        dv = vd - vel
        mdv = amax * dt
        if dv > mdv:
            dv = mdv
        elif dv < -mdv:
            dv = -mdv
        v_old = vel
        vel += dv
        pos += 0.5 * (v_old + vel) * dt
        t += dt
        if abs(target - pos) < 0.02 and abs(vel) < 0.5:
            pos = target
            vel = 0.0
        rows.append((t, pos, vel, target))
    return rows


def report(name, rows, vmax, amax):
    dist = abs(rows[-1][3] - rows[0][1])
    T = rows[-1][0]
    Tth = t_ideal(dist, vmax, amax)
    vmax_seen = max(abs(r[2]) for r in rows)
    overshoot = max(r[1] for r in rows) - rows[-1][3]
    tail = [r for r in rows if r[0] > T - 0.4]
    flips = sum(1 for a, b in zip(tail, tail[1:]) if a[2] * b[2] < 0)
    print("%-24s dist=%5.2f Tth=%.3f Tsim=%.3f (%+5.1f%%) vmax=%5.1f ovs=%+.4f tailflips=%d"
          % (name, dist, Tth, T, 100.0 * (T - Tth) / Tth if Tth else 0, vmax_seen, overshoot, flips))
    return Tth, T


print("=== single-axis steps (continuous vs discrete) ===")
for (d, v, a) in ((50.0, 45.0, 140.0), (30.0, 45.0, 140.0), (80.0, 25.0, 80.0),
                  (10.0, 45.0, 140.0), (2.0, 45.0, 140.0), (0.5, 45.0, 140.0),
                  (120.0, 60.0, 200.0)):
    rows = simulate(d, v, a)
    report("step %.1f v%.0f a%.0f" % (d, v, a), rows, v, a)

print()
print("=== 50/30 combined: per-axis completion ===")
r1 = simulate(50.0, 45.0, 140.0)
r2 = simulate(30.0, 45.0, 140.0)
print("pan 50: T=%.3f   tilt 30: T=%.3f   -> settled at max T=%.3f" % (r1[-1][0], r2[-1][0], max(r1[-1][0], r2[-1][0])))

print()
print("=== retarget while moving ===")
rows = simulate(60.0, 45.0, 140.0, retarget=(0.60, 20.0))
print("0->60, retarget@0.6s ->20 : final t=%.2f pos=%.2f, overshoot beyond 20 = %+.3f"
      % (rows[-1][0], rows[-1][1], max(r[1] for r in rows) - 20.0))
rows = simulate(60.0, 45.0, 140.0, retarget=(1.00, 70.0))
print("0->60, retarget@1.0s ->70 : final t=%.2f pos=%.2f" % (rows[-1][0], rows[-1][1]))
rows = simulate(60.0, 45.0, 140.0, retarget=(1.20, 60.0))
print("0->60, retarget@1.2s ->60 : final t=%.2f pos=%.2f (late no-op retarget)" % (rows[-1][0], rows[-1][1]))

print()
print("=== fine detail of the 50deg settle ===")
rows = simulate(50.0, 45.0, 140.0)
for r in rows[-10:]:
    print("   t=%.2f pos=%8.4f vel=%7.3f" % (r[0], r[1], r[2]))
