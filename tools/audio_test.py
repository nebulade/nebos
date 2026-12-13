#!/usr/bin/env python3
"""Headless audio end-to-end test (QEMU AC97 + WAV capture).

Boots usb.img (the full pack, so `play` exists) as an IDE disk with QEMU's
Intel 82801 AC'97, captures the DAC output with `-audiodev wav`, uploads two
fixtures to /share over WebDAV, then plays them from a telnetd session:

  play /share/TONE440.MP3     vendored minimp3 -> SYS_AUDIO_WRITE
  play /share/TONE660.WAV     RIFF PCM -> SYS_AUDIO_WRITE
  sound tone 440 1            kernel tone synthesis through the ring

QEMU is shut down through QMP so the WAV backend flushes its data, then the
capture is parsed by hand (QEMU leaves the RIFF/data sizes at zero) and every
100 ms window is frequency-tested: the capture must contain sustained 440 Hz
and 660 Hz tones with real amplitude.

Requires: usb.img (make usb.img), python3, QEMU with AC97 and wav support.
Exit code 0 = pass.

  tools/audio_test.py [--qemu PATH] [--keep]
"""
import json
import os
import socket
import struct
import subprocess
import sys
import tempfile
import time
import urllib.request

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
HTTP_PORT = 18090
TELNET_PORT = 12390
BOOT_WAIT = 60.0
MP3 = os.path.join(ROOT, "testdata/audio/tone440.mp3")
WAV = os.path.join(ROOT, "testdata/audio/tone660.wav")


def qmp_send(s, execute, arguments=None):
    req = {"execute": execute}
    if arguments is not None:
        req["arguments"] = arguments
    s.sendall((json.dumps(req) + "\n").encode())


def qmp_recv(s, timeout=5.0):
    s.settimeout(timeout)
    buf = b""
    while True:
        chunk = s.recv(65536)
        if not chunk:
            raise RuntimeError("QMP closed")
        buf += chunk
        while b"\n" in buf:
            line, buf = buf.split(b"\n", 1)
            line = line.strip()
            if line:
                msg = json.loads(line)
                if "event" in msg:
                    continue
                return msg


def open_telnet(deadline):
    while time.time() < deadline:
        try:
            s = socket.create_connection(("127.0.0.1", TELNET_PORT), timeout=2.0)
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
                return s
        s.close()
        time.sleep(0.5)
    return None


def telnet_read_until(s, needle, timeout=15.0):
    buf = b""
    end = time.time() + timeout
    while time.time() < end:
        try:
            d = s.recv(4096)
        except OSError:
            continue
        if not d:
            break
        buf += d
        if needle in buf:
            return buf, True
    return buf, False


def http_put(path, local):
    with open(local, "rb") as f:
        body = f.read()
    req = urllib.request.Request("http://127.0.0.1:%d%s" % (HTTP_PORT, path),
                                 data=body, method="PUT")
    with urllib.request.urlopen(req, timeout=20) as r:
        return r.status


def parse_wav(path):
    """Return (rate, channels, bits, data) from QEMU's WAV capture.  QEMU
    leaves the RIFF and data chunk sizes at zero, so the data length is the
    rest of the file."""
    raw = open(path, "rb").read()
    if raw[:4] != b"RIFF" or raw[8:12] != b"WAVE":
        raise SystemExit("capture is not a WAV file (%d bytes)" % len(raw))
    pos = 12
    rate = channels = bits = 0
    data = b""
    while pos + 8 <= len(raw):
        cid = raw[pos:pos + 4]
        sz = struct.unpack("<I", raw[pos + 4:pos + 8])[0]
        body = raw[pos + 8:]
        if cid == b"fmt ":
            channels = struct.unpack("<H", body[2:4])[0]
            rate = struct.unpack("<I", body[4:8])[0]
            bits = struct.unpack("<H", body[14:16])[0]
        elif cid == b"data":
            data = body if sz == 0 or sz > len(body) else body[:sz]
            break
        pos += 8 + sz + (sz & 1)
    if not rate or not channels:
        raise SystemExit("capture has no fmt chunk")
    return rate, channels, bits, data


