#!/usr/bin/env python3
"""gimbald - hardware owner for the DSH noema see organ.

The rig root (firmware/, models/yunet.onnx, calibration scripts) is resolved
from NOEMA_SEE_ROOT, falling back to <repo>/input/see relative to this file.

Speaks newline-delimited JSON-RPC on stdin/stdout.  stdout is protocol only;
every log line goes to a JSONL file (and warnings/errors to stderr).

Startup is lazy: the Pico is discovered/opened in a background thread, the camera
is opened on the first camera verb.  Both are supervised and reconnected by
identity (Pico: USB serial / VID:PID 2E8A:0005, camera: index scan + frame probe).

Protocol v1 methods: hello, status, look, observe, capture, stop,
lease.renew, lease.revoke, shutdown.
"""

from __future__ import annotations

import argparse
import base64
import json
import os
import sys
import threading
import time
import traceback
from collections import deque
from datetime import datetime, timezone
from pathlib import Path

RIG_ROOT = Path(os.environ.get("NOEMA_SEE_ROOT") or (Path(__file__).resolve().parents[3] / "input" / "see"))
sys.path.insert(0, str(RIG_ROOT / "firmware"))
_PYLIBS_CANDIDATES = [
    os.environ.get("PYLIBS"),
    r"C:\Users\ikaros\Documents\deepseek-harness\default-workspace\camera-capture\pylibs",
    str(RIG_ROOT / "pylibs"),
]
for _candidate in _PYLIBS_CANDIDATES:
    if _candidate and Path(_candidate).is_dir():
        sys.path.insert(0, _candidate)
        break

try:
    import cv2
    import numpy as np
    import serial
    from serial.tools import list_ports
    from pico_lib import Pico
except Exception as exc:  # pragma: no cover - startup diagnostics
    print("[gimbald] fatal import: %s\n%s" % (exc, traceback.format_exc()), file=sys.stderr, flush=True)
    raise

PROTOCOL = 1
VERSION = "0.1.0"
PICO_VID_PID = "2E8A:0005"
FW_DIR = RIG_ROOT / "firmware"
MODEL = RIG_ROOT / "models" / "yunet.onnx"
ROT = cv2.ROTATE_90_CLOCKWISE
ROLL_DEG = 20.0
FRAME_W, FRAME_H = 640, 480


# --------------------------------------------------------------------------- log
class JsonLogger:
    def __init__(self, directory: str, run_id: str, level: str = "info"):
        self.dir = Path(directory)
        self.run_id = run_id
        self.level = level
        self.path = self.dir / "daemon.jsonl"
        self.lock = threading.Lock()
        self.count = 0
        self.disabled = False
        try:
            self.dir.mkdir(parents=True, exist_ok=True)
            self.f = open(self.path, "a", encoding="utf-8")
        except Exception as exc:
            self.disabled = True
            self.f = None
            print("[gimbald] cannot open log file %s: %s" % (self.path, exc), file=sys.stderr, flush=True)
        self._stderr("[gimbald] daemon.start pid=%d runId=%s log=%s" % (os.getpid(), run_id, self.path))

    def _stderr(self, text: str) -> None:
        try:
            print(text, file=sys.stderr, flush=True)
        except Exception:
            pass

    def _rotate(self) -> None:
        try:
            if self.f is None or self.path.stat().st_size < 5 * 1024 * 1024:
                return
            self.f.close()
            for i in range(4, 0, -1):
                src = self.path.with_suffix(".jsonl.%d" % i)
                dst = self.path.with_suffix(".jsonl.%d" % (i + 1))
                if src.exists():
                    os.replace(src, dst)
            os.replace(self.path, self.path.with_suffix(".jsonl.1"))
            self.f = open(self.path, "a", encoding="utf-8")
        except Exception:
            pass

    def log(self, level: str, event: str, **fields) -> None:
        rec = {
            "ts": datetime.now(timezone.utc).isoformat(timespec="milliseconds").replace("+00:00", "Z"),
            "level": level,
            "component": "daemon",
            "event": event,
            "runId": self.run_id,
        }
        rec.update({k: v for k, v in fields.items() if v is not None})
        line = json.dumps(rec, ensure_ascii=False, default=str)
        with self.lock:
            if self.f is not None and not self.disabled:
                try:
                    self.f.write(line + "\n")
                    self.f.flush()
                    self.count += 1
                    if self.count % 64 == 0:
                        self._rotate()
                except Exception:
                    self.disabled = True
        if level in ("warn", "error"):
            tail = json.dumps({k: v for k, v in fields.items() if k not in ("detail", "traceback")},
                              ensure_ascii=False, default=str)
            self._stderr("[gimbald] %s %s %s" % (level, event, tail[:600]))

    def debug(self, event, **f): self.log("debug", event, **f)
    def info(self, event, **f): self.log("info", event, **f)
    def warn(self, event, **f): self.log("warn", event, **f)
    def error(self, event, **f): self.log("error", event, **f)

    def close(self) -> None:
        with self.lock:
            try:
                if self.f is not None:
                    self.f.flush()
                    self.f.close()
                    self.f = None
            except Exception:
                pass


