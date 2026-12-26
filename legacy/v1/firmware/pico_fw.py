# MicroPython firmware for the RP2040 pan/tilt gimbal -- non-blocking, 20 ms ticks.
#
# Hardware: GP3 = pan, GP4 = tilt, 50 Hz servos (0.5 .. 2.5 ms).
# Copy to the Pico as main.py, or upload with pico_lib.py (raw REPL, no reboot).
#
# Public API (usable from pico_lib.py and from the REPL):
#   goto(pan, tilt, vmax=None, amax=None)  -> returns at once; returns from-rest estimate T
#   stop()                                 -> freeze at the current position
#   cur()                                  -> (pan, tilt)                  [API degrees]
#   status()                               -> (cp, ct, tp, tt, vp, vt, moving)
#   wait_done(timeout_ms=15000)            -> ms spent moving, or -1 on timeout
#   set_speed(vmax, amax)
#   lim(a, b, c, d)                        -> soft limits, API degrees
#   set_invert(True/False)                 -> tilt convention; True: larger tilt = camera up
#   trace_reset(), trace_dump()            -> 20 ms samples for step-response analysis
#   ver()                                  -> firmware version string
#
# Motion: each axis runs its own trapezoid (accelerate at amax -> cruise at vmax ->
# decelerate at amax).  The profile is *state based*, so goto() can be called at any
# moment, including mid-motion: a new target only changes the error term and the axes
# keep their current velocity, i.e. no discontinuity and no blocking.
#
# Angle convention: pan is a plain servo angle (larger = one way).  tilt is wrapped by
# _TILT_INVERT so that larger tilt = camera looks *up* (the mechanical linkage is the
# other way round; verified on the bench 2026-11-15).

from machine import Pin, PWM, Timer
import time
import math
from array import array

# Keep the objects of a previous copy alive: they are only replaced after the new
# state is consistent, so a crash halfway through an exec cannot orphan the PWM or
# leave a timer running with no reference to it.
try:
    _pw
except NameError:
    _pw = None
try:
    _tw
except NameError:
    _tw = None
try:
    _tm
except NameError:
    _tm = None

# Stop the 20 ms timer of a previous copy *first*: globals and function names are
# overwritten top-to-bottom while this file is being exec'd, and a still-running old
# timer would call the new _tick before _pw exists.
try:
    if _tm is not None:
        _tm.deinit()
except Exception:
    pass

# --- capture the previous session's pose before overwriting the globals ---
# Globals survive a raw-REPL exec, so a firmware re-upload can continue from the pose
# the gimbal is already in instead of snapping to a default.  The v1 firmware kept
# _cp/_ct as physical servo angles, this version keeps them as API angles; ver()
# tells the two apart.
try:
    _seed = (float(_cp), float(_ct))
    _seed_api = ("ver" in globals())
except NameError:
    _seed = None
    _seed_api = False

_PIN_PAN = 3
_PIN_TILT = 4
_TICK_MS = 20
_TRN = 750                 # 15 s of trace at 20 ms

_cp = 90.0                 # pan, API degrees
_ct = 95.0                 # tilt, API degrees
_tp = 90.0
_tt = 95.0
_vp = 0.0
_vt = 0.0
_vmax = 45.0
_amax = 140.0
_TILT_INVERT = True
_lim = [12.0, 168.0, 22.0, 158.0]
_last = 0
_tm = None
_tr = array('f', [0.0] * (_TRN * 5))
_tri = 0


def _duty(d):
    # physical servo angle 0..180 -> 16-bit duty at 50 Hz
    if d < 0.0:
        d = 0.0
    elif d > 180.0:
        d = 180.0
    return int((500.0 + d * (2000.0 / 180.0)) / 20000.0 * 65535)


def _deg(duty):
    return ((duty / 65535.0 * 20000.0) - 500.0) / 2000.0 * 180.0


def _tilt_phys(api):
    return (180.0 - api) if _TILT_INVERT else api


def _tilt_api(phys):
    return (180.0 - phys) if _TILT_INVERT else phys


# Reuse the PWM objects if a previous copy created them.  Creating a new PWM object
# zeroes the channel, which would make the gimbal snap to 0 deg on every re-upload.
# Prefer the duty actually being generated; fall back to the previous session's pose.
_rd_ok = False
try:
    if _pw is not None and _tw is not None:
        _pp = _deg(_pw.duty_u16())
        _pt = _deg(_tw.duty_u16())
        if 10.0 < _pp < 170.0 and 10.0 < _pt < 170.0:
            _cp = _pp
            _ct = _tilt_api(_pt)
            _rd_ok = True
except Exception:
    pass

if not _rd_ok:
    if _seed is not None:
        if _seed_api:
            _cp, _ct = _seed
        else:
            _cp = _seed[0]
            _ct = _tilt_api(_seed[1])
    else:
        _cp, _ct = 90.0, 95.0
    _pw = PWM(Pin(_PIN_PAN)); _pw.freq(50)
    _tw = PWM(Pin(_PIN_TILT)); _tw.freq(50)

# adopt the pose as the target too, otherwise the first tick would drive the gimbal
# from wherever it is towards the default (90, 95) as soon as the timer starts.
_tp = _cp
_tt = _ct


def _w():
    if _pw is None:
        return
    _pw.duty_u16(_duty(_cp))
    _tw.duty_u16(_duty(_tilt_phys(_ct)))