def windows(data, rate, channels, bits):
    """Yield (rms, hz) for every 100 ms window of 16-bit mono-summed audio."""
    step = 2 * channels if bits == 16 else channels
    frames_per_win = rate // 10
    win_bytes = frames_per_win * step
    out = []
    for off in range(0, len(data) - win_bytes + 1, win_bytes):
        seg = data[off:off + win_bytes]
        if bits == 16:
            vals = struct.unpack("<%dh" % (len(seg) // 2), seg)
            left = vals[0::channels]
        else:
            left = [(b - 128) << 8 for b in seg[0::channels]]
        energy = sum(v * v for v in left) / len(left)
        rms = energy ** 0.5
        cross = sum(1 for a, b in zip(left, left[1:])
                    if (a < 0) != (b < 0))
        hz = cross / 2.0 / (len(left) / float(rate))
        out.append((rms, hz))
    return out


def main():
    qemu = os.environ.get("QEMU", "qemu-system-i386")
    if "--qemu" in sys.argv:
        qemu = sys.argv[sys.argv.index("--qemu") + 1]
    keep = "--keep" in sys.argv

    img = os.path.join(ROOT, "usb.img")
    if not os.path.exists(img):
        print("usb.img missing - run `make usb.img` first")
        return 1

    work = tempfile.mkdtemp(prefix="nebos-audio-")
    wav_out = os.path.join(work, "capture.wav")
    serial = os.path.join(work, "serial.log")
    qmp_path = os.path.join(work, "qmp.sock")
    qemu_cmd = [
        qemu, "-M", "pc", "-m", "512",
        "-device", "AC97,audiodev=s0",
        "-audiodev", "wav,id=s0,path=%s" % wav_out,
        "-device", "e1000,netdev=n0",
        "-netdev", "user,id=n0,hostfwd=tcp:127.0.0.1:%d-:8080,"
                   "hostfwd=tcp:127.0.0.1:%d-:23" % (HTTP_PORT, TELNET_PORT),
        "-drive", "file=usb.img,format=raw,if=ide",
        "-display", "none",
        "-serial", "file:%s" % serial,
        "-qmp", "unix:%s,server,nowait" % qmp_path,
    ]
    qemu_err = open(os.path.join(work, "qemu.err"), "w")
    proc = subprocess.Popen(qemu_cmd, cwd=ROOT, stdout=subprocess.DEVNULL,
                            stderr=qemu_err)
    ok = False
    qmp = None
    tel = None
    try:
        deadline = time.time() + BOOT_WAIT
        tel = open_telnet(deadline)
        if not tel:
            print("FAIL: telnetd never answered")
            print(open(serial, "rb").read()[-2000:].decode("latin-1"))
            return 1
        tel.settimeout(4.0)

        # websrv may still be starting; retry the uploads.
        put_ok = False
        while time.time() < deadline:
            try:
                if http_put("/share/TONE440.MP3", MP3) in (200, 201, 204) and \
                   http_put("/share/TONE660.WAV", WAV) in (200, 201, 204):
                    put_ok = True
                    break
            except OSError:
                time.sleep(1.0)
        if not put_ok:
            print("FAIL: WebDAV upload did not work")
            return 1

        telnet_read_until(tel, b"\n[/", 3.0)
        info = ""
        for _ in range(3):
            tel.sendall(b"sound info\r\n")
            out, got = telnet_read_until(tel, b"\n[/", 6.0)
            info = out.decode("latin-1")
            if "ac97-ich" in info:
                break
            time.sleep(0.3)
        for line in info.splitlines():
            if "sound:" in line:
                print("info:", line.strip())
        if "ac97-ich" not in info:
            print("FAIL: expected the Intel AC'97 backend")
            return 1
        time.sleep(0.4)

        # The WM plays a startup chime through `play -q` right after boot, so
        # the PCM stream can still be owned for a few seconds.  Retry while
        # the device reports busy instead of failing the test on that race.
        def play_file(path, timeout):
            deadline = time.time() + 15.0
            while True:
                t0 = time.time()
                tel.sendall(("play %s\r\n" % path).encode())
                out, got = telnet_read_until(tel, b"\n[/", timeout)
                text = out.decode("latin-1")
                if "busy" in text and time.time() < deadline:
                    time.sleep(1.0)
                    continue
                return text, got, time.time() - t0

        t0 = time.time()
        text, got, took = play_file("/share/TONE440.MP3", 30.0)
        print("mp3: %.1fs %s" % (took, text.strip()[-120:]))
        if not got:
            print("FAIL: MP3 playback did not finish")
            return 1
        time.sleep(0.3)

        t0 = time.time()
        text, got, took = play_file("/share/TONE660.WAV", 20.0)
        print("wav: %.1fs %s" % (took, text.strip()[-120:]))
        if not got:
            print("FAIL: WAV playback did not finish")
            return 1
        time.sleep(0.3)

        tel.sendall(b"sound tone 440 1\r\n")
        out, got = telnet_read_until(tel, b"done", 20.0)
        if not got:
            print("FAIL: kernel tone did not finish")
            return 1
        print("tone: ok")

        tel.close()
        tel = None

        # Quit through QMP so the audio backend flushes and closes the file.
        qmp = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        qmp.connect(qmp_path)
        qmp_recv(qmp)
        qmp_send(qmp, "qmp_capabilities")
        qmp_recv(qmp)
        qmp_send(qmp, "quit")
        proc.wait(timeout=20)
        qmp.close()
        qmp = None

        rate, channels, bits, data = parse_wav(wav_out)
        print("capture: %d Hz %d ch %d-bit %.2f s" %
              (rate, channels, bits, len(data) / float(rate * channels * 2)))
        if bits != 16:
            print("FAIL: capture is not 16-bit")
            return 1
        wins = windows(data, rate, channels, bits)
        loud = [hz for rms, hz in wins if rms > 300]
        tone440 = [hz for hz in loud if abs(hz - 440) < 22]
        tone660 = [hz for hz in loud if abs(hz - 660) < 33]
        print("windows: %d loud, %d near 440 Hz, %d near 660 Hz" %
              (len(loud), len(tone440), len(tone660)))
        if len(tone440) < 5:
            print("FAIL: no sustained 440 Hz audio in the capture")
            return 1
        if len(tone660) < 3:
            print("FAIL: no sustained 660 Hz audio in the capture")
            return 1
        ok = True
        print("PASS")
        return 0
    finally:
        if tel:
            tel.close()
        if qmp:
            qmp.close()
        if not ok or keep:
            print("artifacts: %s" % work)
        else:
            subprocess.call(["rm", "-rf", work])
        if proc.poll() is None:
            proc.kill()
            proc.wait()


if __name__ == "__main__":
    sys.exit(main())