# ------------------------------------------------------------------------ errors
class RpcError(Exception):
    def __init__(self, code: str, message: str, data=None):
        super().__init__(message)
        self.code = code
        self.message = message
        self.data = data or {}


# ---------------------------------------------------------------------- device io
def _port_label(p) -> str:
    return "%s %s" % (p.device, p.hwid or "")


def find_pico(log: JsonLogger, cached_serial=None, cached_port=None):
    """Return a port info object for the Pico, or None.  Identity beats COM number."""
    try:
        ports = list(list_ports.comports())
    except Exception as exc:
        log.warn("pico.discover.error", error=str(exc))
        return None
    log.info("pico.discover.start", ports=[_port_label(p) for p in ports],
             cachedSerial=cached_serial, cachedPort=cached_port)
    by_serial = None
    by_vid = None
    by_cached = None
    for p in ports:
        hwid = (p.hwid or "").upper()
        if cached_serial and p.serial_number == cached_serial:
            by_serial = p
        if PICO_VID_PID in hwid:
            by_vid = by_vid or p
        if cached_port and p.device == cached_port:
            by_cached = p
    chosen = by_serial or by_vid or by_cached
    if chosen is not None:
        log.info("pico.discover.found", port=chosen.device, serial=chosen.serial_number,
                 hwid=chosen.hwid, via=("serial" if chosen is by_serial else "vid" if chosen is by_vid else "cached"))
        return chosen
    # last resort: probe every COM port (bounded)
    for p in ports:
        t0 = time.time()
        try:
            ok = probe_pico_port(p.device)
        except Exception:
            ok = False
        log.debug("pico.discover.probe", port=p.device, ok=ok, latencyMs=int((time.time() - t0) * 1000))
        if ok:
            log.info("pico.discover.found", port=p.device, serial=p.serial_number, hwid=p.hwid, via="probe")
            return p
    log.warn("pico.discover.none", ports=[_port_label(p) for p in ports])
    return None


def probe_pico_port(port: str) -> bool:
    s = serial.Serial(port, 115200, timeout=0.12, write_timeout=0.3)
    try:
        s.write(b"\x03\x03")
        time.sleep(0.15)
        s.reset_input_buffer()
        s.write(b"\x01")
        time.sleep(0.05)
        s.write(b"print(ver())\x04")
        t0 = time.time()
        buf = b""
        while time.time() - t0 < 0.7:
            chunk = s.read(256)
            if chunk:
                buf += chunk
                if b"\x04>" in buf:
                    break
        return b"gimbal-fw" in buf
    finally:
        try:
            s.close()
        except Exception:
            pass


