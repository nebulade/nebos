#!/usr/bin/env python3
"""Network-install test onto a blank disk (QEMU + slirp).

Boots the floppy image, which carries the *lite* pack: it has no
`install/kernel.bin`, so `install <target> self` cannot work from it.  A blank
target disk and an e1000 on QEMU's user network are attached, and the host runs

    netkexec_send --install <target> ... kernel.bin rootfs-full.bin

exactly like `make net-install NETINSTALL_TARGET=ide0`.  The test then checks
that the board created a complete BIOS-only layout on the blank disk:

  * MBR 55AA, P1 bootable at LBA 63 (1024 sectors), P2 rootfs at LBA 1088
    (16384 sectors), P4 /data from LBA 34816 to the end of the disk
  * P1 boot sector: NEBOS OEM string, kernel_lba 64, pack_lba 1088, a
    kernel_sectors count that matches the sent kernel.bin
  * the kernel bytes at LBA 64 and the NBROOT1 header + pack at LBA 1088
  * a formatted FAT /data with the NEBOSDATA label

Finally it boots the target and waits for the kernel's "booted" serial line,
the WM's first frame and the /data mount.

Options:
  --keep     keep the temporary directory (target image and logs)
  --port N   host UDP port forwarded to the board's 19288 (default 19288)

Exit code 0 = pass.
"""
import os
import shutil
import subprocess
import sys
import tempfile
import time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
DATA_LBA = 34816
DATA_OFF = DATA_LBA * 512
BOOT_LBA = 63
KERNEL_LBA = 64
ROOTFS_LBA = 1088


def rd32(p):
    return p[0] | (p[1] << 8) | (p[2] << 16) | (p[3] << 24)


def rd16(p):
    return p[0] | (p[1] << 8)


def serial_has(path, needle):
    try:
        with open(path, "rb") as f:
            return needle.encode() in f.read()
    except FileNotFoundError:
        return False


def wait_serial(path, needles, timeout):
    deadline = time.time() + timeout
    while time.time() < deadline:
        try:
            with open(path, "rb") as f:
                data = f.read()
        except FileNotFoundError:
            data = b""
        for n in needles:
            if n.encode() in data:
                return n
        time.sleep(0.5)
    return None


def p4_label(data):
    if len(data) < DATA_OFF + 512:
        return ""
    boot = data[DATA_OFF:DATA_OFF + 512]
    for off in (0x2B, 0x47):
        label = boot[off:off + 11].decode("latin-1").rstrip()
        if label:
            return label
    return ""


def kernel_entry():
    out = subprocess.run(
        ["nm", os.path.join(ROOT, "kernel.elf")],
        stdout=subprocess.PIPE, check=True).stdout.decode()
    for line in out.splitlines():
        parts = line.split()
        if len(parts) == 3 and parts[2] == "kernel_entry":
            return parts[0]
    raise RuntimeError("kernel_entry not found in kernel.elf")


