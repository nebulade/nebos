#!/usr/bin/env python3
"""Shared TCP listener regression test (QEMU + host port forwards).

Boots the floppy/root images with an e1000 NIC and two host forwards:
18080 -> guest 8080 (websrv, autostarted) and 12323 -> guest 23 (telnetd,
autostarted).  It checks that

  * both listeners answer at the same time,
  * a telnet session can stay open while HTTP requests are served,
  * a multi-megabyte WebDAV PUT round-trips (the body buffer is sized from
    the request, not a fixed 4 MB),
  * the service logs show both processes listening.

Requires: floppy.img/root.img built (make all), python3, QEMU.
Exit code 0 = pass.
"""
import os
import socket
import subprocess
import sys
import tempfile
import time
import urllib.request

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
HTTP_PORT = 18080
TELNET_PORT = 12323
BOOT_WAIT = 40.0


def open_telnet(deadline):
    """Retry until telnetd really accepts (slirp can accept a host
    connection before the guest port is listening and then keep it)."""
    while time.time() < deadline:
        try:
            s = socket.create_connection(("127.0.0.1", TELNET_PORT),
                                         timeout=2.0)
        except OSError:
            time.sleep(0.5)
            continue
        s.settimeout(0.5)
        banner = b""
        until = time.time() + 3.0
        while time.time() < until:
            try:
                d = s.recv(4096)
            except OSError:
                break
            if not d:
                break
            banner += d
            if b"NebOS telnetd" in banner:
                s.settimeout(4.0)
                # A stock telnet client accepts our IAC WILL ECHO; the shared
                # shell then echoes the line editing (Tab, history, ^U).
                s.sendall(b"\xff\xfd\x01")
                time.sleep(0.2)
                return s
        s.close()
        time.sleep(0.5)
    return None


def telnet_read(s, needle, timeout=3.0):
    """Read until `needle` appears; telnetd sends its IAC negotiation and
    output as separate small segments."""
    buf = b""
    end = time.time() + timeout
    while time.time() < end:
        try:
            d = s.recv(4096)
        except OSError:
            break
        if not d:
            break
        buf += d
        if needle in buf:
            break
    return buf


def http_get(path, timeout=4.0):
    with urllib.request.urlopen(
            "http://127.0.0.1:%d%s" % (HTTP_PORT, path), timeout=timeout) as r:
        return r.status, r.read(4096)


def http_put(path, blob, timeout=120.0):
    req = urllib.request.Request(
        "http://127.0.0.1:%d%s" % (HTTP_PORT, path), data=blob,
        method="PUT")
    with urllib.request.urlopen(req, timeout=timeout) as r:
        return r.status, r.read(64)