# ------------------------------------------------------------------------ camera
class Camera:
    def __init__(self, log: JsonLogger, index=None):
        self.log = log
        self.index = index
        self.cap = None
        self.state = "offline"
        self.ring = deque(maxlen=10)
        self.lock = threading.RLock()
        self._stop = threading.Event()
        self._thread = None
        self._ready = threading.Event()
        self.fps = 0.0
        self.last_error = None
        self.reconnects = 0
        self._frames = 0
        self._fps_t0 = time.time()

    # -- lifecycle
    def ensure(self, timeout=6.0):
        with self.lock:
            if self.state == "ready" and self.cap is not None:
                return
            if self._thread is None or not self._thread.is_alive():
                self._thread = threading.Thread(target=self._loop, daemon=True)
                self._thread.start()
        if not self._ready.wait(timeout):
            raise RpcError("CAMERA_OFFLINE", "camera did not become ready", {"state": self.state})

    def close(self):
        self._stop.set()
        with self.lock:
            if self.cap is not None:
                try:
                    self.cap.release()
                except Exception:
                    pass
                self.cap = None
            self.state = "offline"

    def _open(self) -> bool:
        candidates = [self.index] if self.index is not None else []
        candidates += [i for i in range(0, 5) if i not in candidates]
        for idx in candidates:
            t0 = time.time()
            cap = None
            try:
                cap = cv2.VideoCapture(idx, cv2.CAP_DSHOW)
                if not cap.isOpened():
                    raise RuntimeError("isOpened() false")
                cap.set(cv2.CAP_PROP_FRAME_WIDTH, FRAME_W)
                cap.set(cv2.CAP_PROP_FRAME_HEIGHT, FRAME_H)
                ok = False
                frame = None
                for _ in range(4):
                    ok, frame = cap.read()
                    if ok and frame is not None:
                        break
                if not ok or frame is None:
                    raise RuntimeError("no frame after open")
                if float(frame.mean()) <= 3.0:
                    raise RuntimeError("black frame (mean %.1f)" % float(frame.mean()))
                with self.lock:
                    self.cap = cap
                    self.index = idx
                    self.state = "ready"
                    self.last_error = None
                self._ready.set()
                self.log.info("camera.open.ok", index=idx, size=[int(frame.shape[1]), int(frame.shape[0])],
                              mean=round(float(frame.mean()), 1), openMs=int((time.time() - t0) * 1000))
                return True
            except Exception as exc:
                self.last_error = str(exc)
                self.log.warn("camera.open.fail", index=idx, error=str(exc),
                              openMs=int((time.time() - t0) * 1000))
                try:
                    if cap is not None:
                        cap.release()
                except Exception:
                    pass
        self.state = "offline"
        self._ready.clear()
        return False

    def _loop(self):
        fails = 0
        backoff = [0.5, 1.0, 2.0, 5.0]
        attempt = 0
        while not self._stop.is_set():
            with self.lock:
                cap = self.cap
            if cap is None:
                if self._open():
                    fails = 0
                    attempt = 0
                else:
                    time.sleep(backoff[min(attempt, len(backoff) - 1)])
                    attempt += 1
                continue
            try:
                ok, frame = cap.read()
                if not ok or frame is None:
                    raise RuntimeError("read failed")
                ts = time.time()
                with self.lock:
                    self.ring.append((ts, frame))
                    self._frames += 1
                    if ts - self._fps_t0 >= 1.0:
                        self.fps = self._frames / (ts - self._fps_t0)
                        self._frames = 0
                        self._fps_t0 = ts
                fails = 0
            except Exception as exc:
                fails += 1
                if fails >= 5:
                    self.log.warn("camera.lost", error=str(exc), fails=fails)
                    with self.lock:
                        self.state = "offline"
                        try:
                            cap.release()
                        except Exception:
                            pass
                        self.cap = None
                    self.reconnects += 1
                    fails = 0

    # -- frames
    def latest(self, max_age=0.35):
        with self.lock:
            if not self.ring:
                return None
            ts, frame = self.ring[-1]
        if time.time() - ts > max_age:
            return None
        return ts, frame

    def wait_frame(self, max_age=0.4, timeout=1.0):
        t0 = time.time()
        while time.time() - t0 < timeout:
            got = self.latest(max_age)
            if got is not None:
                return got
            time.sleep(0.01)
        return None


# ------------------------------------------------------------------- perception
def gray_small(frame):
    g = cv2.rotate(frame, ROT)
    g = cv2.cvtColor(g, cv2.COLOR_BGR2GRAY)
    return cv2.resize(g, (160, 120)).astype(np.int16)


def frame_diff(a, b):
    return float(np.mean(np.abs(a - b)))


class Detector:
    def __init__(self, log: JsonLogger):
        self.log = log
        self.det = None
        if MODEL.exists():
            try:
                self.det = cv2.FaceDetectorYN.create(str(MODEL), "", (480, 640), 0.6, 0.3, 5000)
                self.log.info("detector.ready", model=str(MODEL))
            except Exception as exc:
                self.log.warn("detector.fail", error=str(exc))

    def detect(self, frame):
        if self.det is None:
            return []
        img = cv2.rotate(frame, ROT)
        h, w = img.shape[:2]
        self.det.setInputSize((w, h))
        try:
            _, faces = self.det.detect(img)
        except Exception as exc:
            self.log.warn("detector.error", error=str(exc))
            return []
        out = []
        if faces is None:
            return out
        for f in faces:
            x, y, fw, fh = float(f[0]), float(f[1]), float(f[2]), float(f[3])
            score = float(f[-1])
            out.append({
                "x": round(x, 1), "y": round(y, 1), "w": round(fw, 1), "h": round(fh, 1),
                "cx": round((x + fw / 2) / w, 4), "cy": round((y + fh / 2) / h, 4),
                "score": round(score, 3),
            })
        out.sort(key=lambda r: r["score"], reverse=True)
        return out


