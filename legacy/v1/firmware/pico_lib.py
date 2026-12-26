"""PC-side serial wrapper for the RP2040 pan/tilt gimbal (firmware/pico_fw.py).

The firmware is non-blocking: goto() only changes the target, a 20 ms timer on the
Pico walks both axes along a trapezoid.  Call wait_done() when you actually need the
motion to finish, or just keep sending new targets (tracking loop).

    pico = Pico()                 # auto-detects the Pico by USB VID:PID 2E8A:0005
    pico.goto(90, 35, 45, 140)    # returns at once
    pico.wait_done()
    print(pico.cur(), pico.status())

Angle convention: tilt is inverted inside the firmware so that a larger tilt means
the camera looks *up*; level is about 35 deg, the ceiling about 90-110 deg.
"""

import os
import sys
import ast
import time

try:
    import serial
    from serial.tools import list_ports
except ImportError:  # fall back to the shared pylibs directory used by the project
    _FALLBACK = os.environ.get(
        "PYLIBS", r"C:\Users\ikaros\Documents\deepseek-harness\default-workspace\camera-capture\pylibs")
    if _FALLBACK not in sys.path:
        sys.path.insert(0, _FALLBACK)
    import serial
    from serial.tools import list_ports

FW_PATH = os.path.join(os.path.dirname(os.path.abspath(__file__)), "pico_fw.py")
PORT = os.environ.get("PICO_PORT", "")
PICO_VID_PID = "2E8A:0005"


def find_port(verbose=False):
    """Return the Pico's COM port, preferring the RP2040 USB CDC VID:PID."""
    cands = []
    try:
        for p in list_ports.comports():
            hwid = (p.hwid or "").upper()
            cands.append((PICO_VID_PID in hwid, p.device))
    except Exception:
        pass
    if PORT:
        cands.insert(0, (True, PORT))
    # USB CDC devices first, then everything else (COM1/Bluetooth are usually noise)
    cands.sort(key=lambda x: not x[0])
    seen = set()
    for _, dev in cands:
        if dev in seen:
            continue
        seen.add(dev)
        try:
            s = serial.Serial(dev, 115200, timeout=0.1, write_timeout=0.5)
        except Exception:
            continue
        try:
            s.write(b"\x03\x03")
            time.sleep(0.15)
            s.reset_input_buffer()
            s.write(b"\x01")
            time.sleep(0.1)
            s.write(b"print('DSH-PICO')\x04")
            t0 = time.time()
            buf = b""
            while time.time() - t0 < 0.8:
                c = s.read(256)
                if c:
                    buf += c
            if b"DSH-PICO" in buf:
                if verbose:
                    print("Pico found on", dev)
                return dev
        except Exception:
            pass
        finally:
            try:
                s.close()
            except Exception:
                pass
    return None


