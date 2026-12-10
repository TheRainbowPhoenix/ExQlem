#!/usr/bin/env python3
"""Boot a real PythonExtra HH3, select hello.py, and prove execution by pixels."""
import argparse
import json
from pathlib import Path
import socket
import subprocess
import tempfile
import time


def free_port():
    with socket.socket() as sock:
        sock.bind(('127.0.0.1', 0))
        return sock.getsockname()[1]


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

    def hmp(self, command):
        return self.call("human-monitor-command", **{"command-line": command})

    def key(self, key):
        # Direct press/release, as in the passing ClassPad hardware test.
        def event(down):
            self.call("input-send-event", events=[{"type": "key", "data": {
                "down": down, "key": {"type": "qcode", "data": key}}}])
        event(True)
        try:
            time.sleep(.15)
            return {"key": key, "matrix": [self.hmp(f"xp /1hx {0x044b0000 + 2*i:#x}") for i in range(6)],
                    "status": self.hmp("xp /1hx 0x044b0014"),
                    "registers": self.hmp("info registers")}
        finally:
            event(False)

    def close(self):
        try:
            self.stream.close()
        except OSError:
            pass
        finally:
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
    parser.add_argument("--unmask-interrupts", action="store_true",
                        help="Diagnostic only: clear SR.IMASK via GDB after guest file enumeration")
    args = parser.parse_args()
    out = args.out.resolve()
    out.mkdir(parents=True, exist_ok=False)
    serial = out / "serial.log"
    report = {"status": "not_started", "opened_fixture": False, "marker_pixels": False,
              "diagnostic_unmask": args.unmask_interrupts, "key_events": []}
    qmp = None
    with tempfile.TemporaryDirectory(prefix="pe-qmp-") as tmp:
        sock = Path(tmp) / "qmp"
        cmd = [str(args.qemu.resolve()), "-M", "classpad,vram=0x0c000000",
               "-kernel", str(args.kernel.resolve()), "-display", "none",
               "-monitor", "none", "-serial", "file:" + str(serial),
               "-qmp", "unix:" + str(sock) + ",server=on,wait=off", "-no-reboot"]
        gdb_port = free_port()
        if args.unmask_interrupts:
            cmd += ["-gdb", f"tcp:127.0.0.1:{gdb_port}"]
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
                report["initial_registers"] = qmp.hmp("info registers")
                report["initial_key_matrix"] = [qmp.hmp(f"xp /1hx {0x044b0000 + 2*i:#x}") for i in range(6)]
                if args.unmask_interrupts:
                    # This deliberately changes the guest state, so it is never
                    # counted as a normal unmodified-boot integration pass.
                    probe = subprocess.run(
                        ["gdb-multiarch", "--batch", "--nx",
                         "-ex", "set architecture sh4", "-ex", "set endian big",
                         "-ex", f"target remote 127.0.0.1:{gdb_port}",
                         "-ex", "p/x $sr",
                         "-ex", "set $sr = $sr & ~0xf0",
                         "-ex", "p/x $sr", "-ex", "detach"],
                        capture_output=True, text=True, timeout=15)
                    (out / "gdb-unmask.txt").write_text(probe.stdout + probe.stderr)
                    if probe.returncode:
                        raise RuntimeError("Unable to perform GDB interrupt-mask experiment")
                    report["registers_after_unmask"] = qmp.hmp("info registers")
                # The only selectable file is hello.py. Move focus down and
                # press the ClassPad EXE key; also try direct EXE if needed.
                for keys in (("ret",), ("down", "ret")):
                    for key in keys:
                        report['key_events'].append(qmp.key(key))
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
                    report["status"] = "opened_without_marker" if report["opened_fixture"] else "no_guest_file_open"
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