# ------------------------------------------------------------------- pico
class PicoManager:
    def __init__(self, log: JsonLogger, cfg):
        self.log = log
        self.cfg = cfg
        self.lock = threading.RLock()
        self.dev = None
        self.port = None
        self.serial = None
        self.fw = None
        self.state = "offline"
        self.ready = threading.Event()
        self._stop = threading.Event()
        self._thread = None
        self.last_error = None
        self.reconnects = 0
        self._last_pose = None
        self._state = self._load_state()

    def _state_path(self) -> Path:
        home = os.environ.get("DSH_HOME") or str(Path.home() / ".dsh")
        return Path(home) / "cache" / "dsh-noema-see" / "device.json"

    def _load_state(self):
        try:
            return json.loads(self._state_path().read_text(encoding="utf-8"))
        except Exception:
            return {}

    def _save_state(self):
        try:
            p = self._state_path()
            p.parent.mkdir(parents=True, exist_ok=True)
            p.write_text(json.dumps({"picoSerial": self.serial, "lastPort": self.port,
                                     "cameraIndex": self.cfg.get("cameraIndex"),
                                     "updatedAt": datetime.now().astimezone().isoformat()}, indent=2),
                         encoding="utf-8")
        except Exception:
            pass

    def start(self):
        self._thread = threading.Thread(target=self._loop, daemon=True)
        self._thread.start()

    def _loop(self):
        backoff = [0.5, 1.0, 2.0, 5.0, 10.0]
        attempt = 0
        while not self._stop.is_set():
            if self.dev is None:
                try:
                    self._connect()
                    attempt = 0
                except Exception as exc:
                    self.last_error = str(exc)
                    self.state = "connecting"
                    self.log.warn("pico.connect.fail", error=str(exc),
                                  backoffMs=int(backoff[min(attempt, len(backoff) - 1)] * 1000))
                    attempt += 1
                    time.sleep(backoff[min(attempt - 1, len(backoff) - 1)])
            else:
                try:
                    with self.lock:
                        self.dev.cur()
                except Exception as exc:
                    self.last_error = str(exc)
                    self.log.warn("pico.lost", error=str(exc))
                    self._teardown()
                    attempt = 0
                time.sleep(1.0)

    def _connect(self):
        info = find_pico(self.log, self._state.get("picoSerial"), self._state.get("lastPort"))
        if info is None:
            raise RpcError("PICO_NOT_FOUND", "no Pico found (VID:PID %s)" % PICO_VID_PID)
        old_port = self._state.get("lastPort")
        if old_port and old_port != info.device:
            self.log.warn("pico.port.changed", old=old_port, new=info.device, serial=info.serial_number)
        t0 = time.time()
        dev = Pico(info.device)
        self.port = info.device
        self.serial = info.serial_number
        self.fw = dev.fw_version()
        dev.set_limits(*self.cfg["limits"])
        dev.set_invert(True)
        dev.set_speed(*self.cfg["speed"])
        cur = dev.cur()
        with self.lock:
            self.dev = dev
        self.state = "ready"
        self.ready.set()
        self.last_error = None
        self._last_pose = (round(cur[0], 3), round(cur[1], 3))
        self.reconnects += 1 if self.fw else 0
        self.log.info("pico.ready", port=self.port, serial=self.serial, fw=self.fw,
                      pose=[round(cur[0], 2), round(cur[1], 2)],
                      limits=self.cfg["limits"], connectMs=int((time.time() - t0) * 1000))
        self._state["picoSerial"] = self.serial
        self._state["lastPort"] = self.port
        self._save_state()

    def _teardown(self):
        with self.lock:
            dev, self.dev = self.dev, None
        if dev is not None:
            try:
                dev.stop()
            except Exception:
                pass
            try:
                dev.close()
            except Exception:
                pass
        self.state = "offline"
        self.ready.clear()

    def wait_ready(self, timeout=8.0):
        if self.dev is not None:
            return True
        return self.ready.wait(timeout)

    def call(self, fn, *args, **kwargs):
        if self.dev is None:
            if not self.wait_ready(3.0):
                raise RpcError("DEVICE_OFFLINE", "Pico is offline", {"state": self.state,
                                                                     "lastError": self.last_error})
        with self.lock:
            try:
                return fn(self.dev, *args, **kwargs)
            except Exception as exc:
                self.last_error = str(exc)
                raise RpcError("DEVICE_OFFLINE", "Pico call failed: %s" % exc,
                               {"state": self.state, "lastError": self.last_error}) from exc

    def pose(self):
        """Fast, non-blocking pose read for status/hello; falls back to the last value."""
        if self.dev is None:
            return self._last_pose
        if not self.lock.acquire(timeout=0.2):
            return self._last_pose
        try:
            p = self.dev.cur()
            self._last_pose = (round(p[0], 3), round(p[1], 3))
            return p
        except Exception:
            return self._last_pose
        finally:
            self.lock.release()

    def stop(self):
        try:
            self.call(lambda d: d.stop())
        except Exception:
            pass

    def close(self):
        self._stop.set()
        self._teardown()