class Pico:
    def __init__(self, port=None, firmware=True):
        self.port = port or find_port()
        if not self.port:
            raise RuntimeError("Pico not found: no USB CDC port answered (check cable / VID:PID %s)"
                               % PICO_VID_PID)
        self.s = serial.Serial(self.port, 115200, timeout=0.1, write_timeout=5)
        time.sleep(0.25)
        self.s.write(b"\x03\x03")     # Ctrl-C: stop a running profile / old REPL line
        time.sleep(0.25)
        self.s.reset_input_buffer()
        self.s.write(b"\x01")         # Ctrl-A: raw REPL (stays there, no soft reboot)
        time.sleep(0.1)
        self.s.reset_input_buffer()
        if firmware:
            self.upload()

    # ---------------------------------------------------------------- raw REPL
    def exec(self, code, wait=3.0):
        self.s.write(code.encode() + b"\x04")
        t0 = time.time()
        buf = b""
        while time.time() - t0 < wait:
            c = self.s.read(4096)
            if c:
                buf += c
                if b"\x04>" in buf:
                    break
        return buf.decode("utf-8", "replace")

    @staticmethod
    def _body(out):
        i = out.find("OK")
        if i < 0:
            return ""
        body = out[i + 2:]
        j = body.find("\x04>")
        if j >= 0:
            body = body[:j]
        return body.replace("\x04", "").replace("\x03", "")

    def _eval(self, code, wait=1.0):
        out = self.exec("print(repr(%s))" % code, wait)
        body = self._body(out)
        lines = [l.strip() for l in body.splitlines() if l.strip()]
        if not lines:
            raise RuntimeError("no reply to %r: %r" % (code, out[-300:]))
        if "Traceback" in out:
            raise RuntimeError("Pico error on %r:\n%s" % (code, out[-500:]))
        return ast.literal_eval(lines[-1])

    # ---------------------------------------------------------------- firmware
    def soft_reboot(self, wait=1.5):
        """Ctrl-D on an empty line: clears every global and timer on the Pico.

        Needed only to recover from a controller that is in a broken state (e.g. a
        zombie timer left by a half-finished upload).  The servos are unpowered for
        ~1 s and the firmware then starts from its default pose (90, 95).
        """
        self.s.write(b"\x02")     # leave raw REPL
        time.sleep(0.15)
        self.s.write(b"\x03")
        time.sleep(0.1)
        self.s.write(b"\x04")     # soft reboot
        time.sleep(wait)
        self.s.reset_input_buffer()
        self.s.write(b"\x01")     # back to raw REPL
        time.sleep(0.15)
        self.s.reset_input_buffer()

    def upload(self, wait=4.0):
        with open(FW_PATH, "r", encoding="utf-8") as f:
            fw = f.read()
        out = self.exec(fw, wait=wait)
        if "Traceback" in out:
            # a half-finished previous upload can leave a broken controller behind;
            # one soft reboot clears every global/timer, then try once more.
            self.soft_reboot()
            out = self.exec(fw, wait=wait)
        if "Traceback" in out:
            raise RuntimeError("firmware upload failed:\n%s" % out[-800:])
        v = self.fw_version()
        if not v.startswith("gimbal-fw"):
            raise RuntimeError("firmware did not start: %r" % v)
        return v

    def fw_version(self):
        return self._eval("ver()", wait=0.8)

    # ---------------------------------------------------------------- motion
    def goto(self, pan, tilt, vmax=45.0, amax=140.0):
        """Non-blocking: set the target, return the planned (from-rest) duration."""
        return self._eval("goto(%.3f, %.3f, %.3f, %.3f)" % (pan, tilt, vmax, amax), wait=0.5)

    def stop(self):
        self.exec("stop()", wait=0.3)

    def wait_done(self, timeout_ms=15000):
        """Block until both axes have settled; returns ms spent (or -1 on timeout)."""
        return self._eval("wait_done(%d)" % int(timeout_ms), wait=timeout_ms / 1000.0 + 2.0)

    def cur(self):
        return self._eval("cur()", wait=0.8)

    def status(self):
        return self._eval("status()", wait=0.8)

    def moving(self):
        st = self.status()
        return bool(st[6])

    def set_limits(self, pan_lo, pan_hi, tilt_lo, tilt_hi):
        return self._eval("lim(%.2f, %.2f, %.2f, %.2f)" % (pan_lo, pan_hi, tilt_lo, tilt_hi), wait=0.5)

    def set_speed(self, vmax, amax):
        return self._eval("set_speed(%.2f, %.2f)" % (vmax, amax), wait=0.5)

    def set_invert(self, on=True):
        return self._eval("set_invert(%r)" % bool(on), wait=0.5)

    # ---------------------------------------------------------------- trace
    def trace_reset(self):
        self.exec("trace_reset()", wait=0.3)

    def trace(self):
        """Return [(t_ms, pan, tilt, tgt_pan, tgt_tilt), ...] from the Pico ring buffer."""
        out = self.exec("trace_dump()", wait=8.0)
        body = self._body(out)
        rows = []
        for line in body.splitlines():
            line = line.strip()
            if not line.startswith("T,"):
                continue
            p = line.split(",")
            if len(p) != 6:
                continue
            try:
                rows.append((int(p[1]), float(p[2]), float(p[3]), float(p[4]), float(p[5])))
            except ValueError:
                continue
        return rows

    def close(self):
        try:
            self.s.write(b"\x02")   # leave raw REPL (the timer keeps running)
            time.sleep(0.05)
        except Exception:
            pass
        try:
            self.s.close()
        except Exception:
            pass


if __name__ == "__main__":
    p = Pico()
    print("port", p.port, "fw", p.fw_version())
    print("cur", p.cur())
    print("status", p.status())
    print("limits", p.set_limits(12, 168, 22, 158))
    print("invert", p.set_invert(True))
    p.close()
