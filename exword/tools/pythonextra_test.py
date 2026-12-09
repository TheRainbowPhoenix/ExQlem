#!/usr/bin/env python3
"""Boot a real PythonExtra HH3, select hello.py, and prove execution by pixels."""
import argparse
import json
from pathlib import Path
import socket
import subprocess
import tempfile
import time


class Qmp:
    def __init__(self, path):
        self.socket = socket.socket(socket.AF_UNIX)
        self.socket.settimeout(4)
        self.socket.connect(str(path))
        self.stream = self.socket.makefile("rwb")
        greeting = json.loads(self.stream.readline())
        if "QMP" not in greeting:
            raise RuntimeError(f"Bad QMP greeting: {greeting}")
        self.call("qmp_capabilities")

    def call(self, name, **args):
        self.stream.write(json.dumps({"execute": name, "arguments": args}).encode() + b"\n")
        self.stream.flush()
        while True:
            line = self.stream.readline()
            if not line:
                raise RuntimeError("QMP disconnected")
            result = json.loads(line)
            if "error" in result:
                raise RuntimeError(str(result["error"]))
            if "return" in result:
                return result["return"]

    def key(self, key):
        self.call("send-key", keys=[{"type": "qcode", "data": key}], **{"hold-time": 150})

    def close(self):
        self.stream.close()
        self.socket.close()


def matches(path):
    # QEMU writes raw P6 RGB. Exact marker interior + background, not
    # merely a different frame or proof that the file was opened.
    with path.open("rb") as f:
        if f.readline().strip() != b"P6":
            return False
        if f.readline().strip() != b"320 528" or f.readline().strip() != b"255":
            return False
        data = f.read()
    if len(data) != 320 * 528 * 3:
        return False

    def pixel(x, y):
        i = (y * 320 + x) * 3
        return tuple(data[i:i+3])

    return (all(pixel(x, y) == (255, 0, 255)
                for x, y in ((9, 9), (20, 20), (30, 30))) and
            all(pixel(x, y) == (0, 255, 255)
                for x, y in ((0, 0), (40, 40), (319, 527))))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--qemu", type=Path, required=True)
    parser.add_argument("--kernel", type=Path, required=True)
    parser.add_argument("--out", type=Path, required=True)
    args = parser.parse_args()
    out = args.out.resolve()
    out.mkdir(parents=True, exist_ok=False)
    serial = out / "serial.log"
    report = {"status": "not_started", "opened_fixture": False, "marker_pixels": False}
    qmp = None
    with tempfile.TemporaryDirectory(prefix="pe-qmp-") as tmp:
        sock = Path(tmp) / "qmp"
        cmd = [str(args.qemu.resolve()), "-M", "classpad,vram=0x0c000000",
               "-kernel", str(args.kernel.resolve()), "-display", "none",
               "-monitor", "none", "-serial", "file:" + str(serial),
               "-qmp", "unix:" + str(sock) + ",server=on,wait=off", "-no-reboot"]
        report["command"] = cmd
        with (out / "stderr.log").open("wb") as err:
            proc = subprocess.Popen(cmd, stdout=err, stderr=err)
            try:
                deadline = time.monotonic() + 40
                log = ""
                while time.monotonic() < deadline and proc.poll() is None:
                    log = serial.read_text(errors="replace") if serial.exists() else ""
                    if "PE: FAULT" in log or "PE: APP_RETURN" in log:
                        raise RuntimeError("Guest fault or return during startup")
                    if ("PE: File_FindEntry hello.py\n" in log and
                            "PE: File_FindClose\n" in log and sock.exists()):
                        break
                    time.sleep(.1)
                else:
                    raise RuntimeError("Guest did not enumerate hello.py")
                report["status"] = "listed"
                qmp = Qmp(sock)
                time.sleep(.5)
                qmp.call("screendump", filename=str(out / "before.ppm"))
                # The only selectable file is hello.py. Move focus down and
                # press the ClassPad EXE key; also try direct EXE if needed.
                for keys in (("ret",), ("down", "ret")):
                    for key in keys:
                        qmp.key(key)
                        time.sleep(.4)
                    deadline = time.monotonic() + 12
                    while time.monotonic() < deadline and proc.poll() is None:
                        log = serial.read_text(errors="replace")
                        report["opened_fixture"] = any(
                            "PE: File_Open " in line and "hello.py" in line
                            for line in log.splitlines())
                        if "PE: FAULT" in log or "PE: APP_RETURN" in log:
                            raise RuntimeError("Guest fault or return during execution")
                        shot = out / "after.ppm"
                        qmp.call("screendump", filename=str(shot))
                        if matches(shot):
                            report["marker_pixels"] = True
                            report["status"] = "executed"
                            break
                        time.sleep(.3)
                    if report["marker_pixels"]:
                        break
                if not report["marker_pixels"]:
                    report["status"] = "opened_without_marker" if report["opened_fixture"] else "input_not_delivered"
            except Exception as exc:
                report["error"] = str(exc)
            finally:
                if qmp is not None:
                    try:
                        qmp.call("stop")
                        registers = qmp.call("human-monitor-command", **{"command-line": "info registers"})
                        (out / "registers.txt").write_text(registers)
                    except Exception as exc:
                        report["qmp_error"] = str(exc)
                    qmp.close()
                if proc.poll() is None:
                    proc.terminate()
                    try:
                        proc.wait(timeout=3)
                    except subprocess.TimeoutExpired:
                        proc.kill()
                        proc.wait()
    report["serial"] = serial.read_text(errors="replace") if serial.exists() else ""
    (out / "report.json").write_text(json.dumps(report, indent=2) + "\n")
    print(json.dumps(report, indent=2))
    return 0 if report["status"] == "executed" and report["opened_fixture"] else 1


if __name__ == "__main__":
    raise SystemExit(main())