def main():
    if not (os.path.exists(os.path.join(ROOT, "floppy.img")) and
            os.path.exists(os.path.join(ROOT, "root.img"))):
        print("floppy.img/root.img missing - run `make all` first")
        return 1

    workdir = tempfile.mkdtemp(prefix="nebos-listeners-")
    serial = os.path.join(workdir, "serial.log")
    qemu = [
        "qemu-system-i386", "-M", "pc", "-m", "512",
        "-device", "e1000,netdev=n0",
        "-netdev",
        "user,id=n0,hostfwd=tcp:127.0.0.1:%d-:8080,"
        "hostfwd=tcp:127.0.0.1:%d-:23" % (HTTP_PORT, TELNET_PORT),
        "-drive", "file=floppy.img,format=raw,if=floppy",
        "-drive", "file=root.img,format=raw,if=floppy",
        "-display", "none", "-serial", "file:%s" % serial,
    ]
    proc = subprocess.Popen(qemu, cwd=ROOT, stdout=subprocess.DEVNULL,
                            stderr=subprocess.DEVNULL)
    ok = False
    tel = None
    try:
        # Let the guest boot and start its services before the first host
        # connection: slirp accepts a host connect before the guest port is
        # listening and can keep a half-open session that blocks telnetd.
        time.sleep(8.0)
        deadline = time.time() + BOOT_WAIT
        tel = open_telnet(deadline)
        if not tel:
            print("FAIL: telnetd never answered on 23")
            return 1
        tel.settimeout(4.0)

        # websrv may need a moment longer (it starts right after the WM).
        status = None
        while time.time() < deadline:
            try:
                status, body = http_get("/floppy1/HELLO.TXT", timeout=2.0)
                break
            except OSError:
                time.sleep(0.25)
        if status != 200 or b"Hello from the second floppy" not in body:
            print("FAIL: websrv GET: %r" % (status,))
            return 1

        # The telnet session must survive HTTP traffic.
        tel.sendall(b"pwd\r\n")
        reply = telnet_read(tel, b"[/]")
        if b"/" not in reply or b"[/]" not in reply:
            print("FAIL: telnet pwd reply: %r" % reply[:80])
            return 1
        if http_get("/floppy1/DEMO.HTM")[0] != 200:
            print("FAIL: second HTTP request")
            return 1

        # A multi-megabyte WebDAV PUT used to be refused with 413 by the fixed
        # 4 MB body buffer.  /share is a 16 MB RAM store, so 5 MB fits.
        big = bytes((i * 31 + 7) & 0xFF for i in range(5 * 1024 * 1024))
        st, _ = http_put("/share/BIG.BIN", big)
        if st not in (201, 204):
            print("FAIL: 5 MB PUT: %r" % (st,))
            return 1
        with urllib.request.urlopen(
                "http://127.0.0.1:%d/share/BIG.BIN" % HTTP_PORT,
                timeout=120.0) as r:
            back = r.read()
        if back != big:
            print("FAIL: 5 MB round trip (%d bytes)" % len(back))
            return 1
        tel.sendall(b"help\r\n")
        # help spawns the kernel command, which lists the registry and the
        # PATH before the shell footer: give it more than the default 3 s.
        if b"builtins:" not in telnet_read(tel, b"builtins:", timeout=10.0):
            print("FAIL: telnet help after HTTP")
            return 1

        # The shared shell core: Tab completion, history and the deny lists.
        # Drain to the prompt after each command so a stale "vendor " from the
        # previous output cannot satisfy the next check.
        tel.sendall(b"cpuinf\t")
        reply = telnet_read(tel, b"cpuinfo")
        if b"cpuinfo" not in reply:
            print("FAIL: tab completion: %r" % reply[-80:])
            return 1
        tel.sendall(b"\r")
        reply = telnet_read(tel, b"vendor ")
        if b"vendor " not in reply:
            print("FAIL: completion ran cpuinfo: %r" % reply[-80:])
            return 1
        telnet_read(tel, b"]> ")
        tel.sendall(b"\x1b[A\r")
        reply = telnet_read(tel, b"vendor ")
        if b"vendor " not in reply:
            print("FAIL: history recall: %r" % reply[-80:])
            return 1
        telnet_read(tel, b"]> ")
        tel.sendall(b"path\r")
        reply = telnet_read(tel, b"/share/bin")
        if b"/share/bin" not in reply:
            print("FAIL: shared PATH: %r" % reply[-80:])
            return 1
        telnet_read(tel, b"]> ")
        tel.sendall(b"files\r")
        reply = telnet_read(tel, b"needs the local")
        if b"needs the local" not in reply:
            print("FAIL: deny list: %r" % reply[-80:])
            return 1
        telnet_read(tel, b"]> ")

        _, wlog = http_get("/share/svc-websrv.log")
        _, tlog = http_get("/share/svc-telnetd.log")
        if b"websrv: serving" not in wlog or b"listening on port 23" not in tlog:
            print("FAIL: service logs: %r %r" % (wlog[:60], tlog[:60]))
            return 1
        print("PASS: websrv + telnetd served concurrently")
        ok = True
        return 0
    finally:
        if tel:
            tel.close()
        proc.terminate()
        try:
            proc.wait(timeout=5)
        except subprocess.TimeoutExpired:
            proc.kill()
        if not ok and os.path.exists(serial):
            with open(serial, "rb") as f:
                tail = f.read()[-1500:]
            sys.stderr.write(tail.decode("latin-1", "replace"))


if __name__ == "__main__":
    sys.exit(main())