# ------------------------------------------------------------------- stability
class Stability:
    def __init__(self, cam: Camera, log: JsonLogger):
        self.cam = cam
        self.log = log
        self.noise = 1.5
        self.threshold = 2.4
        self.measured = False

    def measure(self, frames=12):
        prev = None
        prev_ts = None
        ds = []
        for _ in range(frames):
            got = self.cam.wait_frame(timeout=0.5)
            if got is None:
                continue
            ts, frame = got
            if prev_ts is not None and abs(ts - prev_ts) < 1e-6:
                time.sleep(0.01)
                continue
            prev_ts = ts
            g = gray_small(frame)
            if prev is not None:
                ds.append(frame_diff(g, prev))
            prev = g
        if ds:
            ds.sort()
            self.noise = ds[len(ds) // 2]
        self.threshold = max(1.8, 1.6 * self.noise)
        self.measured = True
        self.log.info("stability.measured", noise=round(self.noise, 2), threshold=round(self.threshold, 2))
        return self.noise, self.threshold

    def wait(self, max_s=6.0, need=3):
        if not self.measured:
            self.measure()
        prev = None
        prev_ts = None
        stable = 0
        t0 = time.time()
        while time.time() - t0 < max_s:
            got = self.cam.wait_frame(timeout=0.3)
            if got is None:
                raise RpcError("CAMERA_OFFLINE", "no frame while waiting for stability")
            ts, frame = got
            if prev_ts is not None and abs(ts - prev_ts) < 1e-6:
                time.sleep(0.01)
                continue
            prev_ts = ts
            g = gray_small(frame)
            if prev is not None:
                d = frame_diff(g, prev)
                stable = stable + 1 if d < self.threshold else 0
            prev = g
            if stable >= need:
                return time.time() - t0
        raise RpcError("TIMEOUT", "scene did not settle within %.1f s" % max_s,
                       {"threshold": self.threshold, "noise": self.noise})


# ----------------------------------------------------------------------- daemon
class Daemon:
    def __init__(self, args):
        self.run_id = args.run_id
        self.log = JsonLogger(args.log_dir, self.run_id)
        cfg = {
            "limits": args.limits,
            "speed": [args.vmax, args.amax],
            "cameraIndex": args.camera,
        }
        self.pico = PicoManager(self.log, cfg)
        self.cam = Camera(self.log, args.camera)
        self.det = Detector(self.log)
        self.stab = Stability(self.cam, self.log)
        self.motion_lock = threading.RLock()
        self.lease_lock = threading.Lock()
        self.lease = None
        self.stop_event = threading.Event()
        self.cancel_ids = set()
        self.counters = {"verbs": 0, "errors": 0, "busy": 0, "expired": 0,
                         "daemonRestarts": 0, "picoReconnects": 0, "cameraReconnects": 0,
                         "deviceDowntimeMs": 0}
        self.started_at = time.time()
        self.version = VERSION
        self._watch = threading.Thread(target=self._watchdog, daemon=True)

    def start(self):
        self.pico.start()
        self._watch.start()
        self.log.info("daemon.ready", protocol=PROTOCOL, version=self.version, pid=os.getpid(),
                      logFile=str(self.log.path))

    def _watchdog(self):
        while not self.stop_event.is_set():
            time.sleep(0.5)
            with self.lease_lock:
                lease = self.lease
            if lease and time.time() > lease.get("expiresAt", 0):
                self.counters["expired"] += 1
                self.log.warn("lease.expired", lease=lease.get("token", "")[:8],
                              purpose=lease.get("purpose"))
                with self.lease_lock:
                    self.lease = None
                self.pico.stop()
                self.stop_camera_modes()

    def stop_camera_modes(self):
        pass  # tracking/scan are P2

    # -- lease helpers
    def authorize(self, params, mirror=True):
        """Validate a Host lease.  With mirror=True the daemon remembers it as the
        motion dead-man's switch: if the owner disappears the watchdog stops the
        gimbal.  Read-only verbs pass mirror=False so a shared observe never
        disturbs the motion lease.  The Host owns arbitration; the daemon mirror is
        defence in depth, not a second lock."""
        token = params.get("lease")
        if not token:
            return None
        now = time.time()
        expiry = float(params.get("leaseExpiresAt") or 0)
        if expiry and expiry <= now:
            raise RpcError("LEASE_EXPIRED", "lease was already expired when the command arrived")
        if not mirror:
            return None
        with self.lease_lock:
            self.lease = {"token": token,
                          "expiresAt": expiry or now + 5,
                          "purpose": params.get("purpose") or "verb"}
            return self.lease

    # -- methods
    def hello(self, params):
        self.log.info("daemon.hello", client=params.get("client"), protocol=params.get("protocol"))
        return {
            "protocol": PROTOCOL,
            "version": self.version,
            "pid": os.getpid(),
            "logFile": str(self.log.path),
            "pico": {
                "state": self.pico.state if self.pico.dev is not None else "connecting",
                "port": self.pico.port,
                "serial": self.pico.serial,
                "fw": self.pico.fw,
                "pose": self.pico.pose(),
                "lastError": self.pico.last_error,
            },
            "camera": {"state": self.cam.state, "index": self.cam.index, "fps": round(self.cam.fps, 1)},
        }

    def status(self, params):
        pose = self.pico.pose()
        with self.lease_lock:
            lease = dict(self.lease) if self.lease else None
        if lease:
            lease["expiresInMs"] = max(0, int((lease.get("expiresAt", 0) - time.time()) * 1000))
            lease.pop("expiresAt", None)
            lease["token"] = lease.get("token", "")[:8]
        return {
            "daemon": {"pid": os.getpid(), "uptimeMs": int((time.time() - self.started_at) * 1000),
                       "version": self.version},
            "pico": {"state": self.pico.state if self.pico.dev is not None else "offline",
                     "port": self.pico.port, "serial": self.pico.serial, "fw": self.pico.fw,
                     "pose": pose, "lastError": self.pico.last_error},
            "camera": {"state": self.cam.state, "index": self.cam.index,
                       "fps": round(self.cam.fps, 1), "lastError": self.cam.last_error},
            "mode": "idle",
            "lease": lease,
            "counters": dict(self.counters),
            "rollDeg": ROLL_DEG,
        }

    def look(self, params):
        self.authorize(params)
        pan = float(params["pan"])
        tilt = float(params["tilt"])
        vmax = float(params.get("vmax") or 45)
        amax = float(params.get("amax") or 140)
        t0 = time.time()
        with self.motion_lock:
            self.counters["verbs"] += 1
            self.log.info("verb.start", verb="look", pan=pan, tilt=tilt, vmax=vmax, amax=amax,
                          callId=params.get("callId"), lease=str(params.get("lease", ""))[:8])
            self.pico.call(lambda d: d.goto(pan, tilt, vmax, amax))
            waited = self.pico.call(lambda d: d.wait_done(int(params.get("timeoutMs") or 30000)))
            if waited == -1:
                self.pico.stop()
                raise RpcError("TIMEOUT", "motion did not settle")
            pose = self.pico.call(lambda d: d.cur())
            self.pico._last_pose = (round(pose[0], 3), round(pose[1], 3))
        dur = int((time.time() - t0) * 1000)
        self.log.info("verb.end", verb="look", durationMs=dur, pose=[round(pose[0], 2), round(pose[1], 2)],
                      callId=params.get("callId"))
        return {"pose": {"pan": round(pose[0], 3), "tilt": round(pose[1], 3)}, "durationMs": dur}

    def observe(self, params):
        self.authorize(params, mirror=False)
        self.cam.ensure()
        got = self.cam.wait_frame(timeout=1.0)
        if got is None:
            raise RpcError("CAMERA_OFFLINE", "no fresh frame")
        ts, frame = got
        faces = self.det.detect(frame)
        image = None
        if params.get("image", True):
            img = cv2.rotate(frame, ROT)
            image = self._encode(img)
        pose = self.pico.pose()
        self.log.info("verb.end", verb="observe", faces=len(faces),
                      frameAgeMs=int((time.time() - ts) * 1000), callId=params.get("callId"))
        return {
            "ts": datetime.fromtimestamp(ts).astimezone().isoformat(timespec="milliseconds"),
            "frameAgeMs": int((time.time() - ts) * 1000),
            "pose": None if pose is None else {"pan": round(pose[0], 3), "tilt": round(pose[1], 3)},
            "faces": faces,
            "stable": None,
            "image": image,
            "rollDeg": ROLL_DEG,
        }

    def capture(self, params):
        self.authorize(params)
        self.cam.ensure()
        t0 = time.time()
        with self.motion_lock:
            self.counters["verbs"] += 1
            settle = self.stab.wait(max_s=float(params.get("settleMaxS") or 6.0))
            n = int(params.get("frames") or 7)
            frames = []
            for _ in range(n):
                got = self.cam.wait_frame(timeout=0.5)
                if got is not None:
                    frames.append(got[1])
            if not frames:
                raise RpcError("CAMERA_OFFLINE", "no frames for capture")
            stack = np.stack(frames).astype(np.float32)
            ref = np.median(stack, axis=0)
            keep = [fr for fr, raw in zip(frames, stack) if float(np.mean(np.abs(raw - ref))) < 6.0]
            if len(keep) < 3:
                keep = frames
            out = np.median(np.stack(keep).astype(np.float32), axis=0).astype(np.uint8)
        img = cv2.rotate(out, ROT)
        image = self._encode(img)
        pose = self.pico.pose()
        dur = int((time.time() - t0) * 1000)
        self.log.info("verb.end", verb="capture", kept=len(keep), total=len(frames),
                      settleMs=int(settle * 1000), durationMs=dur, callId=params.get("callId"))
        return {"pose": None if pose is None else {"pan": round(pose[0], 3), "tilt": round(pose[1], 3)},
                "settleMs": int(settle * 1000), "durationMs": dur, "kept": len(keep),
                "image": image, "rollDeg": ROLL_DEG}

    def stop(self, params):
        self.log.warn("verb.stop", by=params.get("by"), callId=params.get("callId"))
        self.pico.stop()
        with self.lease_lock:
            self.lease = None
        return {"stopped": True}

    def lease_renew(self, params):
        token = params.get("lease")
        with self.lease_lock:
            if self.lease is None or self.lease.get("token") != token:
                raise RpcError("LEASE_STALE", "cannot renew: no such lease")
            self.lease["expiresAt"] = float(params.get("expiresAt") or time.time() + 10)
            exp = self.lease["expiresAt"]
        return {"expiresAt": exp}

    def lease_revoke(self, params):
        token = params.get("lease")
        with self.lease_lock:
            if self.lease is not None and (token is None or self.lease.get("token") == token):
                self.lease = None
        return {"revoked": True}

    def _encode(self, img):
        ok, buf = cv2.imencode(".jpg", img, [int(cv2.IMWRITE_JPEG_QUALITY), 85])
        if not ok:
            raise RpcError("ENCODE_FAILED", "JPEG encode failed")
        return {"b64": base64.b64encode(buf.tobytes()).decode("ascii"),
                "mediaType": "image/jpeg", "width": int(img.shape[1]), "height": int(img.shape[0]),
                "bytes": int(buf.size)}

    def shutdown(self, params):
        self.log.info("daemon.shutdown", reason=params.get("reason"))
        self.stop_event.set()
        self.cam.close()
        self.pico.close()
        return {"bye": True}

    def dispatch(self, method, params):
        table = {
            "hello": self.hello, "status": self.status, "look": self.look,
            "observe": self.observe, "capture": self.capture, "stop": self.stop,
            "lease.renew": self.lease_renew, "lease.revoke": self.lease_revoke,
            "shutdown": self.shutdown,
        }
        fn = table.get(method)
        if fn is None:
            raise RpcError("UNSUPPORTED", "unknown method %r" % method)
        return fn(params)


# ------------------------------------------------------------------- selftest
def selftest(daemon: Daemon) -> int:
    def summary(value):
        if not isinstance(value, dict):
            return value
        out = dict(value)
        img = out.get("image")
        if isinstance(img, dict):
            out["image"] = {k: v for k, v in img.items() if k != "b64"}
            out["image"]["hasB64"] = bool(img.get("b64"))
        return out

    def step(name, fn):
        t0 = time.time()
        try:
            result = fn()
            print(json.dumps({"step": name, "ok": True, "ms": int((time.time() - t0) * 1000),
                              "result": summary(result)}, ensure_ascii=False), flush=True)
            return result
        except Exception as exc:
            print(json.dumps({"step": name, "ok": False, "ms": int((time.time() - t0) * 1000),
                              "error": str(exc)}, ensure_ascii=False), flush=True)
            raise

    try:
        daemon.start()
        if not daemon.pico.wait_ready(10.0):
            raise RuntimeError("pico not ready: %s" % daemon.pico.last_error)
        step("hello", lambda: daemon.hello({"client": "selftest"}))
        step("status", lambda: daemon.status({}))
        lease = {"lease": "selftest01", "leaseExpiresAt": time.time() + 120,
                 "purpose": "selftest", "callId": "selftest"}
        step("look", lambda: daemon.look(dict(lease, pan=90, tilt=35)))
        step("status2", lambda: daemon.status({}))
        step("observe", lambda: daemon.observe(dict(lease, image=False)))
        step("capture", lambda: daemon.capture(dict(lease, frames=5)))
        step("stop", lambda: daemon.stop({"by": "selftest"}))
        step("shutdown", lambda: daemon.shutdown({"reason": "selftest"}))
        return 0
    except Exception:
        traceback.print_exc()
        return 1
    finally:
        daemon.stop_event.set()
        daemon.cam.close()
        daemon.pico.close()
        daemon.log.close()


# ---------------------------------------------------------------------- stdio
def main(argv=None):
    ap = argparse.ArgumentParser()
    ap.add_argument("--stdio", action="store_true")
    ap.add_argument("--selftest", action="store_true")
    ap.add_argument("--log-dir", default=str(Path(os.environ.get("DSH_HOME", Path.home() / ".dsh")) / "logs" / "dsh-noema-see"))
    ap.add_argument("--run-id", default=os.urandom(4).hex())
    ap.add_argument("--camera", type=int, default=None)
    ap.add_argument("--limits", type=float, nargs=4, default=[12, 168, 22, 158])
    ap.add_argument("--vmax", type=float, default=45)
    ap.add_argument("--amax", type=float, default=140)
    args = ap.parse_args(argv)
    args.limits = tuple(args.limits)

    daemon = Daemon(args)
    if args.selftest:
        raise SystemExit(selftest(daemon))
    daemon.start()
    out_lock = threading.Lock()

    def send(obj):
        line = json.dumps(obj, ensure_ascii=False, default=str)
        with out_lock:
            sys.stdout.write(line + "\n")
            sys.stdout.flush()

    workers = []
    try:
        for raw in sys.stdin:
            raw = raw.strip()
            if not raw:
                continue
            t0 = time.time()
            try:
                req = json.loads(raw)
            except Exception:
                daemon.log.warn("protocol.bad_json", line=raw[:200])
                continue
            rid = req.get("id")
            method = req.get("method")
            params = req.get("params") or {}
            daemon.log.debug("daemon.request", rid=rid, method=method, bytes=len(raw))
            try:
                result = daemon.dispatch(method, params)
                send({"id": rid, "ok": True, "result": result})
                daemon.log.debug("daemon.response", rid=rid, ok=True,
                                 durationMs=int((time.time() - t0) * 1000))
            except RpcError as exc:
                daemon.counters["errors"] += 1
                send({"id": rid, "ok": False, "error": {"code": exc.code, "message": exc.message, "data": exc.data}})
                daemon.log.warn("daemon.response", rid=rid, ok=False, code=exc.code,
                                durationMs=int((time.time() - t0) * 1000))
            except Exception as exc:
                daemon.counters["errors"] += 1
                send({"id": rid, "ok": False, "error": {"code": "INTERNAL", "message": str(exc)}})
                daemon.log.error("daemon.response", rid=rid, ok=False, code="INTERNAL",
                                 error=str(exc), traceback=traceback.format_exc()[-2000:])
            if method == "shutdown":
                break
    finally:
        daemon.stop_event.set()
        daemon.cam.close()
        daemon.pico.close()
        daemon.log.info("daemon.exit", uptimeMs=int((time.time() - daemon.started_at) * 1000))
        daemon.log.close()


if __name__ == "__main__":
    main()
