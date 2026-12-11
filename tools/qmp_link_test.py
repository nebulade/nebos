#!/usr/bin/env python3
"""Headless automatic link-policy test (QEMU + QMP set_link + serial log).

Boots with one wired NIC on QEMU's user network, then emulates an unplugged
and re-plugged cable with QMP `set_link` and checks the kernel's `netmgr:`
trail on COM1:

  * boot: the boot DHCP runs on the linked NIC (no netmgr switch needed)
  * link down: `netmgr: ethernet link down`
  * link up:   `netmgr: ethernet link up: <nic>` and a fresh DHCP run

Modes:
  (default)   e1000 (the e1000e driver)
  --e100     i82559c (the e100 driver, MDIO link status; QEMU's i8255x PHY
             does not follow set_link, so this only catches regressions in
             driver init and the boot DHCP -- cable tests need hardware)
  --nolink    start with the cable out (link down), plug it after boot

Requires: floppy.img/root.img built (make all), python3, QEMU.
Exit code 0 = pass.
"""
import json
import os
import socket
import subprocess
import sys
import tempfile
import time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
LOG = "/tmp/opencode/netmgr-serial.log"


def qmp_recv(s):
    buf = b""
    while True:
        chunk = s.recv(4096)
        if not chunk:
            raise RuntimeError("QMP connection closed")
        buf += chunk
        while b"\n" in buf:
            line, buf = buf.split(b"\n", 1)
            line = line.strip()
            if line:
                return json.loads(line)


def qmp_cmd(s, execute, arguments=None):
    req = {"execute": execute}
    if arguments is not None:
        req["arguments"] = arguments
    s.sendall((json.dumps(req) + "\n").encode())
    while True:
        msg = qmp_recv(s)
        if "return" in msg or "error" in msg:
            if "error" in msg:
                print("QMP error:", msg)
            return msg


def qmp_connect(sock):
    s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    s.connect(sock)
    qmp_recv(s)                  # greeting
    qmp_cmd(s, "qmp_capabilities")
    return s


def serial():
    try:
        with open(LOG, "rb") as f:
            return f.read().decode("latin-1")
    except FileNotFoundError:
        return ""


def wait_for(needle, timeout):
    end = time.time() + timeout
    while time.time() < end:
        if needle in serial():
            return True
        time.sleep(0.2)
    return False


def count(needle):
    return serial().count(needle)


def main():
    use_e100 = "--e100" in sys.argv
    no_link = "--nolink" in sys.argv
    if not (os.path.exists(os.path.join(ROOT, "floppy.img")) and
            os.path.exists(os.path.join(ROOT, "root.img"))):
        print("floppy.img/root.img missing - run `make all` first")
        return 1
    os.makedirs(os.path.dirname(LOG), exist_ok=True)
    if os.path.exists(LOG):
        os.unlink(LOG)

    workdir = tempfile.mkdtemp(prefix="nebos-netmgr-")
    sock = os.path.join(workdir, "qmp.sock")

    qemu = ["qemu-system-i386", "-M", "pc"]
    if use_e100:
        qemu += ["-device", "i82559c,netdev=n0,id=net0"]
    else:
        qemu += ["-device", "e1000,netdev=n0,id=net0"]
    qemu += ["-netdev", "user,id=n0",
             "-drive", "file=floppy.img,format=raw,if=floppy",
             "-drive", "file=root.img,format=raw,if=floppy",
             "-display", "none",
             "-serial", "file:" + LOG,
             "-qmp", "unix:%s,server,nowait" % sock]

    proc = subprocess.Popen(qemu, cwd=ROOT, stdout=subprocess.DEVNULL,
                            stderr=subprocess.DEVNULL)
    ok = False
    try:
        for _ in range(100):
            if os.path.exists(sock):
                break
            time.sleep(0.1)
        s = qmp_connect(sock)
        if no_link:
            # Pull the cable before the kernel probes the NIC.
            qmp_cmd(s, "set_link", {"name": "net0", "up": False})
        if not wait_for("booted", 30.0):
            print("boot line missing")
            return 1
        # The storage scan and the boot DHCP complete behind the desktop.
        time.sleep(6.0)
        if no_link:
            # No cable at boot: the policy must bring the link up and DHCP
            # when the cable is plugged in later.
            if "netmgr: ethernet link down" in serial():
                print("FAIL: cable was still up at boot")
                return 1
            qmp_cmd(s, "set_link", {"name": "net0", "up": True})
            if not wait_for("netmgr: ethernet link up:", 15.0):
                print("FAIL: late cable not detected")
                return 1
            if not wait_for("netmgr: dhcp done", 20.0):
                print("FAIL: no DHCP after the cable appeared")
                return 1
            text = serial()
            if "PANIC" in text or "exception" in text:
                print("FAIL: kernel exception in the serial log")
                return 1
            print("netmgr late-link test: OK")
            ok = True
            return 0
        dhcp_boot = count("[boot] dhcp")
        if dhcp_boot < 1:
            print("FAIL: no boot DHCP (serial: %r)" % serial()[-600:])
            return 1
        if use_e100:
            # QEMU's i8255x PHY ignores set_link, so there is no emulated
            # cable here; this mode only covers driver init + the boot DHCP.
            print("netmgr boot test (e100): OK")
            ok = True
            return 0

        # Unplug the cable.
        qmp_cmd(s, "set_link", {"name": "net0", "up": False})
        if not wait_for("netmgr: ethernet link down", 15.0):
            print("FAIL: link down not detected")
            return 1

        # Plug it back in: the policy must switch/DHCP again.
        qmp_cmd(s, "set_link", {"name": "net0", "up": True})
        if not wait_for("netmgr: ethernet link up:", 15.0):
            print("FAIL: link up not detected")
            return 1
        if not wait_for("netmgr: dhcp done", 20.0):
            print("FAIL: no DHCP after the cable came back")
            return 1

        text = serial()
        if "PANIC" in text or "exception" in text:
            print("FAIL: kernel exception in the serial log")
            return 1
        status = qmp_cmd(s, "query-status")
        if status.get("return", {}).get("status") != "running":
            print("FAIL: guest not running:", status)
            return 1
        ok = True
        print("netmgr link test: OK (%s)" % ("e100" if use_e100 else "e1000"))
        return 0
    finally:
        if not ok:
            tail = serial()[-4000:]
            if tail:
                print("---- serial tail ----")
                print(tail)
        try:
            proc.terminate()
            proc.wait(timeout=5)
        except Exception:
            proc.kill()


if __name__ == "__main__":
    sys.exit(main())