_w()


def ver():
    return "gimbal-fw 2.0 nonblocking 20ms"


def _clamp(v, lo, hi):
    if v < lo:
        return lo
    if v > hi:
        return hi
    return v


def _trap_t(dist, vmax, amax):
    # continuous trapezoid duration, used only for the returned estimate
    if dist < 0.02:
        return 0.0
    ta = vmax / amax
    da = 0.5 * amax * ta * ta
    if 2.0 * da > dist:
        ta = math.sqrt(dist / amax)
        return 2.0 * ta
    return 2.0 * ta + (dist - 2.0 * da) / vmax


def _moving():
    if abs(_tp - _cp) > 0.001 or abs(_tt - _ct) > 0.001:
        return True
    return abs(_vp) > 0.01 or abs(_vt) > 0.01


def _advance(pos, tgt, vel, dt):
    err = tgt - pos
    if err == 0.0 and vel == 0.0:
        return tgt, 0.0
    if err > 0.0:
        s = 1.0
        e = err
    else:
        s = -1.0
        e = -err
    adt = _amax * dt
    # vcap accounts for this tick's travel, so the remaining distance is exactly
    # the distance needed to stop at amax  ->  smooth landing, no limit cycle.
    vc = -adt + math.sqrt(adt * adt + 2.0 * _amax * e)
    if vc > _vmax:
        vc = _vmax
    dv = s * vc - vel
    if dv > adt:
        dv = adt
    elif dv < -adt:
        dv = -adt
    v0 = vel
    vel += dv
    pos += 0.5 * (v0 + vel) * dt
    # within one PWM step (0.027 deg) and slow: land exactly
    if (tgt - pos) * s <= 0.06 and vel * s <= 2.0:
        return tgt, 0.0
    return pos, vel


def _tick(_):
    global _cp, _ct, _vp, _vt, _last, _tri
    now = time.ticks_ms()
    dt = time.ticks_diff(now, _last) / 1000.0
    _last = now
    if dt <= 0.0:
        return
    if dt > 0.06:
        dt = 0.06
    _cp, _vp = _advance(_cp, _tp, _vp, dt)
    _ct, _vt = _advance(_ct, _tt, _vt, dt)
    _cp = _clamp(_cp, _lim[0], _lim[1])
    _ct = _clamp(_ct, _lim[2], _lim[3])
    _w()
    if _tri < _TRN:
        i = _tri * 5
        _tr[i] = now
        _tr[i + 1] = _cp
        _tr[i + 2] = _ct
        _tr[i + 3] = _tp
        _tr[i + 4] = _tt
        _tri += 1


def goto(pan, tilt, vmax=None, amax=None):
    global _tp, _tt, _vmax, _amax
    if vmax is not None and vmax > 0:
        _vmax = float(vmax)
    if amax is not None and amax > 0:
        _amax = float(amax)
    _tp = _clamp(float(pan), _lim[0], _lim[1])
    _tt = _clamp(float(tilt), _lim[2], _lim[3])
    return max(_trap_t(abs(_tp - _cp), _vmax, _amax), _trap_t(abs(_tt - _ct), _vmax, _amax))


def stop():
    global _tp, _tt, _vp, _vt
    _tp = _cp
    _tt = _ct
    _vp = 0.0
    _vt = 0.0


def cur():
    return (_cp, _ct)


def status():
    return (_cp, _ct, _tp, _tt, _vp, _vt, 1 if _moving() else 0)


def wait_done(timeout_ms=15000):
    t0 = time.ticks_ms()
    while _moving():
        if time.ticks_diff(time.ticks_ms(), t0) > timeout_ms:
            return -1
        time.sleep_ms(2)
    return time.ticks_diff(time.ticks_ms(), t0)


def set_speed(vmax, amax):
    global _vmax, _amax
    _vmax = _clamp(float(vmax), 1.0, 180.0)
    _amax = _clamp(float(amax), 1.0, 2000.0)
    return (_vmax, _amax)


def lim(a, b, c, d):
    global _lim, _tp, _tt
    _lim = [float(a), float(b), float(c), float(d)]
    _tp = _clamp(_tp, _lim[0], _lim[1])
    _tt = _clamp(_tt, _lim[2], _lim[3])
    return _lim


def set_invert(on):
    # flip the tilt convention without moving the gimbal
    global _TILT_INVERT, _ct, _tt, _lim
    on = bool(on)
    if on == _TILT_INVERT:
        return _TILT_INVERT
    _ct = 180.0 - _ct
    _tt = 180.0 - _tt
    _lim[2], _lim[3] = 180.0 - _lim[3], 180.0 - _lim[2]
    _TILT_INVERT = on
    _w()
    return _TILT_INVERT


def trace_reset():
    global _tri, _last
    _tri = 0
    _last = time.ticks_ms()


def trace_count():
    return _tri


def trace_dump():
    n = _tri
    for i in range(n):
        b = i * 5
        print("T,%d,%.3f,%.3f,%.3f,%.3f" %
              (int(_tr[b]), _tr[b + 1], _tr[b + 2], _tr[b + 3], _tr[b + 4]))
    print("TEND")


_last = time.ticks_ms()
_tm = Timer(-1)
_tm.init(mode=Timer.PERIODIC, period=_TICK_MS, callback=_tick)