def main():
    keep = "--keep" in sys.argv
    port = 19288
    if "--port" in sys.argv:
        port = int(sys.argv[sys.argv.index("--port") + 1])

    floppy = os.path.join(ROOT, "floppy.img")
    kernel = os.path.join(ROOT, "kernel.bin")
    rootfs = os.path.join(ROOT, "rootfs-full.bin")
    sender = os.path.join(ROOT, "netkexec_send")
    missing = [p for p in (floppy, kernel, rootfs, sender)
               if not os.path.exists(p)]
    if missing:
        print("missing %s - run `make all net-install` first" %
              ", ".join(os.path.basename(p) for p in missing))
        return 1

    work = tempfile.mkdtemp(prefix="nebos-netinstall-")
    target = os.path.join(work, "target.img")
    live_log = os.path.join(work, "live.log")
    boot_log = os.path.join(work, "boot.log")
    qemu_log = os.path.join(work, "qemu.log")

    with open(target, "wb") as f:
        f.truncate(64 * 1024 * 1024)

    qemu = ["qemu-system-i386", "-M", "pc", "-m", "512M", "-boot", "a",
            "-nic", "none",
            "-netdev", "user,id=n0,hostfwd=udp:127.0.0.1:%d-:19288" % port,
            "-device", "e1000,netdev=n0",
            "-drive", "file=%s,format=raw,if=floppy" % floppy,
            "-drive", "file=%s,format=raw,if=ide" % target,
            "-serial", "file:%s" % live_log,
            "-display", "none", "-no-reboot"]

    ok = False
    proc = None
    qerr = open(qemu_log, "wb")
    try:
        proc = subprocess.Popen(qemu, stdout=qerr, stderr=subprocess.STDOUT)

        if not wait_serial(live_log, ["booted"], 60):
            print("live boot: TIMEOUT")
            return 1
        # netkexec_pending() runs from the WM loop, so wait until the desktop
        # is up (the lite pack still has init + wm).
        if not wait_serial(live_log, ["first window frame"], 30):
            print("wm: TIMEOUT")
            return 1
        time.sleep(1.0)

        send = subprocess.run(
            [sender, "--install", "ide0", "127.0.0.1", str(port),
             "0x" + kernel_entry(), kernel, rootfs],
            stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=600)
        out = send.stdout.decode("latin-1", "replace")
        lines = [l.strip() for l in out.replace("\r", "\n").splitlines()
                 if l.strip()]
        for line in lines[-3:]:
            print(line)
        if send.returncode != 0:
            print("netkexec_send: FAILED (exit %d)" % send.returncode)
            return 1
        if wait_serial(live_log, ["install: layout written",
                                  "install: image update failed"], 20) != \
                "install: layout written":
            print("net-install: TIMEOUT / failed")
            return 1

        proc.terminate()
        try:
            proc.wait(timeout=10)
        except subprocess.TimeoutExpired:
            proc.kill()
            proc.wait()
        proc = None

        data = open(target, "rb").read()
        kdata = open(kernel, "rb").read()
        results = []

        def check(name, cond, detail=""):
            print("%-34s %s%s" % (name + ":", "ok" if cond else "BAD",
                                  "" if cond else "  " + detail))
            results.append(bool(cond))

        check("MBR signature", data[510:512] == b"\x55\xaa")
        p1 = data[0x1BE:0x1BE + 16]
        p2 = data[0x1CE:0x1CE + 16]
        p4 = data[0x1EE:0x1EE + 16]
        check("P1 entry", p1[0] == 0x80 and p1[4] == 0x06 and
              rd32(p1[8:12]) == BOOT_LBA and rd32(p1[12:16]) == 1024,
              "type=%02x start=%d count=%d" %
              (p1[4], rd32(p1[8:12]), rd32(p1[12:16])))
        check("P2 entry", p2[4] == 0x7F and rd32(p2[8:12]) == ROOTFS_LBA and
              rd32(p2[12:16]) == 16384,
              "type=%02x start=%d count=%d" %
              (p2[4], rd32(p2[8:12]), rd32(p2[12:16])))
        p4_start = rd32(p4[8:12])
        p4_count = rd32(p4[12:16])
        check("P4 entry", p4_start == DATA_LBA and
              p4_count == len(data) // 512 - DATA_LBA,
              "start=%d count=%d" % (p4_start, p4_count))

        boot = data[BOOT_LBA * 512:BOOT_LBA * 512 + 512]
        ksectors = (len(kdata) + 511) // 512
        check("P1 boot sector", boot[510:512] == b"\x55\xaa" and
              boot[3:8] == b"NEBOS" and
              rd16(boot[0x40:0x42]) == KERNEL_LBA and
              rd32(boot[0x42:0x46]) == ROOTFS_LBA and
              rd16(boot[0x3E:0x40]) == ksectors,
              "oem=%r kernel_lba=%d pack_lba=%d sectors=%d/%d" %
              (boot[3:8], rd16(boot[0x40:0x42]), rd32(boot[0x42:0x46]),
               rd16(boot[0x3E:0x40]), ksectors))
        check("kernel at LBA 64",
              data[KERNEL_LBA * 512:KERNEL_LBA * 512 + len(kdata)] == kdata)
        hdr = data[ROOTFS_LBA * 512:ROOTFS_LBA * 512 + 512]
        rpack = rd32(hdr[12:16])
        rflags = rd32(hdr[20:24])
        check("NBROOT1 at LBA 1088", hdr[0:7] == b"NBROOT1" and
              rd32(hdr[8:12]) == 1 and (rflags & 1) == 1 and
              0 < rpack <= 4 * 1024 * 1024,
              "pack_bytes=%d flags=%d" % (rpack, rflags))
        label = p4_label(data)
        check("/data formatted", label == "NEBOSDATA", "label=%r" % label)
        ok = all(results)

        # Boot the freshly installed disk (BIOS chain: MBR -> P1 -> kernel).
        bootqemu = ["qemu-system-i386", "-M", "pc", "-m", "512M",
                    "-boot", "c", "-drive",
                    "file=%s,format=raw,if=ide" % target,
                    "-serial", "file:%s" % boot_log,
                    "-display", "none", "-no-reboot"]
        with open(qemu_log + ".boot", "wb") as qerr2:
            proc = subprocess.Popen(bootqemu, stdout=qerr2,
                                    stderr=subprocess.STDOUT)
            booted = wait_serial(boot_log, ["booted"], 60)
            framed = (wait_serial(boot_log, ["first window frame"], 30)
                      if booted else None)
            data_mount = (wait_serial(boot_log, ["vfs: data FAT"], 30)
                          if framed else None)
        check("target boots (BIOS)", bool(booted and framed))
        check("/data mounts in target", bool(data_mount))
        ok = all(results)
        print("target serial: %s" % boot_log)
    finally:
        if proc is not None and proc.poll() is None:
            proc.kill()
            proc.wait()
        qerr.close()
        if keep:
            print("kept:", work)
        else:
            shutil.rmtree(work, ignore_errors=True)
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
