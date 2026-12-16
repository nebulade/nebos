# AGENTS.md — NebOS (`nebos`)

A from-scratch, freestanding **32-bit x86 hobby operating system** written in C and
x86 assembly. Single-author project (~7,000 SLOC, no external runtime; the
kernel has no libc, while ring-3 commands may link the in-tree `libc.a`).
Targets i586 (first-gen Pentium); runs under QEMU or on real hardware.

## Licence

NebOS is free software under the GNU General Public License, version 3 or
later (`GPL-3.0-or-later`); the full text is in `LICENSE` and the copyright
notice and third-party licence table in `README.md`.  Bundled third-party
code and artwork keep their upstream licences (`third_party/quickjs/` MIT,
`third_party/minimp3/` CC0-1.0, `third_party/brotli/` MIT,
`third_party/rtw88/` BSD-3-Clause, the
Adwaita/icon and font assets and the startup chime `sounds/welcome.wav` as
documented next to each copy); do not import code that is incompatible with
the GPL.

## Source tree

| Directory | Contents |
|-----------|----------|
| `boot/` | `boot.S` (boot sector, `linker.ld`), `mbr.S`/`mbr.ld`, `vesa_stage.S` (linked first into `kernel.elf`), `boot/efi/` (UEFI loader) |
| `kernel/` | The kernel, its drivers and services, `kernel.ld`, `ap_tramp.*`, `kexec_tramp.S`, `irqret.inc`; the ext2/3/4 driver `ext.c/h`, its formatter `extformat.c/h`, the GPT reader `gpt.c/h`; host tests `ccmp_test.c`, `touchpad_gesture_test.c`, `ext_test.c` |
| `common/` | Freestanding code linked into both kernel and userland: `inflate.c/h`, `font_8x16.c/h`, `idsdb.c/h` (the NBDID1 device-name bundle parser, shared with the host test) |
| `include/` | ABI headers shared by boot, kernel, userland and host tools: `syscall.h`, `wm_abi.h`, `version.h`, `bootinfo.h`, `phys.h`, `rootfs.h`, `wifi_cfg.h`, `rtl8821a_tbl.h`, `cursor_abi.h`, `icon_abi.h`, `app_icon_abi.h`, `devid_abi.h` |
| `user/` | `ucmd_lib.h` (the ring-3 syscall wrappers), `service_proto.h` (the init/service protocol and unit table) and `ucmd.ld` |
| `user/apps/<name>/` | One ring-3 program per directory: entry file `ucmd_<name>.c` plus private modules (`browser/` holds `browser.c`, `browser_html.c`, `js_*.c`, `svg_raster.c`; `chat/` holds `chat_login.c`; `gallery/` holds the real `gallery.c` behind the `ucmd_gallery.c` launcher; `init/` is the PID-1 service manager; `service/` holds the CLI/GUI client and its shared `service_defs.c`/`service_proto.c`; `hello/` has its own `hello.ld`) |
| `user/lib/<lib>/` | Ring-3 libraries: `libc`, `ngui`, `ufont`, `img`, `tls` (crypto incl. `wpa_crypto.c`), `uhttp`, `ujson`, `uwm` (`uwm_lib.c`), `wifi` (`wifi_store.c`, `wpa.c`), `audio` (`afile.c/h`, the WAV/MP3 decoder shared by `play`, `player` and the browser) and `shell` (`ushell.c/h`, the shell core shared by `term` and `telnetd`); host tests live next to their library |
| `tools/` | Host tools (`mkpack.c`, `mkrootfs.c`, `mkrtwtbl.c`, `mkcursors.c`, `mkicons.c`, `mkappicons.c`, `mkdevids.c`, `jsstrip.c`, `mkwoff.py`, `kexec_send.c`, `netkexec_send.c`, `netmonitor.c`, `flash.sh`, `xcursor_trim.py`), the QMP test scripts and the host tests (`cursor_test.c`, `devids_test.c`, ...) |
| `assets/` | Imported assets: `assets/cursors/adwaita/` (the Adwaita 24 px Xcursor files), `assets/icons/adwaita/` (the Adwaita symbolic SVGs used as UI icons) and `assets/icons/apps/` (the full-colour GNOME app and file-manager SVG icons and their 96 px PNG renders), with README, source commits and licences |
| `linux/` | Linux SDL3 browser harness |

The top-level `Makefile` builds everything.  Objects go to `build/`
(mirroring the source paths, with `-MMD` header dependencies); the images and
the files the workflows use (`kernel.elf`, `kernel.bin`, `boot.bin`,
`mbr.bin`, `floppy.img`, `usb.img`, `usb-efi.img`, `BOOTX64.EFI`, `cmds.pack`,
`cmds_pack_gz.bin`, `rootfs*.bin`, `cmds.img`, `root.img`, `browser.elf`,
`gallery.elf`, the host tools and test binaries) stay at the top level.
Include paths: the kernel sees `include/`, `common/`, `kernel/`; ring-3 code
sees `include/`, `common/`, `user/` and every `user/lib/*` (plus the libc
headers unless an object clears `XFLAGS`).  The kernel never includes a
userland header, and no ring-3 file includes a kernel header: the terminal's
key codes are mirrored in `user/lib/shell/ushell.h`.
Per-object flags (`OPT`, `XFLAGS`) are target-specific variables on the
`.o`; make does not track flag changes, so delete the object (or
`make clean`) after editing one.  The kernel link order is
`KERNEL_LINK_ORDER` and is part of the image layout.

## Documentation site (`docs/`)

`docs/` is the static architecture site: hand-written HTML5, one shared
`style.css` and a small hand-written SVG favicon, with no JavaScript, no build
step and no external fonts or CDNs. Open
`docs/index.html` directly (`file://` works) or serve it with
`python3 -m http.server -d docs`.

Keep the site in the same change as the code.  Architecture changes belong in
this file **and** the matching page:

| Page | Covers |
|------|--------|
| `docs/index.html` | Overview, layer diagram, at-a-glance numbers, subsystem map |
| `docs/hardware.html` | Build requirements, QEMU, USB/floppy/CD media, internal-disk install, prebuilt-image plan, bring-up troubleshooting |
| `docs/supported-hardware.html` | Device-by-device support index by category (CPU, firmware, storage, USB, display, input, network, WiFi, sensors), unsupported list |
| `docs/boot.html` | BIOS/VESA, MBR, UEFI loader, kexec, boot info, image layout |
| `docs/memory.html` | Address map, E820/bitmap allocator, paging, MTRR, user arenas |
| `docs/cpu.html` | GDT/TSS, interrupts, ACPI/SMP, CFS-lite, BKL, idle/power |
| `docs/drivers.html` | PCI, FDC/PATA/AHCI, USB core + UHCI/OHCI/EHCI/xHCI, HID, mass storage, sensors |
| `docs/filesystems.html` | VFS/`fs_ops`, FAT, ramfs pack, `/share`, WebDAV |
| `docs/graphics.html` | VBE/shadow, damage, blit, WM, canvas ABI, ngui, images |
| `docs/network.html` | netdev, ARP/ICMP/UDP/DHCP/DNS, TCP, TLS, netconsole/netkexec |
| `docs/userland.html` | Ring-3 model, ELF spawn and parent/detach, syscalls, init/services, shell/PATH, pack, apps |
| `docs/development.html` | Toolchain, make targets, hot reload, tests, debugging |

Rules:

- A change to a boot path, hardcoded address, scheduler/ABI, driver model,
  file service, graphics/WM path, protocol, syscall number, build target or
  reload workflow must update the corresponding page in the same change.  A
  new subsystem needs a section on an existing page (or a new page linked from
  the index) and a card on `docs/index.html`.
- Update `AGENTS.md` whenever the architecture or a documented invariant
  changes; `AGENTS.md` and `docs/` are both source-of-truth maps and must not
  drift.  Each page's "Source map" lists the files it documents; keep it
  current.
- Charts and diagrams are hand-written HTML/CSS or inline SVG.  No JavaScript,
  CDN, generated asset or build step.  Every charted number must come from a
  source constant/table; cite the defining file in the caption or source map.
- Keep internal links working, the active nav item correct, the layout usable
  from a phone width to a wide desktop, and the site readable from `file://`.
- Every source filename shown on a page is a link to its file in the repository
  (`https://git.nebulon.de/nebulon/nebos/src/branch/master/<path>`, the same
  form Gitea uses for files and directories), while a name that only looks like
  one (a shell command, an image not tracked in git, a template) stays plain.
- Keep version strings in the page heads and footers in sync with
  `OS_NAME`/`OS_VERSION` in `version.h`.

## Build & run

Toolchain: `gcc` (32-bit multilib), `as`/`ld`/`objcopy`, `mtools` (`mcopy`/`mkfs.fat`), `qemu`.

```sh
make all        # floppy.img usb.img final.bin nebos.iso root.img
make run        # boot floppy.img + root.img in QEMU (fallback: qemu-system-x86_64)
make run-smp    # same with -smp 4 (BSP + 3 APs, the Atom 330 topology)
make run-usb    # boot usb.img as an IDE disk
make run-cd     # boot nebos.iso as an ATAPI CD-ROM (El Torito 1.44 MB emulation)
make run-uhci   # like `make run` but with a UHCI controller + USB mouse
make run-ehci   # EHCI + UHCI companion: high-speed storage on EHCI, HID on UHCI
make run-ehci-asix # pass through a real ASIX AX88772 dongle on EHCI
make run-net    # like `make run` + a PCI NE2000 NIC on QEMU's user network (slirp; DHCP/DNS/NAT)
make run-e100   # like `make run` + QEMU i82559C on slirp (e100 driver; E100_DEV=i82562/i82558b for other models)
make run-rndis  # xHCI + QEMU usb-net RNDIS tethering device on slirp (rndis netdev)
make run-ahci   # like `make run` + an ICH9 AHCI controller and a 512 MB SATA disk (sata0)
make run-amd    # QEMU Opteron_G5 (FX-6350 family 15h model 2), 6 CPUs, OHCI + e1000
make iso        # nebos.iso: El Torito 1.44 MB floppy-emulation CD image (lite pack)
make test-amd   # headless AMD boot check (IOAPIC mask, 6 CPUs, PIT)
make uefi       # build BOOTX64.EFI and the dual-boot usb-efi.img
make run-uefi   # boot usb-efi.img under OVMF (x86-64 UEFI; serial log in /tmp/opencode)
make test-uefi  # headless OVMF boot test (greps the serial log for the boot line)
make test-install # installer test: clone, reinstall, install self, /data, BIOS/UEFI boot
make size       # print the image ceilings (_end/wall, .data->BSS page, P1, floppy, pack)
make test-net-install # net-install onto a blank disk: creates MBR/P1/P2/P4, boots it
make rootfs     # build cmds.img (the 8 MB rootfs partition image)
make browser-linux # Linux SDL3 harness (browser-linux + curl-linux); dev-only
make nowm       # diagnostic kernel with no WM; the boot console stays visible
make dev        # serial kernel + rootfs reload (KXE2)
make kernel-dev # serial kernel-only reload (keeps the running rootfs)
make net-dev    # network kernel + rootfs reload (KXN2, RAM only)
make net-install # persist kernel + full rootfs to P1/P2 (KXI2, keeps /data)
make kernel-net-dev
make flash      # write the dual-boot image (legacy BIOS + UEFI) to a USB stick
make test-usb   # headless USB mouse/keyboard regression tests (QEMU + python3)
make test-listeners # headless websrv + telnetd concurrent-listener check (QEMU)
make test-net-link # headless link policy: QMP set_link toggles the cable (e1000)
make test-images  # host image-decoder + blit tests (ASan variant: test-images-asan)
make test-libc  # host tests for ring-3 malloc, stdio, math, div64 and setjmp
make test-tz    # host tests for the POSIX TZ engine (parser, DST, inverse)
make test-js    # host tests: QuickJS through the js_mu stack API (ASan/UBSan)
make test-font  # host TrueType parser/rasterizer specimen test
make test-font-asan  # ASan/UBSan variant
make test-ngui  # host ngui drawing regression (CRC) and primitive cycle test
make test-ngui-asan  # ASan/UBSan variant
make test-svg   # host tests for the inline-SVG rasterizer (ASan/UBSan)
make test-touchpad  # host tests for the contact gesture engine
make run-audio      # usb.img + QEMU AC'97 on the host's audio (AUDIODEV=...)
make test-audio     # headless AC'97 + WAV capture, MP3/WAV/tone check (python3)
make test-mp3       # host test for the vendored minimp3 decoder (fixtures)
make test-browser-audio # host test for the browser's audio engine (fake PCM ring)
make test-ext       # host tests for the ext2/3/4 driver and ext4 formatter
make test-fat       # host tests for FAT12/16/32 and VFAT long names
make test-cursors   # host test for the NBCUR1 cursor bundle (mkcursors output)
make test-wpa   # host tests for the WPA2-PSK supplicant (SHA-1/PBKDF2/PRF/AES, 4-way)
make test-wifi-store  # host tests for the saved-network list file
make test-chat  # host tests: JSON parser, cookie jar, chat login parsers (ASan)
make test-chat-e2e  # QEMU + tools/mock_chat.py chat end-to-end (CHAT_E2E=--totp...)
make compat-serve  # serve the browser A/B ladder on port 8000
make fonts      # regenerate fonts/*.ttf with pyftsubset + system fonts
make clean
```

- **Tagged releases**: `.gitea/workflows/release.yml` runs on Gitea's
  `ubuntu-latest` runner on a `v*` tag push.  It fails unless the tag is
  `v<OS_VERSION>` from `include/version.h`, installs the toolchain
  (`gcc-multilib`, `binutils`, `mtools`, `dosfstools`, `genisoimage`,
  `gcc-mingw-w64-x86-64`, `zstd`, `linux-firmware`, `hwdata`/`pciutils`/
  `usbutils` for the PCI/USB name tables, and `libdeflate-tools` when
  available), runs `make -j all uefi`, and fails if any of the four WiFi
  firmware files or the five release images is missing (the Makefile
  silently omits absent firmware).  If the distro's `linux-firmware` lacks
  `rtw88/rtw8821a_fw.bin`, the workflow fetches it from the kernel.org
  linux-firmware repository and passes `WIFI_FW_8821A` to the build.  It writes `SHA256SUMS` and uploads
  `floppy.img`, `root.img`, `usb.img`, `usb-efi.img`, `nebos.iso` and
  `SHA256SUMS` to the Gitea release via the API (`RELEASE_TOKEN` secret,
  falling back to the automatic `GITEA_TOKEN`/`GITHUB_TOKEN`), reusing an
  existing release for the tag and replacing same-named assets.
  `.gitea/workflows/mirror-github.yml` runs on every push to `master` on the
  same Gitea runner and force-pushes `master` to the GitHub mirror
  (`nebulade/nebos`) using the `GH_MIRROR_TOKEN` repository secret (a
  GitHub token with write access to that repository); there is no
  GitHub-side mirror workflow any more.  `.gitea/workflows/deploy-docs.yml`
  also runs on every push to `master` and replaces the static site on the
  Cloudron Surfer instance at `https://nebos.dev` with `docs/` (the same
  gzip tarball POST to `/api/deploy` that the `@cloudron/surfer deploy` CLI
  sends), using the `SURFER_USERNAME` and `SURFER_PASSWORD` repository
  secrets (the Cloudron username and a Cloudron app password); the Surfer
  site must have public access control enabled.
- Build flags (in `Makefile`): `-m32 -march=i586 -ffreestanding -fno-pie -nostdlib
  -fno-stack-protector -U_FORTIFY_SOURCE -mno-sse -mno-sse2 -mno-mmx -O2`.
  The freestanding build has no `_chk` runtime, so `-U_FORTIFY_SOURCE` keeps
  host glibc headers (used by objects compiled without `LIBC_INC`) from
  redirecting `memcpy`/`strcpy` to `__memcpy_chk` on distro GCCs that enable
  fortify by default.  The ring-3 WM and
  viewer are per-object `-Os` with function sections, like the other size-
  sensitive GUIs, to keep the gzip rootfs pack small (its cap is 4.5 MB).
  `uwm_blit.o` (the dock blend/sprite loops and uncached-VRAM row staging) is
  the one drawing object built `-O2`; the `ngui_blit.o` span/damage/sprite paths and `ufont_draw.o` glyph
  blits stay `-Os` because the lite floppy pack is at its ceiling, and their
  hot parts are explicit `rep stos`/`cmps` or a clipped inner loop.  The
  shared image library, TLS stack (except `wpa_crypto.o`, which stays `-O2`),
  HTTP client and `ufont_ttf.o`, plus the larger lite GUI/server commands
  (`files`, `process`, `netmenu`, `disks`, `textedit`, `term`, `curl`,
  `websrv`, `gallery`), build `-Os` with function sections so the gzip lite
  pack stays inside the floppy image.
- `make browser-linux` is a development-only harness, not part of the images: it
  builds `browser.c`, ngui, the image/TLS stack and QuickJS as a 32-bit Linux
  program against the same `SYS_*` ABI (`linux/syscall.c`, an SDL3 window,
  Linux files/sockets and `fork/exec` for `curl __serve`).  Run
  `./browser-linux [--size WxH] [--root DIR] URL|FILE`, or
  `./browser-linux --headless --wait 3000 --shot out.ppm URL` to render the
  compat ladder without a display; `--keys 'clo{down}{enter}'` types into
  the headless window (100 ms per key from 300 ms after the first frame;
  `{enter} {esc} {tab} {bs} {del} {up} {down} {left} {right} {ctrl-l}
  {wait}`, `{click:X,Y}` for a left click at canvas coordinates,
  `{rclick:X,Y}` for a right click, `{move:X,Y}` to only move the pointer,
  for hover, and `{scroll:X,Y,DY}` to move the pointer and post a wheel
  delta).  It needs the multilib `lib32-sdl3`,
  `lib32-wayland` and `lib32-libxkbcommon`; host sockets replace the NebOS TCP
  stack and the kernel/WM paths are not exercised.
- QEMU guests default to 1 GB (`QEMU_MEM`), the lowmem size (`MM_MAX_PHYS`
  in `phys.h`); `make run QEMU_MEM=3G` exercises highmem.  All run and UEFI
  targets pass `-m`.
- The command pack is the system rootfs: `cmds.pack` (NBPAK1), gzip-compressed
  to `cmds_pack_gz.bin`, wrapped by `mkrootfs` with a one-sector `NBROOT1`
  header into `cmds.img` (the 8 MB USB partition image) and `BOOTX64.EFI`.
  The floppy images append `rootfs.bin`, built the same way from
  `cmds-lite.pack` (everything but `firmware/*`, the cursor bundle,
  `install/kernel.bin`, `bin/browser.app`, `bin/play`, `bin/solitaire`,
  `bin/mines`, `bin/starship` and the device tables of the name database), because the ~1 MB
  WiFi firmware, the ~500 KB gzip browser, minimp3 and the two ~30 KB/18 KB
  gzip card games do not fit a 1.44 MB floppy; a floppy boot runs the browser
  from `BROWSER` on `root.img` (the launcher tries `/share` first and then
  the FAT mounts).  The gallery ships in **both** packs (its ELF is ~51 KB
  gzip and fits after the games moved out).  `bin/init` and `bin/service` are
  in both packs; `bin/tz`, `bin/play` and `bin/player` are in the full pack
  only (the lite pack's 1.44 MB wall; the Settings Date & Time page sets the
  zone and a floppy boot can still `sound tone`).  The current lite gzip pack is
  ~2.16 MB raw / ~925 KB gzip and the floppy image has ~23 KB free
  (`make size` prints the live number); a new always-linked helper still
  needs a size check.  The kernel
  itself no longer carries the pack; the boot path loads it into RAM and
  `ramfs_init` takes a private copy (`bin/<name>` mounted at `/ramfs`).  The
  full pack is ~4.27 MB gzip / ~10.01 MB raw (WiFi firmware, the device
  names and `sounds/welcome.wav`, and the browser's WOFF2/Brotli code); the
  raw pack cap is
  `RAMFS_MAX_DECOMPRESSED` (10 MB, `ramfs.c`),
  matched by the buffer in `mkpack.c` and by `KEXEC_MAX` (10 MB) for the
  runtime pack.
- The WiFi firmware `firmware/iwlwifi-7265D-29.ucode` (Chromebook) and
  `firmware/iwlwifi-6000-4.ucode` (ThinkPad X201) are decompressed from the
  host's linux-firmware (`WIFI_FW_7265D` / `WIFI_FW_6000` override the
  search; `zstd` needed for `.zst`).  A missing file only prints a note and
  leaves that card without firmware.  The Realtek RTL8821AU stick needs
  `firmware/rtw8821a_fw.bin` (linux-firmware `rtw88/`, `WIFI_FW_8821A`
  overrides) and `firmware/rtl8821a.tbl`, which the host tool `mkrtwtbl`
  builds from the vendored Linux tables in `third_party/rtw88/`
  (BSD-3-Clause option of rtw88's dual license).
- `root.img` is a second FAT12 floppy holding the disk fallback copy of the
  browser (`BROWSER`), its `DEMO.HTM`/`JS.HTM` test pages plus `PIC.BMP`,
  and a few test files; it requires `mtools` to build.  The gallery is no
  longer copied there: the browser's WOFF2 decoder filled the last 1.44 MB,
  and `bin/gallery.app` ships in both packs.
- `nebos.iso` is `floppy.img` burned as a bootable CD: an El Torito media-type-2
  (1.44 MB floppy emulation) entry with no separate loader, so the BIOS hands
  the emulated image to the normal CHS path.  It is built by `make iso` (also
  part of `make all`) with `genisoimage` or `mkisofs`; when neither is installed
  the target prints a note and builds nothing, so `make all` still works.  The
  boot image must be exactly 1,474,560 bytes, so `final.bin` (unpadded) is not
  accepted.  Only the lite pack fits, and `root.img` must be attached as a
  second floppy for the browser fallback (`make run-cd` does that).  Burning:
  `wodim -v dev=/dev/sr0 nebos.iso`; old ATAPI drives often cannot read CD-R at
  all, and the image is unsigned/unverified like every other target.
- UEFI needs `x86_64-w64-mingw32-gcc` (the 64-bit loader) and, for the QEMU
  targets, an OVMF firmware (`OVMF=/path/to/OVMF.4m.fd` overrides the default).
  `make all` does not build the UEFI image, so a machine without mingw still
  builds the legacy floppy/USB images normally.
- `usb.img` is 9 MB: partition 1 (type `0x06`, LBA 63, 1024 sectors) is the
  boot sector + kernel and partition 2 (type `0x7F`, LBA 1088) is the 8 MB
  rootfs image (`cmds.img`), 512 KB behind the boot sector.  With the WiFi
  firmware the gzip pack is ~1.3 MB, so it now ends past the first 1.44 MB: a
  BIOS that boots the stick as a CHS-only floppy can no longer read all of
  it (fixed-disk LBA boots are fine).  The boot sector's `pack_lba` field points the
  VESA stage at partition 2.  `usb-efi.img` (17 MB) adds an 8 MB FAT16 ESP
  as partition 3 (type `0xEF`, LBA 18432); `BOOTX64.EFI` embeds the kernel +
  gz pack.  The `install` command clones this used image (MBR through the
  last partition) from a visible block device, so a cloned target keeps both
  boot paths.
  `make flash` writes the dual image; `make flash FLASH_IMG=usb.img` writes
  the legacy-only image.  `boot.S` carries a deliberately empty BPB (bytes
  `0x0B..0x3D` are zero), so neither UEFI firmware nor VFS mistakes
  partition 1 for a FAT volume; it used to mount the raw kernel blob and
  write FAT/root pages over the kernel at LBA 64.  The BIOS never reads
  those fields.  The MBR says how the firmware handed the stick over:
  `MBR hdd` for a hard-disk boot, `MBR fdd` for the BIOS' floppy/ZIP
  emulation — where the partition table is unreachable, so flash
  `floppy.img` instead (`make flash FLASH_IMG=floppy.img USB=/dev/sdX`; it is
  a plain 1.44 MB superfloppy with no MBR) — and `CHS ` when EDD was
  refused and the read fell back to `AH=02h`.  A `DL=0` hard-disk handoff
  (some BIOSes do not set DL) makes the MBR probe drive 0x80 and print
  `d80` once it found the boot sector.  `make flash` needs the mingw
  toolchain because it builds `usb-efi.img`.  `BOOTX64.EFI` is unsigned: Secure Boot must be
  disabled on a UEFI target (Framework `F2 > Security > Secure Boot`,
  ThinkPad `F1 > Security > Secure Boot`).  Insyde-based firmware can drop an
  untrusted removable loader from the boot menu completely, so "the laptop
  does not recognise the stick" on a Framework/T14 usually means Secure Boot
  is still on, not a bad image.  `tools/flash.sh` prints this warning and
  refuses a 4K-native (non-512-byte-LBA) stick, which would put every
  partition at the wrong offset.

The Gigabyte 970A-DS3P / FX-6350 / GTX 960 target is **UEFI-first** and
serial-less: boot `usb-efi.img` from USB, use the 970A's SB950 AHCI/OHCI/EHCI,
the RTL8111E (`10ec:8168`) and the GTX 960 through its GOP.  The boot console
is the only early log; once DHCP works, `make netmon` is the serial substitute
and `make net-dev`/`kernel-net-dev` reload over the network.  `bootlog save
/usb0p3/BOOTLOG.TXT` writes the captured boot log to the live stick's FAT ESP.

## Boot chain

1. `boot.S` — 512-byte boot sector (FAT16 BPB). Loads contiguous kernel sectors
   to `0x7E00`, one INT 13h per run of sectors into `ES:0` with `ES`
   advanced (the offset never wraps): EDD LBA for hard disks, up to 64
   sectors; CHS for floppies, up to the end of the track and never across a
   64 KB physical ISA DMA boundary.  Errors get three tries per run, then one
   sector per call (the old behaviour), three tries, then `Disk read error`.
   Jumps to the stage with the boot drive still in DL (do not clobber DX).
   The 512-byte sector has only a few bytes left before the partition table.
   There is no CD/ATAPI boot path anywhere in the chain: no El Torito loader,
   and `ata.c` logs an ATAPI device and stops instead of driving PACKET
   (`A0h`/`A1h`).  `nebos.iso` (`make iso`) boots a CD anyway through El
   Torito's 1.44 MB *floppy emulation*: the BIOS presents the image's boot
   sector as drive `0x00` with 1.44 MB geometry, so this CHS path and
   `vesa_stage.S` run unchanged.  The emulated image is `floppy.img`, so a CD
   boot has the lite pack's limits and the rest of the disc stays unusable.
2. `vesa_stage.S` — real-mode VESA stage. Probes INT 15h E820 into `0x1000`,
   enables A20, reads the `NBROOT1` rootfs header at the boot sector's
   `pack_lba` field and copies the gzip pack directly to `PACK_HIGH_ADDR`
   (`0x900000`, above the 8 MB VGA-shadow reserve) in 16 KB chunks through
   the `0x3000` staging buffer — one INT 13h per chunk (32 sectors over EDD,
   up to the end of the track over CHS; a refused multi-sector request falls
   back to one sector per call; the old per-sector loop made ~3600 BIOS calls
   and took ~1.5 s in QEMU) — with a temporary flat protected-mode
   `rep movsb` (`pm_copy`).  The X201 BIOS's INT 15h AH=87h block move
   silently copies zeros to this range, which left the kernel with an empty
   pack; the CPU copy is used instead.  `paging_prepare_cpu()` still clears
   the CR4/EFER state a BIOS protected-mode call can leave behind.  The
   stage then picks the best VBE mode
   (≥16 bpp, LFB, fits VRAM, ≤1920px, shadow ≤8 MB and ≤2 M pixels so a
   full-screen RGB565 canvas fits the 4 MB window slot).  Modes are ranked
   by pixel count first and by depth second, so a 16 bpp RGB565 mode wins
   over 24/32 bpp at the same resolution: every window canvas is RGB565,
   and a 16 bpp shadow halves the flush and composite bytes.  A 16 bpp mode
   whose VBE mask fields report a non-565 layout is skipped (zero masks are
   taken as the standard 565).  The chosen mode is logged to COM1 as
   `vga: WxHxBpp pitch N`.  It writes mode info
   to `0x600` and the
   12-dword `struct boot_info` (magic/checksum/rsdp/flags/pack range) to
   `0x500`, enters protected mode and jumps to `kernel_entry` (`entry.S`,
   re-points ESP to the current stack top, then `kernel_main`).  The pack
   never occupies the low gap, so the cap is `PACK_MAX` (4.5 MB, copied to
   `0x900000..0xD80000`) and the
   kernel BSS/boot stack may extend past `0x60000`.  The stage prints
   `Loading rootfs [d=<drive> lba=<hex> e=<0|1> m=<C|L>]...`, then a dot
   after the header and one per 16 KB chunk, so a BIOS hang is localised.
   Drives below 0x80 use CHS (the same path the boot sector's kernel load
   used); fixed disks use EDD LBA.
3. `kernel.c` — `kernel_main` zeroes BSS then inits serial → memory/paging →
   ACPI/MADT → I/O → power → idle → processes → timer (PIT; 1 kHz busy,
   100 Hz idle + IDT) → SMP AP bring-up → PS/2 mouse and I2C touchpad
   (Elan on Airmont, Synaptics on Sunrise Point-LP) → VGA shadow buffer → ramfs inflate →
   `wm_server_init()` → start `/ramfs/bin/init` as PID 1 → init spawns the
   WM → publish `vfs_scan_busy` → `wm_server_boot_ready()` → wait (idle `hlt`,
   1.5 s cap) until the first terminal has presented and the WM has
   composited every window (`wm_server_composed()`) →
   `wm_server_boot_release()` → USB bring-up and scan
   (non-preemptible, as before the WM existed: reset/SOF timing) → NIC probe
   → kworker → the `bootscan` kernel thread (non-USB storage scan + FAT
   mounts, then the deferred USB mounts, then `netmgr_start()` once the boot
   DHCP finished, which runs the first saved-WiFi attempt and then owns every
   later link change) → DHCP.  So
   the terminal is on screen before USB, NIC and disks are probed; USB
   input, USB NICs and USB disks attach right after.  The WM's
   `SYS_NET_INFO` does not trigger the NIC probe (it reports "no NIC" until
   `kernel_main` probed), so the first frame never waits for a PHY reset.
   From `wm_server_init()` until that release the display is held
   (`wm_boot_hold`): WM presents only queue damage in the shadow and the
   boot console stays on the LFB; the release copies the whole composed
   desktop (bar, dock, bootscan window, terminal) in one unbudgeted pass.
   Before, the first frame was flushed with the 1 MB budget (the top 1/8
   to 1/4 of the screen) and the rest waited behind the non-preemptible USB
   bring-up, because the kworker does not exist yet.  Outside the boot hold
   a WM's first present (a restarted WM too) is likewise copied whole and
   only then turns the boot console off.
   COM1 prints `wm: first window frame (term) at N ms` (uptime) when the
   first terminal presents (the bootscan window is not counted): the end
   point of a boot-time measurement
   (~0.5-0.6 s after the kernel starts on QEMU's USB image; the bootscan
   window is created first).  The kernel never starts the WM: init is the
   only creator, and `wm_server_attach` admits an init child named `wm`.
   Without `/ramfs/bin/init` there is no WM; the boot console stays visible.
4. `mbr.S` — MBR (USB/HDD boot); loads the active partition's boot sector
   (partition 1 at LBA 63).  It prints how the firmware handed the stick
   over — `MBR hdd` for a hard-disk boot (`DL` = 0x80) or `MBR fdd` for the
   BIOS' floppy/ZIP emulation (`DL` < 0x80), where the partition table is not
   reachable and `floppy.img` has to be flashed instead.  The read uses EDD
   (`AH=42h`); if the BIOS refuses it, the MBR prints `CHS ` and retries the
   same LBA with `AH=02h`, converting it with the geometry `AH=08h` reports.
   Some BIOSes boot a fixed disk with `DL=0` (or leave DL unset), so when a
   `DL < 0x80` read does not produce a NebOS boot sector the MBR probes drive
   `0x80`, accepts it only if the boot sector carries the `NEBOS` OEM name,
   prints `d80` and passes `DL=0x80` on to the boot sector.  A `DL >= 0x80` is
   never re-probed, so a normal hard-disk/USB-HDD boot is unchanged.  A
   failure prints `read failed` and halts, so a machine with no other console
   says exactly where it stopped.
5. **UEFI (`boot/efi/`)** — an x86-64 PE32+ `BOOTX64.EFI` loads from the ESP. It
   picks the best GOP mode (preferring one that fits the kernel's 1920x1080
   desktop; a high-DPI panel that only exposes a larger native mode is
   clamped to the top-left 1920x1080 at its native stride), converts
   `GetMemoryMap` into the E820 map at `0x1000`
   (all RAM below 4 GB, at most 32 runs),
   stages `kernel.bin` below 4 GB (the flat image is bounded by the
   0x80000-byte P1 partition, `KERNEL_MAX`), allocates a loader-data buffer
   below the 1 GB identity window (above the low 1 MB) for the embedded gz
   rootfs and copies it there, fills
   `0x500` (boot info) and `0x600` (framebuffer), calls `ExitBootServices`,
   copies a 192-byte trampoline to `0x800`,
   leaves IA-32e mode (`CR0.PG`, `EFER.LME`, `CR4.PAE/PGE/PCIDE/SMEP/SMAP/
   LA57`), copies the kernel to `0x7E00` and jumps to `kernel_entry`.  The
   BIOS boot sector / VESA stage are not executed on this path; the legacy
   chain is separate (it loads the same gz pack from the rootfs image).
   The loader keeps a 512-byte stage log in the P2/P3 gap (LBA 17472) and
   draws three progress squares at the bottom-right of the logical screen,
   so a black screen on a serial-less laptop is diagnosable.

SMP is ACPI-only: RSDP → RSDT/XSDT → MADT, then `LAPIC` + `INIT-SIPI-SIPI`.
There is deliberately no Intel MP-table parser.  If ACPI, a usable MADT, the
CPUID APIC bit or the LAPIC is missing, `cpu_count` stays 1 and the machine
boots exactly like before (8259 PIC + PIT, no APIC MSR/MMIO access).  This keeps
a Pentium 1 (and a Pentium II board without ACPI) on the UP path.

## Hardcoded memory map (fragile — keep in sync when editing)

| Address    | Purpose |
|-----------|---------|
| `0x500`   | Boot info (`struct boot_info`, `bootinfo.h`, 12 dwords): magic/checksum, ACPI RSDP, EFI/RGBX flags, and the boot-time rootfs pack `addr`/`size`; written by `vesa_stage.S`, the UEFI loader or kexec |
| `0x600`   | Boot framebuffer info (`struct vga_boot_fb_info`, see `vga.h`; written by `vesa_stage.S` or the UEFI loader) |
| `0x7C00`  | Boot sector load address; also the UEFI handoff stack top |
| `0x7E00`  | Kernel load / VESA-stage entry (`kernel.ld`); the UEFI loader copies the kernel here and jumps to `kernel_entry` |
| `0x800`   | kexec and UEFI handoff trampoline (relocated at runtime; below the kernel) |
| `0x900`   | kexec/UEFI flat GDT + GDTR (built at runtime; below the kernel) |
| `0x1000`  | E820 memory map (`struct e820_map`, written by `vesa_stage.S` or the UEFI loader, parsed by `mm.c`); also the kexec trampoline's private stack top (grows down, below the map) |
| `0x3000`  | Legacy rootfs staging buffer (16 KB; free after boot; the ISA DMA buffer at `0x4000` and AP trampoline at `0x6000` reinitialise part of it) |
| `0x4000`  | ISA DMA buffer, one sector (`disk.c`) |
| `0x6000`  | AP real/protected-mode trampoline (`ap_tramp.S`/`ap_tramp.ld`; SIPI vector 0x06, image ends below `0x6C00`) |
| `0x6C00`  | AP trampoline real-mode stack top (grows down) |
| `0x6F00`  | AP startup info block (CR3, stack top, C entry, CPU index; +16: the AP's CR0 at wake-up, written back by the trampoline) |
| `0x60000` | No longer a rootfs staging area: the legacy stage copies each 16 KB chunk straight to `0x900000`.  The kernel BSS/boot stack may use this range |
| `_end`    | Kernel end (linker symbol; `kernel.ld` keeps `_end <= 0x9C000`, currently `0x9bd00`, leaving the top of the low-memory gap and the EBDA untouched).  BSS and the boot stack may extend past `0x60000` |
| (in-image) | Bootstrap/protected-mode stack: 8 KB `.stack` NOLOAD section, `__boot_stack_top`/`__boot_stack_bottom` (travels with the kernel) |
| `0x900000`| Legacy boot-time rootfs pack written directly by `vesa_stage.S` (reserved by `mm_init` until `ramfs_init` takes its copy, then freed); `mm_init` places the frame bitmap in the first RAM after it (the `mm: bitmap ...` boot line reports the actual address, at most `0xD80000`); process stacks and kexec staging also start here |
| `0x100000`| VGA shadow buffer (`VGA_SHADOW_BASE`, `vga.h`) |

The legacy stage uses `0x3000..0x6FFF` as a 16 KB-chunk rootfs staging
buffer before the kernel starts; the ISA DMA buffer (`0x4000`) and AP
trampoline (`0x6000`) reinitialize part of it later.

The boot-time rootfs pack placement depends on the boot path: the legacy
stage copies it directly to `0x900000`, the UEFI loader puts it at the top of
RAM below 1 GB, and kexec leaves it in the staging buffer
(≥ `0x900000`).  `mm_init` reserves `[pack_addr, pack_addr+pack_size)` from
boot info when it is above the low 1 MB, so the legacy pack is protected
from the frame allocator too.  `ramfs_init` copies/inflates it into fresh
pages and `mm_free_range()` releases the boot region when it is above the
VGA shadow reserve.

Everything else is dynamic: process stacks and the kexec staging buffer come
from the frame allocator (≥ `0x900000`), and the fallback stack pool is a
static BSS array.  The UEFI loader's kernel staging buffer comes from
`AllocatePages` below 4 GB and only lives until the `0x800` trampoline copies
it to `0x7E00`.  The kernel region itself only has one wall (`_end` below
`0x9C000`), so adding code no longer moves any address.

## Key files

- **Multitasking**: `sched.c/h`, `process.c/h`, `tss.c/h`, `switch.S` — CFS-lite
  weighted fair scheduling (weight 1..16, 64-bit vruntime, 10 ms slice; WM 16,
  default/commands/terminals 8, kworker 4), a sorted sleep list and wait queues
  (no polling scans), stable per-PCB objects in a sparse `PROC_MAX` pointer
  table, per-CPU `struct cpu`/GDT/TSS with `%gs`-based `this_cpu()`, and a
  per-CPU `current` (no global `current_pid`).  Idle is not a process slot; a
  normal `kworker` process does the housekeeping and the zombie reaper.
  `sched_lock` (IRQ-safe spinlock) protects the global run/sleep/wait queues
  and the process-table state touched by timers; `schedule()` keeps it across
  the stack switch and `sched_finish_switch()` (called from `switch.S` after
  loading the new ESP) drops it, so another CPU can never pick a process whose
  kernel stack this CPU is still unwinding.  Excess wake-up races are handled
  by skipping a queued process that is still marked running on another CPU.
  The **big kernel lock** (`bkl_*`) is a sleeping recursive mutex: every
  ring-3 syscall (except `SYS_GET_TICKS_MS`, one lock-free counter read: as
  QuickJS's interrupt check it slept on a contended BKL every ~10000
  operations) and every kernel thread takes it; `sched` prints the
  contended acquisitions, total wait and longest hold (with its holder)
  since the last `sched`.  Voluntary block/sleep
  points drop it (`sched_yield`), and long serial/raw-network waits release it
  via `bkl_pause()`/`bkl_resume()`.  A BKL holder is not timer-preempted, so it can
  safely be in the middle of kernel data structures.  Kernel threads are pinned
  to the BSP; user processes may run on any CPU.  The idle fallback uses
  `bkl_trylock()` (never blocks); the kworker and kernel commands take the BKL
  normally and release it around their sleeps.
  APs use their LAPIC timer (vector 0x30; 1 ms busy, 10 ms idle); the BSP keeps the 8259 PIC/PIT and
  is the only global-tick source.  The BSP LAPIC is initialized in
  `timer_init()` before `sti` (SVR, LINT0 ExtINT, firmware LAPIC timer
  stopped), and the PIT/keyboard/mouse/floppy/default stubs send the LAPIC
  EOI as well as the PIC EOI, so a firmware that leaves the LAPIC enabled
  cannot block the second ExtINT tick; `smp_init()` re-runs
  `lapic_init_bsp()`.  APs do not start taking user work until
  `smp_enable_sched()`, i.e. after device/FS setup.  LAPIC IPIs (vector 0x31)
  request a reschedule; they must be EOIed on the target LAPIC.
  `SYS_PROCINFO` exposes pid/parent_pid, weight/state/CPU/ticks, pages and
  the `kernel_thread` flag for the ring-3 `top` and `process` commands, and
  `sched`/`renice` plus `SYS_SCHEDINFO` expose the scheduler counters.
  Ring 0 is preemptible at tick boundaries unless `preempt_count` is set (FAT
  and the shadow flush) or the BKL is held; voluntary blocks/yields go through
  the `int 0x81` gate.
  Every PCB carries `parent_pid` (0 = root).  `process_exit()`,
  `process_kill()` and the reaper kill the whole descendant subtree; a
  child born while its parent dies is aborted.  `SYS_SPAWN` has a flags word:
  the default parents the child to the caller, `SYS_SPAWN_DETACH` attaches it
  to the caller's parent (the terminal/WM session), or to 0 if that parent is
  gone.  `init` and kernel threads are roots; the WM and services are init's
  children, the terminal/start-menu apps are the WM's, and terminal commands
  are the terminal's.  `SYS_SPAWN_KCMD` stays parented.  The process monitor's
  End task kills the subtree.
- **Init and services**: `kernel/init.c/h` loads `/ramfs/bin/init` as PID 1
  after `wm_server_init()` and before the WM.  It records `init_pid` inside
  `process_create_user_full()` before the process is runnable, refuses
  `SYS_KILL(init)`, and the kworker restarts init if it dies.  The ring-3
  manager (`user/apps/init/ucmd_init.c`) is the only WM creator: it
  `SYS_SPAWN`s `/ramfs/bin/wm`, monitors it, and respawns it after a crash.
  It owns one private tty per running service, drains it to
  `/share/svc-<name>.log` (32 KB), and writes `/share/svc-<name>.state`.
  `/share/init.state` carries its pid/control tty/WM pid; `/share/init.log`
  is its own log.  `init` serves a small line protocol on a tty allocated
  with `SYS_TTY_ALLOC`; the `service` CLI/GUI (`user/apps/service/`) sends
  `NBI1 <seq> <op> <name> <resp_tty>` and reads the response tty.  The
  shared table/protocol lives in `user/service_proto.h`,
  `user/apps/service/service_defs.c` and `service_proto.c`.  Service starts,
  stops, restarts and kills are init's state machine; a service that exits
  unexpectedly is marked stopped (no v1 auto-restart), while the WM is
  restart-on-death.  On init restart it first kills every leftover ring-3
  process (kernel threads stay), then starts the WM and the services whose
  saved desired state is running.  The control syscalls are
  `SYS_TTY_ALLOC` (tty owned by the caller, no stdout rebind),
  `SYS_TTY_WRITE` (non-blocking, no partial writes), `SYS_TTY_CLOSE` (owner)
  and `SYS_IS_INIT`; `TTY_MAX` is 16.  The first service is `websrv`
  (`/ramfs/bin/websrv 8080`, autostart on: it is an ordinary shared TCP
  listener, so the browser/`curl`, telnetd and other servers work alongside
  it).  The second unit is `telnetd`
  (`/ramfs/bin/telnetd 23`, autostart on: the no-auth remote shell, see the
  network bullet; a packet-level net command still closes both listeners and
  they re-listen when that raw owner exits).  `service logs
  init|websrv|telnetd`, `service logtail`, `service --gui` and
  `service status` are the user tools; `bootscan` is a kernel thread/log
  viewer, not a service.
- **SMP / ACPI**: `acpi.c/h` (RSDP → RSDT/XSDT → MADT; CPU/LAPIC and IOAPIC
  base lists; 4 MB table page mapping; the FADT PM1 control blocks, flags and
  the DSDT (or SSDT) `\_S5` sleep types; malformed tables are ignored),
  `ioapic.c/h` (masks the normal IOAPIC redirection entries after ACPI init so
  the 8259/LINT0 path is deterministic; ExtINT entries are preserved),
  `lapic.c/h`
  (xAPIC MMIO access, BSP/AP init, INIT/SIPI/IPI, calibrated periodic timer;
  `lapic_init_bsp()` runs early from `timer_init()` and again from
  `smp_init()`),
  `smp.c/h` (trampoline copy, AP stacks via `process_init_ap`, INIT-SIPI-SIPI
  with a second SIPI retry, per-CPU `smp_ap_main`, `smp_stop_aps`, lazy
  `smp_enable_sched`), `ap_tramp.S` + `ap_tramp.ld` (real → protected-mode
  trampoline at `0x6000`), and `spinlock.h` (the IRQ-safe spinlocks).
  `cpu_enable_sse()` runs on every AP: an AP starts with firmware CR4, and the
  SSE2 drawing fast paths #UD until OSFXSR/OSXMMEXCPT are set.
  `cpu_init_fpu()` runs on the BSP and every AP: CR0.NE|MP, no EM/TS, and
  FNINIT.  An AP leaves INIT with CR0.NE clear and the x87 control word
  0x0040 (every exception unmasked, 24-bit precision); each inexact result
  then froze the CPU until the next timer tick, so QuickJS ran several
  hundred times slower on an AP at 100% CPU (QEMU models none of it).  Each
  process owns its x87 state: `schedule()` FNSAVEs the outgoing process
  into `struct process.fpu` and FRSTORs the incoming one (FNINIT for a
  process that never ran); the kernel uses no x87, and its SSE helpers
  touch only XMM registers, which ring 3 (`-mno-sse`) never uses.
  `kernel_main` runs `acpi_enable()` once the IDT, the PIC mask and the
  timer are up: when `PM1_CNT.SCI_EN` is clear it writes `ACPI_ENABLE` to
  the FADT `SMI_CMD` (falling back to the conventional `0xB2`/`0xF1` pair
  when the FADT leaves it zero) and polls `SCI_EN` with port-0x80 delays,
  so the chipset is in ACPI mode like on any other ACPI OS.  Firmware SMI
  services only exist there - on the VAIO the Sony brightness mailbox
  ignores commands in legacy mode, and the machine boots with `SCI_EN`
  clear.  `acpi_powerbtn_init()` enables the fixed ACPI power-button event
  (clear `PM1_STS.PWRBTN_STS`, set `PM1_EN.PWRBTN_EN` on PM1a/PM1b) and the
  kworker polls the status (`acpi_powerbtn_poll()`; the SCI stays masked at
  the PIC like the EC's GPE).  A press calls `poweroff_do()` in
  `poweroff.c`, the same S5 path plus the emulator fallbacks that the
  `poweroff` command uses.
  The PCG-7H1M's `_INI` SMI handshake (`SMIF` = 0x3D, then a write
  to the TRP0 trap at port `0x808`) is deliberately **not** done: it starts
  a firmware SMI service that steals CPU time continuously (the sampled TSC
  clock reads ~10 GHz against the 1.66 GHz core, the mouse stutters and
  telnetd stops answering until a power cycle).  Setting only GNVS `OSYS`
  (what `_INI` does first) was tried too; it changed neither the EC hotkey
  behaviour nor the SNC brightness, so it was dropped again.
  `acpi_poweroff()` calls the same helper, then sets
  `SLP_TYP` and `SLP_EN` in PM1a/PM1b with a read-modify-write that keeps
  `SCI_EN` set (the type first, `SLP_EN` in a second write).  The values
  come from the FADT and the decoded `\_S5` package.  Before the sleep write
  it disarms every wake source: `PM1_EN` and the GPE0 enable registers are
  cleared and the GPE statuses acknowledged.  S5 is wake-capable, and on the
  VAIO the EC's SCI GPE (enabled by `hotkey.c`) is asserted often enough
  that the machine woke straight back up - a poweroff that looked like a
  reboot.  A poweroff that does not take re-arms the power button and the
  EC GPE.  Intel-style southbridges also clear `SMI_EN.SLP_SMI_EN` (bit 4
  at PMBASE+0x30) so the sleep write is not turned into an SMI.  NVIDIA
  nForce/MCP boards (the ION) run S5 through the firmware SMM instead: the
  same path writes the sleep state into the BIOS NVS (ASSB=5, AOTB/OSTP for
  Linux, AAXB=0) and arms PS1S/PS1E in the SMI block, matching the DSDT's
  `_PTS(5)`.  So `poweroff` performs a real ACPI S5 shutdown on BIOS and
  UEFI boots alike (both hand the kernel the same ACPI tables); the
  Bochs/QEMU ports are only the emulator fallback.  If no path works the
  command returns instead of halting: the quick-settings popover shows
  `Shut down failed` and
  the FADT/S5/`SCI_EN` state
  is in the netlog.  `acpi_reset()` caches and writes the ACPI 2.0
  `RESET_REG`/`RESET_VALUE` pair (`RESET_REG_SUP`), and is what `reboot`
  tries before the Intel PCH, keyboard-controller and triple-fault
  fallbacks.
- **Memory**: `phys.h` — `MM_MAX_PHYS` (1 GB, the lowmem/identity-map
  ceiling, also used by the UEFI loader for the pack buffer), `MM_KMAP_VA`
  (`0x4FC00000`) and `MM_HIGH_LIMIT` (4 GB).  Lowmem ends where ring-3 space
  starts (`USER_BASE` = `0x40000000`), and `paging.c` statically asserts that
  the identity map never reaches a user window.  `mm.c/h` — INT 15h E820
  detection (real-mode in `vesa_stage.S`, map at `0x1000`) + a bitmap
  page-frame allocator (4 KB pages) over all RAM below 4 GB, in two zones:
  **lowmem** `[0, 1 GB)` is identity-mapped and serves every kernel
  allocation (`mm_alloc_page`, `mm_alloc_pages`, `kmalloc`: page tables,
  DMA buffers, canvases, kernel stacks); **highmem** `[1 GB, 4 GB)` is never
  identity-mapped and is handed out only by `mm_alloc_user_page()` (highmem
  first, lowmem fallback) for ring-3 program, stack and heap frames
  (`elf.c`, `process.c`, `sys_mem.c`).  The kernel touches such a frame only
  through the owning process's mapping or `kmap(phys)`/`kunmap()`
  (`paging.c`): the 4 MB slot at `MM_KMAP_VA` (in the gap below
  `USER_WIN_BASE`) has one supervisor page table shared by every process
  directory, with 4 nesting (LIFO) slots per CPU; a highmem `kmap` disables
  preemption until `kunmap` and flushes only its local TLB entry, lowmem
  returns the identity address.  Nothing may sleep between them.
  (It is not the last lowmem slot, where firmware puts the ACPI tables,
  nor the top PDE, where a VBE LFB may sit.)  The
  kernel reserves low 1 MB and an 8 MB VGA-shadow region.  The bitmap is
  sized to the highest E820 RAM address (32 KB at 1 GB, 96 KB at 3 GB) and
  is not in BSS: `mm_init` places it in the first lowmem RAM run at or above
  `0x900000` that avoids the boot pack and the LFB and marks its own pages
  used (a 512-byte static array covers the 16 MB no-E820 fallback); COM1
  logs `mm: bitmap ... highmem free N MB`.  RAM the firmware's variable
  MTRRs leave non-write-back is checked per MB (`mtrr_mem_type()` in
  `mtrr.c`: UC beats WT beats WB, MTRRdefType where nothing matches, -1
  without usable MTRRs): such highmem is withheld from the allocator and
  `mm: RAM not write-back by MTRR: N MB highmem (not used), M MB lowmem`
  is logged; `SYS_MEMINFO`/`meminfo` report both counts and the free
  highmem.  A ring-3 heap in uncached RAM (the browser's JavaScript) runs
  many times slower.  Allocation is lowest address
  first within a zone: a per-zone first-free word hint skips the full low
  words, single pages are found with `bsf`, and `mm_alloc_pages()` steps
  over full and empty words 32 pages at a time. `kmalloc.c/h` — a power-of-two heap
  allocator on top of the frame allocator (used for PCBs and command context).
  Process stacks (≥ `0x900000`) come from the frame allocator, with an 8-stack
  fallback pool (a static BSS array; no fixed address).
- **UEFI boot**: `bootinfo.h` (the `0x500` block and its checksum/accessors),
  `boot/efi/efi.h` (minimal UEFI types and table/protocol layouts), `boot/efi/main.c`
  (GOP mode choice, `GetMemoryMap` → E820, kernel staging below 4 GB and
  rootfs pack in loader-data pages below 512 MB, boot-info/framebuffer
  blocks, `ExitBootServices`).  A mode that fits 1920x1080 is preferred; a
  high-DPI panel that only exposes a larger native mode is used at that mode
  and the kernel paints the top-left 1920x1080 at the native stride (the
  shadow is packed at the logical width).  The loader writes a 512-byte
  stage log to LBA 17472 (the P2/P3 gap) and three progress squares at the
  bottom-right of the logical screen, for serial-less bring-up.  The loader prefers the raw installed image:
  it locates the parent whole-disk Block I/O handle from the ESP device path,
  reads the P1 boot sector (kernel_lba/kernel_sectors/pack_lba), then reads
  the kernel from P1 and the NBROOT1 gzip pack from P2.  The kernel and pack
  embedded in `BOOTX64.EFI` are only a fallback when the disk image is
  missing or invalid, so `install`/`net-install` update both boot paths
  without rewriting the ESP.  `boot/efi/tramp.S` +
  `boot/efi/tramp.ld` (the `0x800` long-mode exit, kernel copy and jump) and
  `boot/efi/payload.S` (embeds `kernel.bin`, `cmds_pack_gz.bin` and the trampoline
  in `BOOTX64.EFI`).  The legacy `vesa_stage.S` writes the same v2 boot info
  (with `pack_addr`/`pack_size`); `vga.c`/`panic.c` honour the RGBX flag and
  skip the VBE-only ATI CRTC reset / NVIDIA stolen-VRAM alias under EFI;
  `mouse.c` forces the software cursor; `acpi.c` prefers the passed RSDP and
  maps its page before validating it.
- **Paging**: `paging.c/h` — identity-maps lowmem RAM (4 MB pages via
  CR4.PSE) and enables CR0.PG/WP.  Nothing above lowmem is mapped at its
  physical address: device registers, firmware tables and the LFB go
  through **`ioremap(phys, size, IOREMAP_MMIO|IOREMAP_RAM)`**, which returns
  the identity address for lowmem (an MMIO range there gets its 4 MB pages
  made uncacheable, as before) and otherwise a kernel address in the
  ioremap window `[IOMAP_BASE` = `0xC0000000`, 4 GB): 4 KB pages, bump
  allocated, never torn down, with page tables allocated on first use and
  their PDEs copied into every live process directory
  (`process_sync_kernel_pde()`; later processes clone them).  A request
  covered by a same-type mapping reuses it, and one that runs past the end
  of the newest mapping grows it in place (ACPI maps a table header, then
  the whole table).  MMIO pages are uncached except those the LFB's WC MTRR
  covers, which are cacheable in every alias (so a GPU BAR containing the
  framebuffer and the LFB mapping agree); `IOREMAP_RAM` pages (ACPI/SMBIOS
  tables, the ION stolen-VRAM alias) are write-back.  So ring-3 space can
  use all of `[USER_BASE, IOMAP_BASE)`; `paging.c` statically asserts that
  no user window reaches the ioremap window.  Drivers keep the physical BAR
  for logging and comparisons and use the returned pointer for registers;
  `paging_lfb_va()` is the LFB's kernel address (`vga_fb_lfb_addr()`
  returns it, `vga_fb_lfb_phys()` the physical one), and `bootcon` switches
  to it right after paging is enabled.  `paging_debug_map()` gives
  `peek`/`poke`/`dbg` access to any physical byte: lowmem directly, highmem
  RAM through `kmap`, MMIO through its existing mapping or a new 4 KB
  uncached one.  The LFB in lowmem keeps its identity mapping with
  WC/UC 4 MB pages (`lfb_apply_pages`). Before the switch it clears stale
  translation controls a BIOS protected-mode call can leave behind
  (`CR4.PAE/PGE/LA57/PCIDE/SMEP/SMAP` and `EFER.LME`); the X201's legacy
  stage historically returned from `INT 15h AH=87h` with `CR4` set, and the
  first `CR0.PG` write then triple-faulted.  The LFB PDE range is computed from
  the page index (a base above `0xFF000000` used to wrap `base + 16 MB` and
  map nothing), and `mm_init` reserves a low LFB range so the boot console
  cannot overwrite the page directory.  Each process gets a page directory
  cloned from the kernel identity map (kernel stacks are mapped everywhere, so
  CR3 can switch on the old stack); `paging_current_cr3()` reads CR3. The kexec
  trampoline (`kexec_tramp.S`) clears CR0.PG before the copy so it can overwrite
  the old kernel's page tables safely.
- **Window manager / window server**: `wm.c/h` is the kernel window server;
  the only WM is the ring-3 process loaded from `/ramfs/bin/wm` (`ucmd_wm.c`,
  `uwm_lib.c`).  The kernel maps the shadow and each window's RGB565 front
  canvas at `WM_CONTENT_VA_BASE`, routes input, owns the cursor, kexec
  detection and the boot-console handoff.  Every window is a canvas client;
  there is no in-kernel WM or terminal fallback.  Init is the only WM
  creator (`SYS_SPAWN("/ramfs/bin/wm")`); the kernel never starts one.
  `wm_server_attach` admits only a process named `wm` whose `parent_pid` is
  the current init pid, cleans up a dead previous WM and maps the shadow;
  the boot console is turned off by the WM's first full present (or by
  `wm_server_boot_release()` during boot).  If init or `/ramfs/bin/wm` is absent the boot
  console stays; there is no fallback.  The WM watchdog still kills a wedged
  WM (`wm_last_seen` > 15 s) and init respawns it.  The WM paints the desktop,
  spawns the `/ramfs/bin/bootscan` live-log window first and only then the
  first terminal after `wm_server_boot_ready()`, so the terminal is the
  newest window and keeps the keyboard focus on startup, plays the startup
  chime (`/ramfs/sounds/welcome.wav` through a `play -q` child, only when
  `SYS_AUDIO_CTL INFO` reports `SYS_AUDIO_CAP_PCM16`; one chime per WM start,
  so an init respawn replays it, and a lite pack without `play`/`sounds/`
  just fails the spawn), and composites the
  canvases into the shadow.  At boot the WM draws/presents nothing and does
  not spawn the bootscan/terminal until `boot_ready` and the storage scan is
  clear (so `/data` is mounted and the wallpaper can be loaded); it calls
  `SYS_WM_BOOT_DEFER` (151) once while waiting so `kernel_main` skips its
  1.5 s boot-compose wait and starts the background storage scan instead of
  stalling it.  Once the wallpaper is loaded it spawns bootscan and the
  first terminal, then holds the first frame until the terminal window has
  presented a frame (2.5 s fallback), so the boot console stays up until the
  wallpaper, windows and chime are ready together.  The chime is spawned only
  after that first full frame is presented, so a large wallpaper load/repaint
  cannot starve the PCM ring and cut the chime off midway.  A normal
  window has a one-pixel raised frame (`WM_BORDER_W` 1 px): the top/left edge
  is lit and the bottom/right shaded, the same bevel an ngui button draws, in
  a shade of the title colour.  Its `WM_TITLE_H` title bar starts one frame
  pixel inside the window origin, the title text is inset `WM_TITLE_PAD`
  (8 px) from the title bar's left edge, and the close control is the
  Adwaita `window-close` icon in the top right (3 px from the edge, no red
  button fill); it is dimmed while idle,
  turns white while the pointer is over it and shows the hand cursor.  A
  hover change repaints only the two affected button rectangles.  A resize
  band (`WM_RESIZE_IN` 1 px inside,
  `WM_RESIZE_OUT` 4 px outside every outer edge) is the edge/corner resize
  grab area; corner squares reach `WM_CORNER_IN` (12 px) along both edges.
  The focused title bar uses
  the toolkit highlight `ngui_theme_dark.selection`.  The boot
  console stays visible until the WM's first frame reaches the screen, so a
  missing `/ramfs/bin/wm` leaves the kernel boot log on screen and
  the supervisor retries.  `wm_server_present` flushes the damage rects;
  `wm_server_key_wait/poll` provide keys.  The WM keeps a front-to-back order
  (popovers; then the top-level window whose dialog branch has the focus,
  then the others in descending slot; every window preceded by its dialogs,
  so a dialog always stays above its parent -- `build_order()` in the WM and
  the identical `wm_order()` the kernel hit tests use); every damage rectangle is painted
  by subtracting the windows in front, so an occluded window is never
  repainted and the stack is not drawn back-to-front.  A focused-window drag
  copies its safe blocks (`usurf_copy`) and repaints only the old strips the
  new rectangle does not cover; when either rectangle is partly off-screen the
  shadow has no valid pixels for the hidden part, so that step repaints the
  window rect instead of copying desktop background into it.  Floating
  overlay rectangles (dock, OSD, Alt+Tab strip, app runner) are excluded from
  both the copy sources and the copy/repaint destinations, so a drag under the
  dock never overwrites it or forces the dock panel and its thirteen icons to
  be redrawn on every step; the dock is repainted only when its own hover or
  scale animation is dirty.  While a drag or resize is active the dock keeps
  its compact base scales and no hover label, so only the panel rectangle
  needs protecting; after a drag step that touched the dock, the WM redraws
  the underlying scene in eight small icon-free corner rectangles and
  re-blends just the rounded dock border there, keeping the panel's translucent
  corners correct without a full dock redraw.  Overflowing pieces fall back to
  clipped repaints outside the overlays.  Windows may be
  dragged past the left, right and bottom edges while at least `WM_DRAG_VISIBLE`
  (48 px) of the title bar stays on-screen; the top bar is never overlapped.
  Double-clicking the title bar toggles maximize/restore against the work area
  below the bar (`0, WM_BAR_H, fbw, fbh - WM_BAR_H`).  Dropping a title-bar
  drag with the pointer on the left or right screen edge (`WM_SNAP_EDGE`, 2 px)
  snaps the window to that half of the work area at full height; on the top
  edge it maximizes.  `struct uwin.state` is `WIN_NORMAL`/`WIN_MAXIMIZED`/
  `WIN_SNAP_LEFT`/`WIN_SNAP_RIGHT`, and the restore geometry is saved only
  when leaving the normal state, so snap -> maximize -> restore returns to
  the original.  Dragging a maximized or snapped window restores it first,
  keeping the grab point at the same fraction of the title bar.  While
  dragging, screen edges and the facing edges of windows that overlap on the
  other axis resist the window: it stays flush until the pointer overshoots
  by `WM_RESIST` (24 px) (`resist_geom()` in `ucmd_wm.c`).  The Settings
  *Windows* page can turn edge snapping (`wm_prefs.snap`) and that resistance
  (`wm_prefs.resist`) off independently; double-click maximize stays
  available.  The WM exchanges the prefs with the kernel through
  `SYS_WM_PREFS` (128), reads the current copy from `wm_status` on every
  `SYS_WM_POLL`, and replays the saved file at boot.  A press in the
  resize band (1 px inside, 4 px outside, with 12 px corner squares) along
  any edge or corner starts a resize: the grabbed edges follow the pointer
  while the opposite edges stay
  put, clamped to the work area.  The topmost window's band wins over a
  window behind it.  While dragged or resized the WM owns the pointer
  (`SYS_WM_MOUSE_CAPTURE`), so canvas clients see no held button and cannot
  start a scrollbar drag.  The kernel hit-test uses the same order.  A live
  resize commits at most every `WM_RESIZE_COMMIT_MS` (30 ms) or once the edge
  moved `WM_RESIZE_MIN_STEP` (8 px), and the release forces the final
  geometry; the kernel carries the previous front canvas over so the content
  does not blink black while the client reflows (see the canvas API bullet).
  **Alt+Tab** switches windows through the same MRU focus order.  `io.c`
  tracks either Alt key and turns Tab while Alt is held into
  `IO_KEY_ALT_TAB`/`IO_KEY_ALT_SHIFT_TAB` (with typematic repeat);
  `wm_pump_keyboard()` consumes the chord so the focused client never sees a
  Tab and queues `WM_CHORD_NEXT`/`WM_CHORD_PREV` in `struct wm_status`'s
  16-entry input ring, because the WM itself is not a window with a key
  queue.  The WM keeps the MRU list from the `focused` flags it already
  refreshes (`sw_track_focus()`), draws a centred icon strip with the
  selected app's name while `alt_down` is set, and focuses the selection
  with `SYS_WM_FOCUS` when Alt is released (a quick tap switches without a
  visible overlay).  Popovers are filtered out of the list; Shift+Alt+Tab
  walks backwards.
  **Win/Super** opens the app runner.  `io.c` reports only the press as
  `IO_KEY_META` (the keyboard's typematic make codes cannot toggle it again),
  and `wm_pump_keyboard()` toggles a kernel grab (`wm_status.runner_active`)
  that routes every following key into the same input ring as
  `WM_CHORD_KEY | key` instead of to the focused client.  Enter and Esc also
  release the grab in the kernel, so a crashed or wedged WM cannot leave the
  keyboard captured.  The WM mirrors the flag, draws a centred query field and
  a ranked list from `sm_apps` (case-insensitive matches on label, command
  basename and window title, with inline label completion), and launches the
  selection through the normal `sm_launch()` path on Enter.  Up/Down/
  PageUp/PageDown select, Tab completes the label, Left/Right/Home/End edit
  the query, the panel is modal for the pointer, and a second Win toggles it
  closed.  It is a WM-drawn overlay, not a window.
  The desktop background is `wm_prefs.bg_rgb` (default `#202030`), unless a
  wallpaper image is installed.  The image viewer and the Settings app's
  *Appearance* page pre-render an image to a screen-aspect RGB565
  buffer (at most 1440x810, cropped to cover) and write one
  `struct wm_wallpaper_hdr` (magic `NBWAL1`, width, height) plus the pixels to
  `/data/WALLPAPR.BIN` when the data volume is mounted, else the RAM-only
  `/share/wallpaper`.  They then call `SYS_WM_WALLPAPER` (123, op 1), which
  bumps `wm_status.wallpaper_seq`; the WM's loop sees the new sequence,
  reloads the file (`/data` first, then `/share`), rebuilds its x/y
  nearest-neighbour maps and repaints.  The WM has no image decoder: it
  stretches the stored buffer into every desktop damage rectangle under the
  bar and windows, with a static 2.4 MB buffer plus a 256 KB RGB565-to-BGRA
  table for 32 bpp (and direct stores for 16/24 bpp).  A row pointer starts
  at the row and is indexed with absolute screen x, so a partial damage rect
  paints exactly the same pixels as a full redraw; adding x0 to both shifted
  the wallpaper inside the rect and left the previous window pixels behind
  while dragging.  A missing or invalid file falls back to the configured
  colour.  The file survives a reboot on an installed board because it lives
  on the `NEBOSDATA` volume; Settings can remove it, which unlinks both
  copies and signals the WM.  The boot-time wallpaper and settings reads
  wait for `wm_status.storage_busy` (`vfs_scan_busy || format_busy`) to be
  clear: `/data` is a disk path, and a read during the storage scan sleeps
  until the scan ends, which used to block the WM loop -- and with it the
  bootscan window, the first terminal and the rest of the first frame --
  for the whole scan (~2 s in QEMU).
  The NebOS banner in the top-left corner is the start button: the docs
  site's gradient mark (the in-tree `nebos` app icon from the same `NBAPP1`
  bundle, drawn at 20 px) followed by `NebOS v<version>`, both inside one
  hover/active pill.  Clicking it
  opens the WM's Windows-like start menu, a flat overlay panel drawn by the
  WM (not a window, so it does not consume a `WM_MAX_WINDOWS` slot).  It is
  styled like the netmenu popover: a borderless `theme.bg` surface whose
  first row is the dim `Applications` caption and `theme.panel_alt` hover
  rows.  It lists every GUI app in the
  pack -- Terminal, Files, Web, Gallery, Chat, Clock, Textedit, Colors,
  Mines, Cards, Starship, Disks, Tasks, Services, Settings and Date & Time (the last
  opens the Settings Date & Time page) -- with its
  full-colour GNOME app icon and a hover highlight (the coloured letter tile
  is only the fallback when the icon bundle is absent), shrinks its row
  height to fit short panels, and closes on an outside press.  The menu
  floats above
  every window and is redrawn with the brightness OSD overlay.  The bar
  notice and the right-aligned status never draw left of `WM_BAR_LEFT_END`
  (`wm_abi.h`).
  A macOS-like dock is always visible at the bottom centre, drawn by the WM
  as an overlay (not a work-area reservation).  Its 13 pinned slots are
  Terminal, Files, Web, Chat, Textedit, Gallery, Clock, Colors, Mines,
  Cards, Disks, Tasks, Services and Settings, with a thin separator before
  Settings; Date & Time stays in the start menu and opens the Settings
  Date & Time page.  Icons use a 48 px base
  (24 px on very narrow screens) on a translucent rounded panel.  The
  pointer's distance to each fixed base slot drives a squared 1.0..1.75x
  scale (8.8 fixed point) over about 2.5 slots, but the wave only engages
  while the pointer is over the dock panel itself, not a proximity band
  above or beside it; while it is magnified the strip above the panel up to
  the tallest scaled icon stays active, so climbing onto a grown icon does
  not collapse it.  The scaled icons are laid out
  with their real widths, the row is recentred, and per-frame easing makes
  the magnification wave follow the pointer.  The hovered icon gets a name
  pill; a dot under an icon marks a running app.  The magnification is the
  dock's only per-frame animation, so the drawing avoids resampling icons
  that did not change: `uwm_sprite_build()` (`user/lib/uwm/uwm_blit.c`,
  built `-O2` unlike the `-Os` `uwm_lib.c`) renders each icon once at its
  current size into a cached premultiplied sprite and rebuilds it only when
  the wave changed that size, and the scale is separable (horizontal pass
  into a row cache, then a two-tap vertical lerp).  The translucent panel and
  the hover label re-blend over long rows every frame, so
  `uwm_blend_run_const()` turns a constant-colour/constant-alpha run into a
  per-channel output table, plus two small exact 16 bpp lookup tables
  (8 KB + 32 B) that stay in L1; that is roughly 4x less drawing time per
  animation frame (about 4x for the panel blend and 3.8x for the icon strip).
  On a direct 16 bpp VRAM screen (`screen.slow_vram`, set from
  `wm_screen_info.gpu && bpp == 16`; WC VRAM reads are still uncached)
  the dock takes three extra slow-path
  optimizations, while cached/shadow targets keep the original renderer:
  the two constant translucent panel layers are folded into one equivalent
  colour/alpha fill; `uwm_sprite_build()` also bakes an RGB565 copy of the
  opaque pixels and `uwm_sprite_blit()` writes opaque runs straight from it
  (no destination read, blending only the antialiased edge runs); and
  magnified icon sizes are quantized to 4 px steps with a layout-changed
  repaint check so a hover frame only redraws when the quantized geometry
  actually changes (the dock still eases its scales every tick, but skips
  identical frames).  Modern targets see the uncached flag off and keep the
  1 px smooth animation and existing blit path.
  Clicking a running app
  focuses its window (matched by canvas title: `term`, `Files`, `Browser`,
  ...), otherwise it goes through the same launcher path as the start menu;
  Settings opens or focuses the Settings window.  While the pointer is over
  an icon, the panel or its label, the WM takes `SYS_WM_MOUSE_CAPTURE` so
  clicks and wheel events cannot leak to the window underneath; the capture
  is released on leave (or after the button is released).  The dock joins
  `wm_overlays()`, and ordinary window damage intersecting it repaints it.
  A focused-window drag clips its block copies and repaints away from every
  overlay rectangle, so overlay pixels are neither dragged along nor
  overwritten and a window passing beneath the dock leaves the dock panel and
  icons alone.  The dock stays at its base geometry while a drag or resize is
  active, and the small rounded-panel corners outside the clipped rectangle
  are repaired locally (scene redraw plus re-blend of both rounded dock
  layers) when a dragged window touches the dock.  It is
  not auto-hidden and does not support reordering or badges; because it
  overlays the screen bottom, a window's bottom resize band is unreachable
  until the window is moved up.
  The right status cluster is a single button, not one per label.
  `draw_bar()` records the rectangle from the leftmost temperature/clock item
  through the rightmost AC/battery icon, paints one flat hover fill behind
  the whole cluster, and only that rectangle is clickable; the empty bar
  between the start button and the cluster does nothing.  Both bar buttons
  span the full bar height (`BAR_BTN_Y` 0, `BAR_BTN_H` `WM_BAR_H`) and run
  flush to the left/right screen edges, so a click on the outermost or
  topmost pixel is part of the button and highlights it; both turn
  selection-blue while their panel is open.  The bar labels (the NebOS
  version mark and the clock) use the normal theme text colour.  A click
  anywhere in the cluster opens the control-center popover (the start
  menu's Clock entry opens the analog clock).
  The rightmost bar item is the AC/battery status icon: the Adwaita
  `ac-adapter` symbol while the adapter is online and the `battery` outline
  with our own level fill inside on battery.  To its left is the network
  status icon: the Adwaita
  `network-wired` symbol for a wired netdev, `network-wireless-signal-*` for
  a WiFi link (by RSSI), the `phone` symbol for RNDIS tethering, and
  `network-wired-disconnected` in red otherwise (`network-wireless-offline`
  when a WiFi card is present but not associated).  The WM polls
  `SYS_NET_INFO` (and
  `SYS_WIFI_STATUS` only while WiFi is active) at 1 Hz.  The whole right
  status cluster toggles one `/ramfs/bin/netmenu` quick-settings popover,
  anchored flush against the bottom of the top bar and the right screen edge
  (`u_wm_set_geom`).  It shows the battery/clock summary, a brightness slider
  when a panel PWM exists, a Volume slider just below it when the kernel has a
  PCM device (`SYS_AUDIO_CTL INFO` with `SYS_AUDIO_CAP_PCM16`; the PC-speaker
  fallback is tone-only and hides it) — both above the tiles — and six
  Settings tiles: Network, Power, Date & Time, Appearance, Windows and About.
  The Network tile's subtitle is the current IPv4 address (`No IP` when the
  link has none, `Offline` without a NIC).  A Settings tile is a launcher, not
  an inline editor:
  it calls `SYS_WM_OPEN_SETTINGS` (129), the WM opens or focuses
  `/ramfs/bin/settings` at that section and writes the request to
  `/share/settings.req`, and the popover closes.  A running Settings window
  consumes that file and switches panes.  A right-aligned row below the tiles
  holds text-only Reboot and Shut down actions: each hit area is just the
  label plus padding, with no background until it is hovered or pressed.
  They spawn the
  privileged `reboot`/`poweroff` kernel command through `SYS_SPAWN_KCMD`
  with no tty and leave the popover open while it runs (the popover process
  is the command's parent), showing a failure status if it returns without
  rebooting or powering off.  A popover is a chromeless
  `WIN_F_POPOVER`
  canvas window (`u_win_create_popover`): the WM skips the title bar/close/
  resize chrome and treats it as always topmost in painting and hit-testing.
  The canvas fills the whole window rectangle: there is no outer shadow, rim
  or rounded corner, so it reads as a flat menu panel.  The kernel uses the
  window origin for content-relative pointer and scroll coordinates (a normal
  window starts its content one title bar below the origin; a popover uses
  the origin directly).  An outside press dismisses the
  popover and then continues with the normal click handling; a second click
  on the status cluster toggles it.  The titled Settings window itself is a
  normal canvas window: a left sidebar with the six sections and a scrollable
  right pane.  Network keeps the NIC selection, DHCP, Wi-Fi scan/join/saved
  list and connection details; Power has the three P-state modes, brightness
  and AC/battery state; Date & Time edits the RTC and runs SNTP; Appearance
  selects a desktop colour and can browse the VFS mounts for a wallpaper
  image (decoded with the image library and written in the same pre-scaled
  RGB565 format the viewer uses); Windows toggles edge snapping and
  drag resistance; About shows version, display, uptime, memory and CPU
  temperature.  The WM is the only process that may focus another window, so
  start menu, dock and popover launchers all go through `SYS_WM_OPEN_SETTINGS`
  and the WM's `open_settings()`: it reuses the window titled `Settings`,
  writes the section request, or spawns the app and keeps its pid.  Window
  preferences are the `struct wm_prefs` in `wm_abi.h`: the kernel keeps the
  authoritative copy, `SYS_WM_PREFS` (128) gets/sets it, the WM reads it from
  `wm_status` at every poll and replays the saved file at boot after
  `boot_ready` (with the same retry window as the wallpaper) from
  `/data/SETTINGS.CFG`, else `/share/settings.cfg`.  Besides the window
  behaviour (`snap`, `resist`, `bg_rgb`) the struct carries the pointer
  settings (`ptr_speed` 4..48 with 16 = 1:1 and `PTR_SPEED_DEF` 32 = 2x,
  `ptr_accel` 0..10 with
  `PTR_ACCEL_DEF` 3, `ptr_scroll`
  mode plus `PTR_SCROLL_NATURAL`) that `mouse.c` applies; a zero speed
  field means "default", so a file written before they existed still loads.
  The Settings app saves the same `struct wm_prefs_file` after every change.
  The start menu entries spawn the same pack binaries (`Chat` ->
  `/ramfs/bin/chat`, `Tasks` -> `/ramfs/bin/process`, `Services` ->
  `/ramfs/bin/service --gui`, `Disks` -> `/ramfs/bin/disks`, ...).  When the full date/time would cross
  `WM_BAR_LEFT_END`, the clock falls back to `MM-DD HH:MM` and is hidden if
  even that does not fit.
  `terminal.c` keeps the privileged kernel command
  registry for the ring-3 terminal (`SYS_SPAWN_KCMD` / `term_kcmd_spawn`),
  but the kernel terminal entry/shell and the cell-window ABI are gone.
- **Window canvas API**: `gfx.c/h` allocates the RGB565 front/back canvases;
  `sys_wm.c` is the ABI bridge.  `SYS_WIN_CREATE` gives a command its window
  canvas mapped RW at `USER_WIN_BASE` (`0x50000000`; a process owns up to
  `WM_PROC_WINDOWS` (4) windows, each with its own 4 MB back-buffer slot at
  `USER_WIN_BASE + vslot * 4 MB`, `USER_WIN_RANGE` 16 MB); the WM maps each front
  canvas in its own 4 MB `WM_CONTENT_SLOT`, which covers a full-screen
  1920x1080 RGB565 canvas (4.15 MB) minus the chrome.  `SYS_WIN_PRESENT`
  optionally takes a content-relative `struct wm_win_present`; the kernel
  copies only that rectangle into the front canvas (with interrupts off, so
  a half-drawn frame can never reach the screen), unions it into
  `canvas_dmg_*`, and `SYS_WM_INFO` returns the union to the WM.  A present
  with `w`/`h` zero means the whole canvas.  The terminal tracks dirty rows
  and presents only those; `uwm_lib.c` uses row-based RGB565 conversion,
  `rep stos`/`rep movs` fills and copies, and counts composited pixels in
  `usurf_pixels`.  The WM writes the last two-second interval to
  `/share/wmstats` (`frames`, `ms`, `max`, `px`, and `dock` for the pixels
  the dock overlay painted in it) for on-target measurement.
  `SYS_WIN_INFO`, `SYS_WIN_ACK_RESIZE`, `SYS_WIN_POINTER`, `SYS_WIN_EVENT`,
  `SYS_WIN_SCROLL`, `SYS_WIN_KEY_WAIT` and the generic `SYS_KEY_POLL` handle
  input.  `SYS_WIN_SCROLL` returns scroll accumulated for the canvas window
  under the pointer, in pixels (`+dy` = later content), so every client sees
  one unit independent of whether it came from the touchpad or a wheel.
  `SYS_WIN_SET_CURSOR` (117) sets the caller's content cursor,
  `SYS_WM_SET_CURSOR` (118) the WM's override and `SYS_WM_MOUSE_CAPTURE`
  (121) takes/releases the pointer for a WM drag or resize (see the Mouse
  cursors bullet).
  `SYS_WIN_RESIZE_SELF` (115) lets a canvas window grow or shrink itself and
  `SYS_SCREEN_INFO` (116) returns the framebuffer dimensions; apps size their
  popovers and panels from them.  The kernel
  refuses a self-resize while the WM owns a frame, and the caller retries.  The WM
  composites the front canvas; presented frames carry monotonic seq
  counters, so the WM can never lose one.  `SYS_WM_RESIZE` carries the
  window-origin delta (new minus old) in `struct wm_size.dx/dy`;
  `wm_resize_window()` copies the old front canvas into the new one anchored
  by that delta before freeing it, so a left/top edge drag keeps the content
  in place and the newly exposed strip is the only black area until the owner
  acknowledges (`SYS_WIN_ACK_RESIZE`) and presents its reflowed frame.  When
  both the old and new front canvases are VRAM surfaces the carry runs as one
  engine `blit_vram_copy()` (Radeon/VIA, 16 bpp); otherwise it stays the CPU
  word copy.  The
  client's back buffer stays zeroed on purpose: it paints and presents a full
  frame after the ack.  `content_gen` comes from a global
  counter and is unique per window creation, so a close followed by a new
  window in the same slot forces a remap instead of reusing a stale front
  canvas mapping.  The ring-3 WM refreshes `SYS_WM_INFO`/`SYS_WM_WIN_MAP`
  before opening a frame and revalidates each content generation again after
  `u_wm_begin()` (`remap_window_contents()`): a client self-resize between
  the pre-frame refresh and the frame begin used to unmap the canvas under
  the draw and kill the WM with a #PF.  Closing a normal window kills its
  owner (and frees all of its windows); the reaper frees the canvas.
  **Dialog windows**: only one top-level window per process, but up to three
  more with `WIN_F_DIALOG` (`WIN_F_MODAL` implies it) and
  `struct win_create.parent` = another of the caller's window ids.  The
  kernel centres a dialog on its parent; the WM stacks it above the parent,
  gives it no resize band, maximize or snap and leaves it out of Alt+Tab.
  `SYS_WIN_SELECT` (130, id or -1 for the primary = first non-dialog window)
  picks the window every implicit-window call (`SYS_WIN_PRESENT/INFO/
  POINTER/EVENT/SCROLL/CLOSE/ACK_RESIZE/RESIZE_SELF/SET_CURSOR/KEY_WAIT`,
  `SYS_KEY_POLL`) acts on, so single-window code is unchanged.  A modal
  dialog blocks its parent: `wm_focus_index()` hands a focus request for the
  parent to the end of the modal chain (clicks, Alt+Tab, dock), and the
  parent gets no presses, hover (`inside` 0), scroll or keys and the arrow
  cursor; it can still redraw.  The WM's close button on a dialog queues
  `WIN_EV_CLOSE` (3) in its event queue instead of killing the owner.
  `SYS_WIN_CLOSE` closes the selected window and its dialogs: the owner's
  mapping goes at once and, if the WM is mid-frame, the canvas is hidden
  (`closing`) and freed by `wm_server_supervise()` at the next safe point
  (before, a close during a WM frame failed with -1).  Focus returns to a
  dialog's parent.  Every queue event (key, pointer, scroll, resize) wakes all
  of the owner's windows, so an app parked in `SYS_WIN_KEY_WAIT` on one
  window wakes for another.  `WM_MAX_WINDOWS` is 12 and the kernel window
  table is page-allocated by `wm_tables_init()` right after `paging_init()`
  (it was 3 KB of BSS).  `clock`, `colors`,
  `term`, `files`, `textedit` and the other apps are canvas clients.  The old
  `SYS_GFX_BEGIN/PRESENT/END` terminal-takeover service and the kernel
  text-canvas renderer are removed.  Pointer input: `SYS_WIN_POINTER` reports
  the content-relative position, buttons and focus, and `SYS_WIN_EVENT` queues
  left and right press/release edges with a capture window (its `button` field
  says which button changed), so a click that starts in a window still gets
  its release after the pointer leaves.  `ngui` exposes `right_pressed`/
  `right_released` beside the left `pressed`/`released` edges, which widgets
  do not consume; the browser uses them for its page context menu.  The userland
  `ngui.c/h` immediate-mode toolkit builds on those: clipped RGB565
  primitives, buttons, text input, the Adwaita symbolic icons and scrolling panes
  (`ngui_scroll`: an overlay scrollbar that is hidden while the pointer is
  outside the pane, slides in on hover over ~100 ms, and reserves no layout
  width; presses in its strip start the drag and do not reach the content;
  `hide_bar` suppresses it entirely).  While a press the window received is
  held (`ui->held`), `ngui_begin()` redraws on pointer motion even outside
  the window, so scrollbar, slider and selection drags follow the pointer
  past the window edge.  Pointer motion otherwise repaints only when it can
  change a hover state: widgets record the region painted as hovered under
  the pointer (`ngui_hot_rect()`; buttons, menu/list rows, tabs, sidebar
  rows, the slider, text fields/areas, dropdown popup rows, file-dialog rows
  and the apps' inert content panes - bootscan's log body, the Files list and
  grid, the browser page, the chat timeline, the gallery body) and motion
  that stays inside the recorded region uses a longer repaint interval, not
  a skipped frame: a container can hold interactive children, so the hover
  still appears (within `NGUI_MOTION_REDRAW_MAX_MS`).  Anything not recorded
  keeps the throttled repaint.  The interval is raised by twice the measured
  frame cost (`NGUI_MOTION_REDRAW_MS` up to `NGUI_MOTION_REDRAW_MAX_MS` =
  200 ms), so crossing widgets on a slow CPU stays affordable.  The hot
  drawing paths are split for speed: `ngui_blit.c` (a separate `-Os`
  object, so the explicit `rep stos`/`cmps` fast paths stay out of the
  toolkit) has the
  aligned `rep stosl/stosw` span fill behind `ngui_fill_rect()` and the
  rounded-row/side spans, the frame damage compare, and the cached
  premultiplied app-icon sprites (a 44 px Files grid icon is resampled once,
  then blended from a 320 KB LRU; the direct path is the low-memory
  fallback).  `ngui_end_ex()` keeps a shadow of the last presented canvas
  (lazy `malloc`, released by `ngui_release()` on resize/ack,
  `ngui_font_detach()` before the browser's `heap_reset()`, and dialog close)
  and presents only the bounding rectangle of changed pixels, or nothing when
  the frame is identical; allocation failure falls back to a full present.
  An app that knows its damage can call `ngui_damage_rect()` after
  `ngui_begin()` (up to eight rects): `ngui_present_frame()` then presents and
  shadow-copies exactly those rects instead of scanning the whole canvas
  (more than eight, or an ngui dropdown popup painted after the widgets,
  falls back to the diff).  `ngui_begin()` sets `ui->frame_motion_only` when
  a frame was requested solely by pointer motion (no dirty state, key,
  button, scroll, timer or focus change); Files uses that to damage only the
  old/new hot rects and its old/new toolbar tooltip, and netmenu uses it
  plus slider-row damage hints for brightness/volume drags, avoiding a
  full-window `repe cmpsl` diff and shadow copy on those frames.
  When a scroll pane's offset changes from the last drawn frame (wheel,
  page keys, scrollbar drag, ensure-visible, or a direct offset change caught
  in `ngui_scroll_begin()`/`ngui_scroll_end()`), `ngui_scroll` sets
  `ngui.frame_full`: `ngui_present_frame()` presents the whole canvas and
  skips the full-window pixel diff and shadow copy, then refreshes the shadow
  with one full present on the next non-scroll frame.  On a VRAM front
  surface that turns a scroll step into one client RAM->VRAM copy, one
  engine window copy and one engine display copy; on a RAM/shadow front
  canvas it still avoids the expensive full-window diff scan (the extra
  rect is bounded to the window).
  `ufont` caches the per-face 26.6 advance table for one pixel size (the
  measurement path used to divide by `upem` per character) and the metrics,
  and `ufont_draw.c` (the clipped per-glyph loop, built `-Os` with the pack)
  clips each glyph box once before its pixel
  loop.  `ngui_text_area()` caches its visual-line segment table keyed by
  text pointer/len/width/font size plus a 32-bit content hash, so a frame only
  walks the visible rows; the uncached `ta_measure()` remains the fallback.
  The text-area and input caret/ellipsis measurement loops accumulate advances
  once instead of remeasuring every prefix.  The scrollbar slide and progress
  shimmer stretch their step by the measured `frame_ms`, and the shimmer
  tints row spans instead of rescanning the corner geometry per column.
  `make test-ngui` renders a fixed host scene to a CRC (damage-diff and
  text-area checks included) and reports primitive cycles; it compiles with
  `UCMD_HOST_CLOCK`, which makes `u_ticks_ms()` return 0.
  The browser
  keeps the page's hover cursor and DOM `mouseover`/`mouseout` live from
  `page_idle_hover()`, because no page frame is drawn for that motion.
  Rounded rectangles (`ngui_fill_round_rect` and
  `ngui_frame_round`) are antialiased: every corner row is sampled with four
  sub-scanlines, partial edge pixels blend over the canvas, and the progress
  shimmer only tints pixels fully inside the fill, so scrollbar pills, slider
  knobs, progress-bar caps, sidebar/list-row hovers, dialog frames and the
  browser's `border-radius` boxes fade at the corners instead of stepping.
  The ring-3 WM's overlay fills share that coverage rasterizer through
  `usurf_fill_round_alpha()` (`uwm_lib.c`; `sm_fill_round()` delegates to
  it), so the start menu, app runner, Alt+Tab strip, dock panel and bar
  hover pills are antialiased too.  Its straight (non-corner) runs blend
  through `uwm_blend_run_const()` (`uwm_blit.c`, built `-O2`), a per-channel
  output table (plus two small exact 16 bpp lookup tables, 8 KB + 32 B) instead
  of an unpack/div255/pack per pixel, which is what the dock panel repainted
  on every magnification frame.
  `files` (`ucmd_files.c`) is its first user: a two-view manager with a
  details list and an icon grid (the full-colour Adwaita folder/document
  images from the app icon bundle), a Places sidebar with the root and every
  mount, an editable path bar and an icon-only toolbar (up, home, refresh,
  new folder, new file, view toggle, rename, delete and the storage manager)
  with hover labels.  It selects by click or rubber band, opens on
  double-click/Enter, drags entries onto a folder or a sidebar volume
  (a rename within a mount, a recursive copy + delete across mounts), keeps
  an in-app copy/cut/paste clipboard, renames, deletes recursively after a
  modal confirmation, creates folders and empty files, accepts VFAT long
  names on FAT (rejecting Windows-forbidden characters and trailing dots or
  spaces), and mirrors these actions in a right-click menu.  The list/icon
  choice is saved as `/data/FILES.CFG` (`/share/files.cfg` without `/data`)
  and restored at start; grid is the default.  `gallery`
  (`gallery.c`) is the
  live showcase of every control and primitive the toolkit exports.  Buttons
  fire on the release edge and keep `active` until `ui->released`: inferring
  release from the sampled `ui->buttons` races the WM event queue and drops
  clicks.  The popover component (`ngui_popover_begin`/`footer`, a flat
  surface with a body and footer, no title bar or close button) is the shell
  of `netmenu`; `ngui_section` draws captioned section headers with an
  optional action button, `ngui_list_row` is a two-line hover/selected row
  with optional signal bars and trailing text (`ngui_list_row_dot` adds a
  leading 8 px status dot and indents the text past it; the caller owns the
  state-to-colour mapping), and `ngui_signal_bars` draws the four-bar
  strength icon.  `ngui_tabs` draws a horizontal tab strip with
  the active accent underline and fresh-output dots, handles press/release
  selection and returns 1 when `t->active` changed; the caller paints the
  strip background and owns the tab content.  `ngui_sidebar` is the vertical
  navigation counterpart: a panel surface with one two-line row per item,
  optional dim section captions, an optional icon, a rounded selection/hover
  fill with even padding around the two lines, fresh dots,
  its own overlay scrollbar and wheel scrolling, and the same press/release
  selection contract (it scrolls a changed active row into view and returns
  1 on a pick).  `ngui_dropdown` is the select box: the closed control is a
  square button with the same fill and raised bevel as `ngui_button` (pressed
  while the list is open, `NGUI_BUTTON_H` = 28 px like the default button),
  showing the selected item and a dropdown arrow; a click opens a popup list
  over every other widget (ngui_end_ex paints it after the frame) and selects
  a row on release, and an outside click closes it (the dismissing click is
  swallowed so it cannot also press the widget under the list); the popup
  opens above the control when the window bottom would clip it, and a click
  on the open list is consumed before the widgets drawn after the control see
  it.  The caller owns the selected index, keeps the state struct and must
  call the widget on every frame that draws it.  `ngui_progress_bar` draws a
  plain capsule track and accent fill from `value`/`max`; while the bar is
  incomplete a soft highlight band (rounded caps included) sweeps left to
  right across the filled part at a fixed speed -- a full bar takes ~1.3 s,
  a shorter fill less -- and
  repeats every ~3.4 s.  The widget arms `struct ngui.anim_at` so an idle
  window redraws at up to 25 fps (stretched by the measured frame cost) only
  during a sweep and stays quiet in the
  pause.  The Disks job dialog drives it from the `format: N%` lines (an
  install has no numeric progress, so its bar appears once a successful job
  finishes) and the browser's download button and panel rows use it for the
  live download percentage.  `ngui_slider` is the horizontal value control:
  a 4 px track with an accent fill and a 14 px round knob; a press anywhere
  in its rectangle jumps the knob there, the drag follows the pointer outside
  the window, `*value` is clamped to `min..max` and the call returns 1 on a
  change.  Settings and netmenu use it for brightness, and the gallery has a
  live section.  The WM draws no outer chrome,
  so a popover fills its whole window.  Text fields use the proportional font with
  measured caret,
  selection and horizontal scrolling, and support mouse drag-selection,
  double-click select-all, Ctrl+Left/Right word jumps,
  Ctrl+Delete/Ctrl+Backspace word deletion and Ctrl+A select-all; typing or
  Backspace/Delete replaces a selection.  At the
  end of the line Ctrl+Delete removes the word before the caret instead of
  doing nothing.  A field with `secret` set is measured and painted from a
  `*` mask (the real text is swapped back only for the edit loop, so caret,
  selection and clicks follow the mask); Tab returns `NGUI_INPUT_NEXT` with
  `NGUI_INPUT_CANCEL` so forms move the focus themselves.  `NGUI_INPUT_MAX`
  is 512 (511 characters).  `ngui_text_area` is the multi-line editor built
  on the same event model: soft wrap at word boundaries, caret/selection,
  Ctrl+A, word and page movement, and the scrolling pane above; `textedit`
  is its user and the gallery shows it.  `ngui_dialog.c` is the dialog
  component: `ngui_dialog_open(d, parent_ui, w, h, title, NGUI_DIALOG_MODAL
  or 0)` creates the window and a `struct ngui` (`d->ui`) bound to it through
  `ngui.win_select` (begin/end select it and fall back to the primary) that
  shares the parent's theme and font faces; `ngui_dialog_begin/end()` run on
  every main-loop pass, not only on the parent's redraw frames;
  `ngui_dialog_body()` paints the background and returns the content area,
  `ngui_dialog_buttons(_ex)()` draws a right-aligned button row (Enter = the
  default, Esc or the close button = `NGUI_DIALOG_CANCEL`, an optional red
  destructive button) and drains leftover keys, and
  `ngui_dialog_open_message()`/`ngui_dialog_message()` are a message box
  sized to its wrapped text (`ngui_text_wrap()`).  Textedit's discard
  prompt, Disks' format/install/progress dialogs, the Files New folder
  prompt, the Tasks End task confirmation and the Chat channel/DM picker use
  it.  `ngui_file_dialog` is the modal
  Open/Save browser in its own dialog window (the app calls it on every loop
  pass; the first call opens the window): it lists the VFS (the root shows the mount table), with
  Up/Home/Refresh, a scrollable row list, a file-name field and
  Cancel/Open|Save.  Clicking a folder enters it, clicking a file selects
  it, double-click or Enter accepts, and Esc or the close button cancels; the file-name field
  also takes a path.  On accept it returns an absolute result path and stays
  active so the app can close it or show an I/O error for another try.
  Textedit uses it for Open/Save As and the gallery's Inputs section has a
  live demo.
- **Graphics**: `vga.c/h`, `vga_copy.S`, `blit.c/h`, `gpu.c`, `ati.c`, `cirrus.c`,
  `via.c`, `nvidia.c`, `nv50.c`, `pci.h` — VESA LFB + shadow buffer.  Drawing goes
  into a `struct surface` render target: `vga_target()` is the screen's shadow
  buffer unless the running process set an override (`vga_set_target()`, stored
  in the PCB so a preempted draw can never leak), and the kernel's pixel
  operations go through the `blit` vtable (`blit.c/h`: fill/copy/blend/canvas/
  present/flip).  The software table is the default and fallback on every
  machine; `blit_init()` binds a hardware backend (`struct blit_hw`) only for a
  probed GPU with a usable 2D engine -- Cirrus `GD5446` BitBLT (`cirrus.c`,
  fill/copy, 16/24/32 bpp) and VIA UniChrome/Chrome9 `hw_bitblt_1` chips
  (`via.c`: CLE266/K400/K800/PM800/CN400/CN700/CX700/CN750/K8M890/P4M890/
  P4M900, fill/copy, 16/32 bpp via BAR1 MMIO, including the CN400/PM800
  `1106:3118`) and the ATI Radeon R100/R200-family 2D GUI engine
  (`radeon.c`: 16 bpp fill/copy through the BAR2 direct registers,
  `BLIT_CAP_VRAM_WINDOWS`, a page-allocated VRAM free list and the
  R200/RV280 hardware cursor; offscreen surfaces stay below the cursor
  bitmap at the top of VRAM and require a 64-byte-aligned engine pitch,
  which `blit_vram_surface()` pads the row stride to).  A backend receives only
  `fill_surface`/`copy_surface` and an
  offscreen VRAM allocator; the shared wrappers in `blit.c` clip the rect,
  dispatch on `surface.vram`/`vram_off` (RAM targets such as the WM shadow and
  all non-VRAM machines take the software path unchanged), and fall back per
  operation on an engine error.  The engine waits are bounded and disable the
  backend on timeout.  `blit_vram_surface()`/`blit_vram_release()` allocate
  offscreen VRAM surfaces inside the 16 MB LFB mapping; `gfxbench` runs the
  same fill/copy/overlapping-copy sequence through the backend and the software
  reference on a 128x128 offscreen surface, compares the bytes read back and
  requires the engine to have executed the ops (`blit_hw_done`), then times
  engine fills/copies.  `display blit sw` forces the software backend for
  recovery and `display blit auto` probes again.  When a backend supports
  VRAM fill/copy and the framebuffer fits in the 16 MB LFB mapping (not
  32bpp RGBX, which would need a colour-byte swap), `vga_shadow_init()`
  selects **direct VRAM** mode if the LFB is cached/WC (`paging_lfb_wc()` or
  the ION alias) or, for a 16 bpp screen, if the backend also advertises
  `BLIT_CAP_VRAM_WINDOWS`; the Radeon 9200 on the MTRR-less Pentium 1 takes
  the latter path even though its LFB is uncached: a VRAM back buffer is allocated after the
  visible framebuffer, the display surface stays the LFB, and the ring-3 WM
  maps the back buffer (`vga_wm_surface()`; `paging_map_vram_page()` matches
  the LFB cache type), while `wm_server_attach()` reports
  `wm_screen_info.gpu` and disables the boot console so its late log writes
  cannot overwrite the first frame.  The WM draws the whole frame into the
  back buffer: `usurf_fill`/`usurf_copy` call
  `SYS_GFX_FILL`/`SYS_GFX_COPY` (`struct wm_gfx_fill`/`struct wm_gfx_copy`;
  only the WM may call them), which clip and run the 2D engine on the back
  buffer, while text, antialiasing and non-VRAM canvas blits draw through
  the user mapping.  A backend that also advertises
  `BLIT_CAP_VRAM_WINDOWS` (VIA and Radeon; both allocators keep a
  page-allocated reusable free list) stores each window's RGB565 front
  canvas in a VRAM surface when the screen is 16 bpp direct mode.
  `blit_hw.pitch_align` states the backend's required row alignment (8 for
  Cirrus, 16 for VIA's 128-bit pitch, 64 for Radeon), and
  `blit_vram_surface()` pads the row stride to it: the padding tail is
  never composited, while `SYS_WIN_PRESENT`, `wm_map_info.stride` and the
  userland canvas copy use the real pitch.  This keeps every width on the
  engine (including `w & 7 == 4`, whose 8-byte pitch the VIA engine would
  otherwise shift on odd scan lines).  `SYS_WIN_PRESENT` copies only the
  damaged rect from the client's RAM back buffer into that surface; the WM
  sees `wm_map_info.vram` and composites it with `SYS_GFX_CANVAS`
  (`struct wm_gfx_canvas`, syscall 145), which runs `blit_vram_copy()` on
  the engine from the window surface to the WM back buffer.  Other pixel
  formats, backends without the capability and allocation failures keep
  the original RAM front canvas and the mapped-canvas CPU path;
  `wm_server_map()` also maps VRAM front canvases so the CPU fallback still
  works.  `wm_present_info` carries up to `WM_PRESENT_RECT_MAX` (16)
  rectangles; the userland `add_rect()` coalesces duplicate/contained/
  touching rects with zero pixel waste and, when the list is full, merges
  the pair with the smallest added bounding-box area instead of folding
  everything into one giant rect.  `wm_server_present()` copies each
  present rectangle from the back buffer to the display LFB with
  `blit_present_rect()` (the engine's two-surface copy; a CPU row fallback
  if the engine fails) before redrawing the software cursor, so partial
  redraws never reach the display and the dock/menus do not flicker.  The
  software cursor's background save/restore reads and writes the display
  LFB in this mode.  Without a backend, or with a preserved shadow,
  everything stays on the original RAM-shadow path.  The screen info
  carries `wm_screen_info.uncached` (`!vga_fb_lfb_wc()`), and the WM sets
  `usurf.slow_vram` for every direct 16 bpp VRAM screen (`si.gpu &&
  si.bpp == 16`), because even WC-mapped VRAM has uncached reads.  CPU
  pixel paths stage each scanline through a cached row buffer
  (`uwm_row_load`/`uwm_row_store` in `uwm_blit.c`, 2048 pixels) instead of
  doing per-pixel VRAM read-modify-write: constant-alpha run blends
  (`uwm_blend_run_const`), cached icon sprite blits (`uwm_sprite_blit`),
  scaled app icons (`usurf_app_icon`), glyph/ufont text (`usurf_text`,
  `usurf_glyph`), mask icons (`usurf_icon_clip`), rounded-corner AA rows
  (`usurf_fill_round_alpha_clip`), CPU canvas fallback rows
  (`usurf_canvas`) and wallpaper rows (`wall_draw`).
  `usurf_fill_round_alpha()` also collapses the opaque straight slab of a
  rounded rectangle into one engine fill.  On the P5 (188 MHz, no SSE) an
  uncached 16-bit read-modify-write is ~1 MB/s, so the buffering matters;
  store fences (`sfence`) are emitted only when `cpu_has_sse2()` is true.
  `vga_target_damage()` is a no-op while the target is not the screen.  `cpu.c` detects SSE2 (CPUID, with the EFLAGS ID-bit probe and
  the CR4.OSFXSR/OSXMMEXCPT enable, since the kernel is -mno-sse) and the
  software fill uses an SSE2 row store when it is there -- streaming
  (`movntdq`, one sfence per fill) for rows that do not fit the cache, which
  avoids the read-for-ownership traffic that makes big fills DRAM-bound on the
  Atom.  `gfxbench` times the fill/copy/cell/canvas/flush paths and reports
  the bytes the presenter really copied (`vga_present_copied`).  The flush trims a shared
  damage list, so `vga_present_shadow()` refuses to re-enter while another
  process is mid-flush (a full-screen copy is long enough to be preempted).
  The boot log prints `blit backend: <name>`.  Drawing marks
  damage rectangles (a small
  list that merges rects when they overlap or touch, so a keystroke's cells
  collapse while unrelated damage stays apart); the main loop copies them to
  VRAM on every iteration under a byte budget (`VGA_FLUSH_BUDGET_BYTES`), no
  fixed frame rate.  A rect that fits the budget is copied whole, so a window
  repaint never tears; only a bigger one (a full-screen redraw) is chunked, and
  its remaining rows continue after the newer damage.  ATI Mach64 CRTC
  fixup; NVIDIA is VBE-only (never touch the legacy VGA CRTC).  On the ION the
  framebuffer is stolen DRAM and the VBE LFB is a BAR3 window into it; the
  BIOS leaves a 512 MB uncacheable MTRR over the PCIe apertures, and since the
  lowest-numbered matching entry wins, the aperture can never be
  write-combining (~33 MB/s of separate PCIe writes).  `nvidia_lfb_in_vram()`
  therefore locates the framebuffer in the stolen VRAM (marker through the
  LFB, page-granular scan of a cached mapping) and `vga_shadow_init()` writes
  through that alias once a WC MTRR covers the stolen range (only then -- a
  cached framebuffer would stop updating the screen).  Everything else keeps
  the UC LFB: `paging.c` maps LFB pages cacheable only when `mtrr_set_wc()`
  says it covered them.  On AMD family 15h, `mtrr_set_wc()` uses a separate
  path: at most eight variable MTRRs, only a free entry, a zero high mask
  (the LFB is below 4 GB) and **no write to `MSR_MTRRdefType`**.  The Intel
  path's read-modify-write of `MTRRdefType` reset the 970A-DS3P during the
  first paging init; the AMD path is validated on the board and enables WC.
  `vga_fb_lfb_wc()` reports the effective path and `gfxbench` prints it.
  `nvidia.c`
  identifies the card, maps BAR0/BAR1/BAR3 and reads the MCP7x stolen-VRAM
  geometry; `nv50.c` probes the nv50-family display engine at boot (read-only,
  serial/netmon). The ION/AT3IONT-I hardware cursor is deliberately not driven:
  the VBIOS keeps the display engine (INTR_1 bit 8, `0x6194e8` = 0x803), EVO
  DMA channels never fetch until nouveau's full takeover (which re-programs the
  mode itself), the cursor staging registers are engine-only, and a channel
  that has run cannot be restarted — see the header of `nv50.c`.
- **Panel backlight**: `backlight.c/h` — the Intel Cherryview/VLV display PWM
  for the internal panel (the HP Chromebook 11 G5's `google/setzer` VBT
  declares PWM controller 0, 200 Hz, active high).  It matches Intel
  `8086:22b0`/`22b1`, maps the graphics MMIO BAR, reads `BLC_PWM_CTL2`
  (`0x1E1250`, +`0x100` for pipe B) and `BLC_PWM_CTL` (`0x1E1254`), follows the
  pipe the firmware enabled and falls back to controller 0; the period comes
  from the firmware (`6000` = 19.2 MHz / (200 Hz × 16) when it reads zero).
  The 10% steps clamp at 5..100% and the level is not persisted across a cold
  boot.  The same driver now handles the Sunrise Point-LP PCH PWM on Kaby
  Lake (the Yoga 720's HD 620 `8086:5916`): `BLC_PWM_CTL2` at `0xC8250` and
  `BLC_PWM_CTL` at `0xC8254` in the GPU BAR (pipe B `+0x100`), with the same
  enable/period/duty layout.  The Yoga's firmware leaves a period of 535 and
  Linux's `intel_backlight` reports max 535 / current 96; the 5..100% steps
  work through the same `SYS_BACKLIGHT` and Settings path.  `io.c` maps F6/F7 (the ChromeOS EC action row) and `E0 14`/`E0 15`
  (standard brightness scancodes) to `backlight_step()` and consumes them.
  The Sony VAIO PCG-7D1M is the third backend (`snc.c/h`): its DSDT's
  SNY5001 `SNC` device exposes `GBRT`/`SBRT`, which are a two-step command
  protocol over a SMM-owned RAM mailbox (`OperationRegion (SMI0,
  SystemMemory, 0x7FEFAB38, 0x415)`: `BCMD` at +0, `DID` 32-bit at +1,
  `INFB` 16-bit at +5) plus a write to port `0xFE00` to ring the Sony SMI
  handler, which clears `BCMD` when done.  `snc.c` reproduces `PHS0`/
  `PHS`/`PHSB` exactly (`GBRT` = `PHS 0xC3` + `PHSB 0xCF`, `SBRT` =
  `PHSB 0xCD` + `PHSB 0xC4`) with a bounded `BCMD` poll, maps the mailbox
  uncached, and accepts the firmware's 1..8 levels (`GBRT` is 1-based:
  Linux's legacy SNY5001 path uses `SBRT(brightness + 1)` with
  `max_brightness` 7).  That path only answers in **ACPI mode**: the
  firmware ignores the mailbox while the chipset is still in legacy mode,
  so `kernel_main` must run `acpi_enable()` first (see the ACPI bullet).
  The panel is on the GeForce Go, so there is no Intel PWM on this machine
  and `backlight_present()` falls back to the SNC probe when no Intel
  display engine was initialised.
  A VAIO whose GPU is a GeForce Go 7-series (the PCG-7H1M's `10DE:01D8`
  G72M) gets the GPU's own PWM instead, probed before the SNC one:
  `blc_nv_probe()` maps BAR0 and drives PMC `0x15F0`, where bits 20:16 are
  the level and bits 4:0 the full-scale value the firmware programmed
  (`0x15` = 21 on this board, which is also nvclock's SmartDimmer maximum).
  The level is a fraction of that scale (`0x00010015` is the dimmest step,
  `0x00150015` full), so a percentage maps onto 1..scale; a level-only write
  zeroes the scale, which switches the PWM off and then makes every later
  level change invisible (the register changes, the panel does not).  Only
  `10DE:01D8` is claimed: the PCG-7D1M's NV44M (`10DE:0168`) has its panel
  wired to the SNC/EC and keeps that path.  On the PCG-7H1M the SNC level
  is stored by the SMM without programming anything (`SBRT` answers and
  even computes a duty word, the panel ignores it), the same result as
  Linux's sony-laptop on the VGN-FE models, where nvclock's SmartDimmer was
  the working workaround.  The probe order is Intel -> GPU -> SNC.
  The Fn+F5/F6 keys are EC query events on these machines: `hotkey.c` polls
  the EC GPE (the SCI line is masked at the PIC) and dispatches the `_Q50`/
  `_Q52` codes, with `keytest` printing them and `backlight probe` showing
  the GPE/EC state.  The PCG-7H1M's EC never raises `SCI_EVT` (the GPE line
  stays asserted while every query returns 0x00), so its Fn brightness keys
  do not reach the OS; the firmware keeps the event handling to itself.
  The `backlight [0-100|up|down|probe]` kernel command and `SYS_BACKLIGHT`
  (op 0 get, 1 set, 2 step) are the other interfaces.
  `struct wm_status` carries the level and a change counter
  (`backlight_seq()`); the ring-3 WM shows a centered 3 s bubble with a
  sun icon, the percentage and a bar after each change, and redraws it on
  every pass while visible so a window cannot cover it.
  The `keytest` kernel command drains the raw scancode tap in `io.c`
  (E0/make/break/decoded) for key mapping.
- **Text console**: `fbtext.c`, `font_8x8.c/h`, `io.c/h`, `screen.c/h` — 8×8 font,
  framebuffer glyph blitting (`fbtext_draw_cells`) and the fallback cell
  screen (`screen.c`, used by `io.c` when no tty owns the output).  The early
  `bootcon.c` draws 8×16 text (the same Terminus face as the terminal)
  directly into the LFB, top-left, with no heap/paging/shadow dependency; a
  full screen scrolls the console pixels up one 16-pixel cell instead of
  wrapping back to the top.  The ring-3 terminal renders its own rows into
  its canvas; the kernel window manager has no text-cell content path.
  `screen_damage_*` remains for the fallback screen's own bookkeeping.
  `fbtext` and `panic` stay 8×8; userland proportional text uses `ufont`
  (below).
- **Wall clock / time zone**: `rtc.c/h` reads and writes the CMOS RTC.  Reads
  honour the register-B BCD/binary and 12/24-hour modes, retry around the
  update cycle, and expand the two-digit year with a 1970-2069 window
  (70-99 -> 1900s, 00-69 -> 2000s), so a dead-battery default such as 1980 or
  1990 reads correctly.  Writes use the RTC's SET bit, preserve its mode bits
  and validate leap years and 1970-2069; on ACPI machines the FADT century
  byte (exposed by `acpi_rtc_century_reg()`) is written too, so other software
  sees the right century.  `SYS_RTC_GET`/`SYS_RTC_SET` (104/105) expose the
  full `struct sys_datetime` in **UTC** (the clock, `time_t` and NTP never
  move with the zone).  The civil zone is `kernel/tzconf.c/h`: a POSIX TZ
  string (`CET-1CEST,M3.5.0,M10.5.0/3`) parsed and resolved by the shared
  freestanding engine `common/tz.c/h` (also linked into libc), persisted in
  `/data/TZ.CFG` (magic `NBTZ1`, else `/share/tz.cfg`) and loaded by the
  boot-scan thread next to `sys_mount_load_config()`; the default is `UTC0`
  and `tzconf_init()` logs `tz: UTC (UTC0)`.  `SYS_TZ` (134: get/set/local-now)
  and `SYS_RTC_SET_LOCAL` (135, local fields -> UTC RTC) are the ABI;
  `SYS_RTC_HMS`/`SYS_RTC_DATETIME` (56/69) are the display views in the
  configured zone.  The zone table for the UI is `include/tz_zones.h`
  (append-only X-macro: label + POSIX rule).  The WM top-bar date/time is a
  click target for the quick-settings popover; the Settings app's Date &
  Time page has the local-time editor, a time-zone list and a fixed-offset
  field (the start menu's Date & Time entry opens that page, whose "Sync NTP"
  button fetches UTC through
  `SYS_NTP_SYNC` and writes it with `SYS_RTC_SET`).  The `date` command prints
  the local classic `date` line (`-u` for UTC) and a small `+FORMAT` subset
  with `%z`/`%Z`; `tz` shows/sets the zone (`tz list`, `tz Europe/Berlin`,
  `tz +05:30`, `tz posix <SPEC>`); chat renders message times in the local
  zone and FAT entry timestamps are written in local time.  A boot can show
  UTC in the bar for the first second or two until `/data` is mounted.
- **Fonts**: `ufont.c/h`, `ufont_ttf.c`, `ufont_draw.c`, `ufont_file.c`,
  `ufont_woff.c`, `ufont_woff2.c` — a
  fixed-point (26.6, no FPU) TrueType parser and antialiased rasterizer for
  ring-3 text.  The byte/Latin-1 path remains the default; cmap format 4 and
  format 12 are supported, and the new UTF-8 `ngui_text_utf8*`/
  `ngui_menu_item_utf8` APIs fall back per codepoint to the monochrome
  `fonts/emoji.ttf` subset (`ngui_font_attach` loads it lazily).  The
  existing faces are the Arimo regular/bold/italic/bold-italic and Liberation
  Mono subsets plus Noto Emoji in `fonts/`, packed into `/ramfs/fonts`.  The
  emoji subset is limited to common single-codepoint glyphs that fit the
  rasterizer (256 points / 16 contours); ZWJ sequences, flags, color glyphs
  and shaping are not supported.  `ufont` owns one `malloc` arena for face
  data and glyph masks (512 KB, `UFONT_ARENA_BYTES`; the browser asks for
  3 MB with `ufont_set_arena_bytes()` before `ngui_init`, since its web
  fonts live there too); up to 32 faces (`UFONT_MAX_FACES`), files up to
  1 MB (`UFONT_MAX_FILE`).  `ufont_woff.c` (linked only into the browser
  and the host test, because it needs `inflate`) rebuilds the sfnt from a
  WOFF 1.0 file's per-table zlib streams.  `ufont_woff2.c` does the same for
  WOFF 2.0: it Brotli-inflates the table data (the vendored decoder in
  `third_party/brotli/`, MIT) and rebuilds the bitmap-of-varying-length
  directory, the triplet-encoded `glyf` table plus its `loca` offsets, and
  an hmtx whose left side bearings were dropped, then writes a complete
  sfnt (table directory, checksums, `head.checkSumAdjustment`).  It is a C
  port of the single-font path of Google woff2's `woff2_dec.cc`; CFF
  (`OTTO`) and collections are refused, as the engine only draws `glyf`
  outlines.  Both decoders are gated behind the browser's `font_fetch` and
  never linked into the kernel.  Each face caches the hmtx advance of codepoints 0..255
  (`ufont_face.adv_units`, filled on first use), so text measurement
  skips the cmap search per character (the browser measures ~10 M
  characters per heise load).  `ngui_font_attach/detach` (ngui) and `usurf_font_attach`
  (`uwm_lib`) load faces and leave the 8×16 bitmap fallback when they are
  absent.  The **browser calls `ngui_font_detach` before `heap_reset()` and
  reattaches after `heap_start()`**, because its page heap is reset on every
  navigation.  Terminal cells and the old terminal-canvas `edit` command
  deliberately keep the 8×16 bitmap grid; ngui text fields use the
  proportional face, and `ngui_text_area` uses the mono face with measured
  caret, selection and soft wrap.  Host test: `make test-font`
  (`ufont_test.c`, including the WOFF round trip against
  `testdata/fonts/sans.woff`, which `tools/mkwoff.py` builds from
  `fonts/sans.ttf` with stdlib zlib, and the WOFF2 round trip against
  `testdata/fonts/sans.woff2`, which Google's `woff2_compress` builds from
  the same TTF: metrics and every glyph mask of codepoints 32..255 must
  match); `make fonts` regenerates the subsets.  No hinting, CFF/variable fonts, shaping, bidi or
  full Unicode yet.
  `common/div255.h` is the exact /255 shift/add used by the alpha blends
  (`ufont_draw.c`, `ngui.c`, `uwm_lib.c`, `img_blit.c`); the -Os build
  otherwise emits a hardware DIV for the constant divisor, three per
  antialiased pixel.
- **Shell**: the shell core is `user/lib/shell/ushell.c/h`, shared by the
  windowed terminal (`user/apps/term/ucmd_term.c`) and the telnet server
  (`user/apps/telnetd/ucmd_telnetd.c`).  It owns the input line and caret,
  a 16-entry history, Tab completion (builtins and every PATH directory,
  listing the candidates on an ambiguous prefix), the builtins `cd`, `pwd`,
  `path`, `help`, `clear`, `ps`, `kill`, `exit`, PATH resolution and command
  execution; a host supplies keys and an output sink through
  `struct ushell_io`.  `term` keeps the row log, scrollback, reflow and
  rendering; `telnetd` keeps the listener, IAC/CRLF layer and its deny lists,
  and decodes `ESC [ A/B/C/D/H/F`/`3~`/`1~`/`4~/7~/8~` into shell keys.  The
  default PATH is `/ramfs/bin:/share/bin` in both, `exit` closes the terminal
  window or ends the telnet session, and a command runs on the host's tty
  (`term`: its own, telnetd: a private `SYS_TTY_ALLOC`).  `terminal.c` keeps
  the privileged kernel command registry and `term_kcmd_spawn()` used through
  `SYS_SPAWN_KCMD`; commands are files on the PATH, so a packed command can
  shadow a kernel one.  The in-kernel terminal entry point (`term_entry()`,
  `term_run()`) is gone.
- **Fatal exception screen**: `panic.c/h`, `timer.S` — on a ring-0 fault,
  dumps vector/error code, GPRs, CRs, EIP instruction bytes and stack
  return-address candidates straight into the LFB (and COM1) before halting;
  see the panic section below.
- **ext2/3/4**: `ext.c/h` is a second block-backed `fs_ops` backend, mounted
  by `mount_one()` after the FAT probe on every partition.  It reads 1K/2K/4K
  blocks, 32/64-byte group descriptors, direct/indirect maps and extent trees,
  plain and htree directories (a linear leaf scan; no half-MD4/TEA hash),
  sparse files, fast/slow symlinks, and `metadata_csum` volumes without
  verifying checksums.  An unclean journal is not replayed (read-only with a
  warning).  Writing is limited to a clean ext4-lite layout: no
  `has_journal`, no `metadata_csum`, no bigalloc, no
  encryption/casefold/inline data; `ext_inode_write_data()` uses one extent
  for a contiguous allocation and direct/indirect blocks otherwise, with
  bitmap/group/superblock counters and directory block/inode allocation.
  `gdt_csum` volumes are writable: group descriptors are checksummed on
  every update, an `INODE_UNINIT` group gets its inode table and inode
  bitmap initialised on the first allocation, and a `BLOCK_UNINIT` group
  with no flex_bg/resize_inode (the formatter's layout) gets its block
  bitmap reconstructed on first allocation.  A Linux flex_bg
  `BLOCK_UNINIT` group is skipped by the block allocator (its metadata lives
  in another group, so the bitmap cannot be rebuilt safely).
  A hash-indexed directory refuses entry creation/rename (`ENOSPC`) because
  placing the name needs the dx hash; unlink/overwrite work.
  `extformat.c/h` creates the matching 1K-block layout (`format <dev> [size]
  ext4`; MBR + one Linux partition at LBA 2048, 8 MiB minimum, full groups
  plus a usable tail group, 512 inodes/group (one per 16 KiB, mke2fs's
  default density), 256-byte inodes, sparse-super slots, lost+found).
  It enables `GDT_CSUM` and lazy group init: group 0 is zeroed, every
  other group is `INODE_UNINIT | BLOCK_UNINIT`, and the driver initialises a
  group's inode table, inode bitmap and block bitmap on first use.  A format
  therefore writes only group 0's bitmaps/table, the GDT and the last
  group's block bitmap (about 1 MB on a 16 GiB volume) instead of 1.6% of the
  volume in inode-table zeros, which made USB formats take minutes.  The
  primary GDT is written in 16 KiB chunks, not one 1 KiB block per USB
  command, and 100% is printed only after the final primary superblock.
  Sparse backup superblock/GDT copies are deliberately not written: each
  one costs a full GDT copy (tens of MB on a large stick) and made the
  format hang at 99%; e2fsck accepts the reserved but empty slots and
  recovery relies on the primary copy.
  `gpt.c/h` reads a GPT header and up to 16 entries so Linux GPT data disks
  (and the UEFI ESP) are visible; NebOS install/boot remains MBR.  Mount
  names are `<dev>pN`; policies/`ro` apply as for FAT.  Host test:
  `make test-ext` (`ext_test.c`, self-formatted image, read/write/remount).
- **Filesystem**: `fat.c` (FAT12/16/32 read/write with VFAT long names,
  device-parameterized; host test `make test-fat`),
  `vfs.c` (mounts every FAT or ext volume under `/`), `fatdetect.c`/`fatformat.c`,
  `blkdev.c` (floppy + IDE + SATA + eMMC + USB registry), `ata.c` (ATA PIO, either the
  legacy ports or the PCI IDE interface's native BARs — `ata_init_ports()`,
  which collects every class `01:01` function and uses the first one whose
  channels answer a data disk: a chipset can expose two, and on the Sony VAIO
  PCG-7H1M the first (ICH7-M PATA `27DF` at `00:1F.1`, unassigned BARs, no
  disk) otherwise hides the second (SATA `27C4` at `00:1F.2` in IDE mode,
  `0x18C8`/`0x18C0`, holding the 100 GB Fujitsu disk).  It also collects the
  VIA VT6420/VT8237 integrated SATA function (`1106:3149`, class `01:04`),
  enabling its channels, native mode and the WD FIFO watermark like Linux's
  `sata_via` before probing the SFF task files behind BAR0..3, so a SATA disk
  in the BIOS RAID mode appears as a normal ATA disk.  An empty channel that
  reads back `0x20` (VIA's "no device": drive write fault without DRDY/BSY)
  is treated as floating, and an IDENTIFY response is accepted only when the
  model starts with a printable character (at least four printable bytes, no
  leading NUL), word 49 bit 9 reports LBA support and the capacity is
  non-zero.  The VT8237's empty PATA channels return a constant stream with
  an empty model, no LBA bit and a bogus capacity; the old code took it for
  four disks, so the EPIA boot spent ~90 s in mount timeouts and registered
  non-existent `ide0..3` entries;
  multi-sector PIO waits for DRQ before every sector, since drives drop it
  between sectors, uses `rep insw`/`rep outsw` for the sector data, polls
  the command-block status rather than the alt-status BAR, and falls back
  to single-sector commands when a bridge leaves DRQ pending after a
  multi-sector transfer),
  `disk.c` (FDC + ISA DMA ch2, retries).  For USB devices,
  `blk_read`/`blk_write` copy any buffer outside the identity-mapped low
  1 GB through a lowmem page run: the USB HCDs program DMA with the buffer
  address as a physical address, so a ring-3 heap pointer at
  `USER_BASE`/`USER_HEAP_BASE` must never reach the controller.  Kernel
  metadata buffers stay direct.  AHCI copies through its own bounce; ATA,
  SDHCI and the floppy use PIO or their fixed DMA buffer.  `vfs.c` exposes an
  `fs_ops` vtable
  (FAT, `/share`, the ext backend and the ramfs implement it) so the file
  service and the shell never
  touch `fat_*` directly; `vfs_resolve()` normalizes the path relative to the
  mount (drops `.` components, collapses and trims slashes) so directory
  paths from Tab completion ("/ramfs/bin/") work.  `sys_fs.c` is the file
  service for ring-3 commands:
  whole-file read/write, index-based directory listing, mount listing,
  unlink/mkdir/rmdir/rename (writes to the ramfs return a read-only error;
  a rename across mounts returns `SYS_EXDEV` and the Files app turns that
  into a copy + delete).  It also owns the handle API (`SYS_OPEN`/`READ`/
  `WRITE`/`SEEK`/`CLOSE`/`FSTAT`/`FTRUNCATE`/`PREAD`/`PWRITE`, 138–142 and
  147–150): a per-process table of `VFS_FD_MAX` (16) handles, allocated from
  the kernel heap on first use and closed by the reaper.  `SYS_OPEN` takes
  `SYS_O_RDONLY`/`WRONLY`/`RDWR` plus `CREAT`/`EXCL`/`TRUNC`/`APPEND`;
  `SYS_WRITE` writes at the implicit position, `SYS_PREAD`/`SYS_PWRITE` take
  a `struct sys_rw` (fd, buf, len, off) and leave the position alone, and
  `SYS_FTRUNCATE` resizes.  `SYS_SEEK` may move past EOF (a later write
  zero-fills the gap); positions and sizes are 32-bit with a 2 GiB seek
  ceiling.  A handle stores the mount slot and its generation, the flags,
  the size/position and a backend identity (FAT directory/name plus cluster
  cursor, ext inode, `/share` stable entry id).  FAT and ext re-read their
  metadata per operation and `/share` keeps stable ids, so two handles see
  each other's writes without a page cache.  A FAT handle caches its short
  directory-slot location (one sector read/write instead of a directory walk
  per update) and its chain tail/sequential write cursor, so appending a
  file in chunks extends the chain and updates the entry without re-walking
  the whole chain each time; a changed size or chain identity resets the
  cached cursor.  FAT reads keep a small 4-sector metadata cache (FAT and
  directory sectors, updated on writes and cleared by `fat_mount`) and
  `fat_read_at()` coalesces a contiguous run of whole clusters into one
  block-device read, so a sequential file read no longer seeks to the FAT
  and directory for every chunk/cluster.  A remount, format, unlink,
  rename or rmdir bumps the mount generation; stale handles return
  `SYS_ESTALE` instead of touching freed FAT chains or ext inodes.  Handles
  are not inherited by children; unlink-while-open (POSIX deferred unlink)
  is not supported.  The FAT and ext backends implement partial `write` and
  `truncate` (FAT allocates/extends/trims clusters and zeroes gaps; ext
  converts an extent-based inode to the direct/indirect block map when it
  needs per-block allocation and keeps holes sparse); `/share` reallocates
  its page run in place and content writes keep the entry id/mount
  generation.  Whole-file `SYS_WRITE_FILE` remains for old path-based
  callers.  `SYS_RENAME` (131) renames a file or directory
  within one mount, including a cross-directory move (a moved FAT
  directory's `..` entry is updated; `/share` rewrites the whole path
  prefix), and refuses a directory move into its own subtree.  A file
  operation enters a non-preemptible section (`preempt_disable`, with
  interrupts on for the floppy's IRQ 6) because the FAT driver has static
  state; `sys_fs_enter()` records the caller's interrupt flag and
  `sys_fs_exit()` restores it instead of forcing `cli`, so a syscall (which
  enters with IF clear) still leaves with IF clear while a kernel-thread
  caller (`sys_mount_load_config()` in the boot scan, ELF spawns) keeps
  interrupts enabled; `vfs_scan_busy` and `format_busy` make it sleep first when a mount
  scan or a destructive format owns the disks.  A format releases the BKL for
  its raw-sector loop, the final cache flush and the remount, so the WM and
  terminals keep running (a stalled USB read after the format must not freeze
  every syscall); `sys_fs_begin()`
  applies the `format_busy` wait only to mounts on the formatted device
  (`format_target`), so `/ramfs`, `/share` and a `/data` volume on another
  disk stay usable during a format.  `storage` skips its rescan while a
  format runs instead of sleeping for the whole job, and a USB format owner
  is a sleepable USB waiter (`usb_can_sleep`), so HID and other CPUs keep
  running.  A long read is split across several syscalls, so each section
  holds the BKL for one chunk, not for the whole file: `u_read_file()` in
  `ucmd_lib.h` reads 16 KB at a time (every whole-file caller, including the
  browser's local pages, `view`, `websrv` and `textedit`, gets that for
  free), `play` loads a track into the heap in 16 KB chunks and decodes
  it from RAM (`u_read_file`), the GUI `player` reads its file in 64 KB
  chunks from its main loop and decodes it from RAM, and
  `sys_fs_load_file()` loads a spawned ELF in 16 KB chunks
  (re-resolving the path and checking the handle generation between them).
  A 16 KB read is ~16 ms on a 1 MB/s USB stick and a few milliseconds on a
  real ATA/SATA disk; an emulator's polled PIO path is slower per sector, so
  the measured hold there is a few tens of milliseconds (`sched` reports it).  Writes are
  still one whole-file operation (`SYS_WRITE_FILE`), so a large WebDAV PUT
  keeps its long section.  Expect a brief stall (not ticks —
  the PIT keeps running) while a command reads or writes a disk.  A raw
  sector read (`SYS_BLK_READ`, the Disks app's partition view) publishes
  itself as a scan-owned section but does not disable preemption: disk file
  operations wait, while the USB HCD waits can sleep/yield, so a stuck USB
  disk cannot freeze the WM.  A `BLK_USB` raw read also sets
  `usbmsc_set_probe_only(1)` for a single 5 s attempt instead of the full
  reset/retry chain; once a slot has failed, `usbmsc_slot_failed()` makes
  later raw reads return `EIO` immediately, and a full `storage` scan
  clears the mark.  Directory
  listings cache the first
  8 entries of the last FAT directory (`fat_cache` in `vfs.c`, one
  page-allocated block so it does not sit in BSS), so the
  WebDAV server's index 0..N-1 sequence is one directory walk instead of N;
  any write/mkdir/rmdir/unlink invalidates it.  The ext backend keeps its own
  resume cursor for an index sequence.
  A rescan (`vfs_mount_all()` from the boot `bootscan` thread or the
  `storage` command via `sys_fs_scan()`) re-adds `/ramfs` and `/share`
  first; their operations (and SYS_SPAWN of a RAM path,
  `sys_fs_enter_path()`) do not wait for `vfs_scan_busy`
  (`vfs_mount_is_ram()`), only disk paths do.  The scan runs preemptible;
  the floppy/ATA/AHCI/SDHCI wait loops (including the SDHCI command,
  clock/reset and CMD1 power-up polls) call `vfs_scan_poll(t0)` /
  `vfs_scan_relax(ms)`, which sleep (dropping the BKL) only for the scan's
  owning process, with interrupts on and preemption enabled, and only once
  a wait passes 2 ms; at boot in the idle context and in normal I/O they
  are no-ops.  A USB disk read by the rescan claims the USB bus
  (`usb_bus_claim_wait()` in `usbmsc_read/write/flush`), so its HCD waits yield
  as well (see the USB bullet).  A mass-storage claim from a kernel-thread
  command (format/install, which run on the BSP) lets HID interrupt polling
  (mouse/keyboard) continue, so a long format or install cannot freeze the
  pointer and keyboard.  A bus scan still blocks HID polling (it resets ports
  and frees slots), and so does a ring-3 storage operation (it can run on an
  AP while the kworker polls on the BSP and the EHCI driver has no lock).  So
  `storage` no longer freezes the WM.  `disk_probe()` skips
  a floppy whose CMOS drive type (register `0x10`) is 0.  `mount_device()`
  recognises the NebOS MBR layout (`mbr_is_nebos_layout()`: active type-0x06
  P1 at LBA 63 of 1024 sectors and P2 at LBA 1088) and skips P1 without
  reading it, so scanning the boot stick costs only its MBR read; every
  non-empty partition is probed with FAT and then ext (a valid GPT is parsed
  by `gpt.c`), and a partition whose first sector is unreadable is skipped.
  A disk with no partition table is probed as a superfloppy only when its
  MBR sector is empty or still looks like a FAT boot sector.  This also
  mounts the UEFI ESP (type 0xEF) as `<dev>p3`.
  The boot call passes `skip_usb`: USB block devices are logged as `deferred`
  and mounted later by `vfs_mount_usb()` after the boot-scan window has
  closed, so a card reader or stick that NAKs its first media read for
  seconds cannot delay the desktop, `/ramfs`, `/share` or the network.  The
  background pass appends to the existing mount table and skips devices that
  are already mounted; the `storage` command's rescan still uses the full
  scan (`vfs_mount_all(0)`).  The background pass sets
  `usbmsc_set_probe_only(1)`: a device's first media read gets one 5 s
  attempt without the reset/retry chain, so a stuck USB disk cannot hold
  `vfs_scan_busy` behind the boot.  A later `storage` rescan uses the normal
  15 s first-read deadline and retries (`MSC_FIRST_READ_MS`).
- **Installer**: `install.c/h` — the privileged `install <target> [source|self]`
  command clones the live NebOS image or writes the running image.  A clone
  detects a source by the MBR plus the LBA-63 boot-sector signature (`NEBOS`
  OEM string, `kernel_lba` 64, `pack_lba` 1088), computes the used length from
  the end of P1..P3 (P4 is the data volume and is never cloned), allocates a
  page buffer for the whole image and reads the source into RAM first (LBA
  1..62 are synthesized as zeros instead of read).  It prepares/keeps P4,
  writes the target from RAM in chunks with the source no longer active,
  merges the target's P4 entry into the source MBR, writes the MBR **last**,
  flushes and verifies by checksum before remounting the target.  A
  source-read failure therefore leaves the target untouched.  The source read
  keeps the BKL (a USB3 stick must stay active across chunks); the target
  writes release it per chunk so the WM/terminal stay responsive.  It reuses
  `format_busy`.  The source can be `usb0` (USB mass storage), IDE, SATA or
  eMMC; the target is any non-floppy block device with enough sectors.
  `install <target> self` writes the retained gzip boot image and the
  kernel bundled at `/ramfs/install/kernel.bin` to P1/P2, patches the boot
  sector's exact `kernel_sectors`, keeps an existing P4 and creates/formats
  it when absent.  A target without the NebOS layout (blank HDD, or a disk
  that was never installed) gets one created from the two image-builder
  sectors the pack carries, `install/mbr.bin` and `install/boot.bin`: the
  MBR template (P1 active at LBA 63, P2 at 1088) with P2 typed `0x7F` and an
  existing `NEBOSDATA` P4 merged in, and the raw `boot.S` sector with
  `kernel_lba` 64 / `pack_lba` 1088 and the real `kernel_sectors`.  P2,
  kernel, boot sector are written first and the MBR **last**, so an
  interrupted fresh install is not bootable.  The result is BIOS-only (no
  ESP) and always has /data.  It refuses a raw runtime pack
  (`cmds-dev`/`net-cmds`/`kernel-dev`); use `net-install` for that.  From a
  lite (floppy/CD) boot `install self` cannot run (no
  `/ramfs/install/kernel.bin`), but the templates are in both packs, so
  `make net-install NETINSTALL_TARGET=<dev>` creates the same fresh layout
  over the network.  `target=auto` picks the only non-USB NebOS disk, so a
  fresh install always names its target.
- **Storage manager / mount policies**: `ucmd_disks.c` (`disks`, the
  start menu's `Disks` entry and the `Disks` button in the `files` toolbar) is the ngui view of storage; the
  `storage` command stays the text view.  It lists the present block
  devices (empty IDE/eMMC slots are hidden), reads sector 0 and each
  partition's first sector with `SYS_BLK_READ` (119, one 512-byte sector,
  under `sys_fs_enter`, copied through a kernel buffer) to show the MBR,
  NebOS boot partition, rootfs, FAT type and label, and lists every mount
  with its source volume (`struct sys_mount` now carries `dev` and `key`).
  Floppies are never read raw.  `SYS_MOUNT_CTL` (120) sets/gets a
  `struct sys_mount_policy` keyed by the volume's default mount name
  (`ide0p1`, or the device name for a whole-device volume): a mount name,
  `SYS_MOUNT_RO` and `SYS_MOUNT_NOAUTO`.  `vfs.c` keeps up to 16 policies in
  RAM; `mount_one()` applies them on every scan (a policy name loses to a
  name already in use) and a set remounts that device at once.  Writes,
  unlink, mkdir, rmdir and rename on a mount with `ro` set return
  `SYS_EROFS`
  before the backend (`sys_fs_begin_w`).  The app saves the table as
  `MOUNTS.CFG` (`"NBMNT1\n\0"` + records) on the `NEBOSDATA` volume; the
  `bootscan` thread calls `sys_mount_load_config()` after `vfs_mount_all()`
  and again after `vfs_mount_usb()`, applying a `/data/MOUNTS.CFG` that only
  appeared with the deferred USB volume.  The data volume itself is not editable
  from the app (it stores the file).  Format and install run the kernel
  commands with `-y` (which skips their raw-keyboard y/n prompt; the app
  confirms in its own dialog) through `SYS_SPAWN_KCMD` on a private tty and
  show the output; success is read from the command's own `done` marker line
  (`format` prints exactly `done`, `install` prints `install: done; ...`;
  `install`'s trailing `/data` status line comes after it).  The format
  dialog's `ngui_dropdown` selects the filesystem (FAT or ext4) and appends
  `ext4` to the command.  The job dialog
  draws an `ngui_progress_bar` from the `format: N%` lines; `install` has no
  numeric progress, so its bar appears only when a successful job finishes.
  A warning that happens to contain "failed" (a cache flush) is not a
  failure.  The install dialog clones (`install -y <dev>`, which keeps the
  ESP) when another NebOS disk is attached, and otherwise runs `install -y
  <dev> self`: a CD/floppy boot has no source block device, and `self` writes
  the running image, letting the kernel create the BIOS-only layout on a
  blank disk.  An installed disk therefore offers *Update* plus *Reinstall*
  with a clone source, and only *Update* without one; a blank disk's
  *Install* is the clone or the `self` form, with the dialog text saying
  which.
- **`/share`**: `share.c/h` — writable, page-backed in-memory filesystem for
  network uploads (the netbooted board may have no writable disk).  Entries
  are full relative paths (like the pack ramfs) plus explicit directory
  entries, so empty directories work; names are plain strings (up to 63
  bytes), file data comes from `mm_alloc_pages()` and is freed on
  replace/delete.  Limits: 64 entries and 16 MB, volatile across reboot/kexec.
  Mounted at `/share` by `vfs_mount_all()`, so it appears in `ls /` and the
  `files` GUI.  `SYS_FS_STAT` exposes size/dir/read-only, and `sys_dirent`
  carries a display name (64 bytes) plus `raw_83` so FAT's space-padded
  fields and the name-string filesystems share one ABI.
- **`/data`**: the installed disk's partition 4 is a writable FAT volume with
  the label `NEBOSDATA`, created by `install`/`install self` at LBA 34816
  (after P1 kernel, P2 rootfs pack and P3 ESP) and filling the rest of the
  disk.  `vfs.c` mounts the first volume with that label as `/data` (not as
  `<dev>p4`); the mount table records its source device so remount/unmount
  works.  Files can use VFAT long names (up to 255 UTF-16 units); the
  pre-existing config files keep their 8.3 names (`WALLPAPR.BIN`,
  `SETTINGS.CFG`, ...).  A reinstall replaces P1..P3 and keeps P4; `net-install` never touches it.  The data
  volume is not available on the live USB unless that stick was installed.
  The image viewer stores the desktop wallpaper in `WALLPAPR.BIN` here (the
  WM's `wall_load()` looks for it at boot and after a change).  The file
  manager stores its list/icon view choice in `FILES.CFG` (grid by default;
  `/share/files.cfg` without `/data`).
- **SATA/AHCI**: `ahci.c/h` — polled AHCI driver (first controller only, PCI
  class `01:06:01`, no IRQs, no NCQ): port bring-up with COMRESET, IDENTIFY
  (shared `ata_identify_parse()` with `ata.c`) and READ/WRITE DMA EXT through
  a page-allocated bounce buffer (nothing large in BSS). Disks are registered
  as `sata0`..`sataN` (named by AHCI port index) and mount like IDE disks
  (`sata0p1` for an MBR partition). >2 TB disks are clamped to 32-bit LBA;
  a disk added after boot needs a rescan (no COMRESET hotplug).
- **eMMC/SDHCI**: `sdhci.c/h` — polled SDHCI driver for the Intel Braswell
  MMC function at PCI `00:10.0` (8086:2294, class 0805, the HP Chromebook
  eMMC). `sdhci_init()` resets the host, selects the 1.8 V rail from the
  capabilities and enables Host Control 2's 1.8 V signalling, runs a 400 kHz
  init clock, then CMD0/1/2/3/7/16 and CMD8 to read the 512-byte EXT_CSD
  (`SEC_COUNT` at 212, `CACHE_SIZE` at 249), and switches to a 25 MHz data
  clock. Sector I/O is CMD17/CMD24 over the polled PIO buffer port (one
  512-byte block per command; no DMA, IRQ, CMD6 bus-width/high-speed switch
  or hotplug).  The read/write loops call `sched_yield()` every 32 sectors so
  a long format does not starve the WM/terminal (a normal file read has
  preemption disabled, so the yield is a no-op there). `blkdev.c` registers
  it as `mmc0`, so `storage`, the VFS MBR+ FAT mount path and `format mmc0`
  work exactly like an IDE/SATA disk; `sdhci_flush()` issues the CMD6
  `FLUSH_CACHE` when the card reports a write-back cache. A stock eMMC holds
  the ChromeOS image, so formatting it is destructive.
- **Serial**: `serial.c`, `serial_ring_buf.c/h`, `serial_loop.c` — 16550 UART
  with a receive ring drained from the PIT stub and the `serial test`
  loopback check.  `serial_init()` probes COM1 first: a missing UART leaves
  LSR and IIR at `0xFF` (a real 16550 has LSR bit 7 zero and a `0x01`/`0xC1`
  IIR), so the port is marked dead and printed as `com1: absent` on the boot
  console; it is never programmed or polled again.  `serial_poll()` also
  refuses a floating LSR and only drains while DR is set.  This matters on a
  serial-less laptop: the Yoga 720-13IKB has no legacy COM1 (only the LPSS
  UART at MMIO, Linux's `ttyS4`), and the old 256×2 I/O drain ran on every
  1 kHz PIT tick over eSPI, costing more than the tick itself and freezing
  the boot after `[process]`.  `serial_putc()` still feeds the bootconsole
  and netlog mirrors before its dead check.  The boot console also prints
  `timer: pic|idt|lapic|pit|sti` around `timer_init`, a one-shot `tick` on the
  first PIT interrupt, and `smp: ap N` while the APs start; `pit_ticking()`
  requires three ticks so a one-tick/blocked PIT cannot silently stall in
  `smp_init()`'s `get_ticks_ms()` waits.
- **Device names (`lspci`/`lsusb`)**: `include/devid_abi.h` defines the
  `NBDID1` bundle, `tools/mkdevids.c` builds it from the host's
  `pci.ids`/`usb.ids` (`PCI_IDS`/`USB_IDS` override the search; missing
  files print a note and build the packs without names), `common/idsdb.c`
  validates it and binary-searches its six sorted `{u32 key, u32 name}`
  tables, and `kernel/devids.c` wraps it with the ramfs path
  (`devids/devids.bin`, revalidated on every lookup so a `cmds-dev`
  replacement can never leave a cached pointer).  Keys are
  vendor, `vendor<<16|device` and `class<<16|subclass<<8|progif`; the bare
  class name uses `DEVID_KEY_TOPCLASS` so `C 06 Bridge` cannot shadow the
  `0600 Host bridge` subclass.  Names are folded to ASCII by the generator
  (the terminal/ngui text paths are Latin-1) and identical strings share one
  pool.  `lspci` prints `class CCSS <subclass> [(progif)] irq N: vendor
  device` and matches names in its filter; `lsusb` adds vendor/product to the
  `Bus N Device A: ID vvvv:pppp` line, the class/subclass/protocol names to
  interface lines, and the PCI name to each controller line.  The full pack
  carries the device tables (~1.53 MB raw, ~0.5 MB gzip); the lite pack is
  built with `--no-devices` (~193 KB raw) and shows vendors and classes only.
  Host test: `make test-devids` (fixtures in `testdata/devids/`).
- **Network**: `netdev.c/h` — NIC driver registry (`struct netdev`, first probe
  wins; drivers: `e1000e.c` Intel e1000/PCH LAN (82540EM emulated,
  82577LM/82578/82579; polled, PCI INTx disabled before MMIO, PCH D0 and
  no BAR sizing so the ME/AMT cannot leave the BAR undecoded; skips the
  global MAC reset while the link is up, because the PCH/ME wedges on the
  CTRL_RST access; the PCIe GIO-master-disable handshake is skipped on the
  conventional-PCI 82540EM, whose STATUS bit 19 never clears in QEMU and
  used to cost the full 1 s timeout at every boot; extended RX descriptors only when `RFCTL.EXTEN` reads
  back set; the 82540EM (`0x100E`) is pinned to the legacy write-back
  layout, because it has no RFCTL but QEMU stores the register, so EXTEN
  reads back set while the device still writes legacy descriptors),
  `r8168.c`
  RTL8111/8168 family, including the RTL8111E on the Gigabyte 970A-DS3P
  (PCIe, polled, C+ mode, 64-entry RX ring; an RX overflow /
  descriptors-unavailable event only flags `rx_restart_pending`, and the
  ring is re-armed once the frames already in it were read -- restarting
  at once discarded up to 64 good frames per overflow), `e100.c`
  Intel 8255x (82557/82558/82559, 82550/82551 and the 82562 with its
  integrated PHY: the Sony VAIO PCG-7H1M's 8086:1092 82562GT "PRO/100 VE",
  and QEMU's `i82557a`..`i82562` models), `via_rhine.c` VIA Rhine
  (VT86C100A/VT6102/VT6105/6105L/6105M and the VT8235/VT8237 integrated
  MACs, i.e. the VT6103 PHY on the VIA EPIA boards: I/O BAR0, 16 RX /
  4 TX descriptor rings in lowmem, EEPROM MAC reload after the chip reset,
  and MII auto-negotiation over the chip's MDIO with the auto-poller
  stopped around each access; every wait is a bounded port-0x80 loop, not
  `get_ticks_ms()`, because the probe also runs from an interrupts-off
  syscall), `3c900.c` 3Com EtherLink XL PCI 3C900/3C900-COMBO (`10b7:9000`/
  `9001`, the original 3C90x "Boomerang"; the Combo card's 15-pin D-sub is
  its legacy AUI port, not a joystick port): I/O BAR0 (64 bytes), global
  reset with `0x04` (EEPROM reload), EEPROM MAC from words 10-12 (words 0-2
  fallback, then a local MAC), forced 10BASE-T (`xcvrSelect` 0 + W4
  `Media_10TP`), one synchronous TX download descriptor polled via
  `DnListPtr` and a 16-entry RX upload ring polled via `UpPktStatus` in
  page-allocated lowmem, `TxFreeThresh` 6, TxStatus stack drained on
  `TxComplete` (underrun/jabber reset, overflow/16-collision re-enable),
  link beat from W4 `Media_LnkBeat`, interrupts masked, `c900_stop()`
  disables RX/TX and clears the list pointers before kexec, `ne2000.c`
  RTL8029AS (PCI, the Pentium 1 board's `10EC:8029`; also ISA/QEMU), `asix.c`
  AX88772 USB Ethernet (bulk over the USB
  core, so an EHCI/xHCI dongle is usable; the ID table also carries the
  D-Link DUB-E100 rev B1, `2001:3c05`/`07d1:3c05`, whose external ICPlus
  IP101 PHY gets the reference embedded-PHY-down reset sequence, and the
  MAC medium mode follows the negotiated duplex/speed.  The probe waits up
  to 2 s for autonegotiation and caches the link; `netinfo` re-reads the
  PHY and `netreset` re-inits, and `link_up()` never touches the PHY: an
  MDIO cycle from the boot context after the desktop is up wedged QEMU's
  xHCI and stopped the PIT) and `rndis.c` USB RNDIS tethering
  (Android phones and QEMU `usb-net`; device-level config scan, RNDIS
  INIT/QUERY/packet-filter, 44-byte packet header and an Ethernet netdev).
  `e100` is polled like the rest: BAR0 MMIO, an SCB command-block ring
  (one TBD per TxCB plus a zero-length spare entry, because the 82558+
  extended TCB path reads a second TBD to look for its EOL bit), a 32-entry
  RFD list in simplified memory mode (`RBD` = `0xFFFFFFFF`, so the frame
  lands right after the 16-byte header) whose last entry carries `EL` and a
  zero size, and the whole list is rebuilt/restarted whenever the RU runs
  out of descriptors (`SCB status & 0x08`) or the head reaches that marker.
  The MAC comes from the 93C46 EEPROM over the `CSR_EEPROM` bit-bang port
  (Linux's address-width discovery: a dummy `0` after the address shortens
  the frame to the chip's 6 or 8 address bits); the PHY is found by probing
  MDI addresses {1, 0, 2..31}, other addresses are isolated and
  autonegotiation is restarted.  Every wait is a port-0x80 delay, not
  `get_ticks_ms()`, because the probe can run from a syscall with
  interrupts off.  The 8086:1092 is an ICH-class part, so the Linux
  10 Mb/s half-duplex TX workaround (a CU NOP before the frame) is kept.
  Receive polls ignore a completed descriptor whose `ActualSize` is still
  zero and retry later instead of dropping the frame: QEMU writes the RFD
  status word before the length, and the guest can observe the halfway
  state.  `netdev [name]` is a kernel command that shows the active driver or
  switches it (`netdev rndis`, `netdev asix`, `netdev e1000e`, ...); it calls
  the selected driver's probe and leaves the current driver untouched on
  failure.  Every receive/send goes through `netdev_rx_frame()`/
  `netdev_tx_frame()`, which keep the 32-bit frame byte counters behind
  `SYS_NET_INFO.rx_bytes/tx_bytes` (the `process` monitor's network graph).
  The top-bar status cluster opens `ucmd_netmenu.c`, the quick-settings
  popover.  Its Network pill asks the WM to open or focus
  `ucmd_settings.c` at the Network page.  That page lists every present
  driver through `SYS_NET_DEVLIST` (111), selects one
  through `SYS_NET_SELECT` (112) and runs DHCP; the same page lists scanned
  WiFi networks, marks the ones in `/data/WIFI.CFG` as saved, joins them with
  the stored passphrase, and has a Saved view that forgets individual networks.
  The settings window is a normal titled canvas window with a left sidebar and
  a scrollable right pane.  The popover itself is only a launcher: a
  battery/AC and clock summary, a brightness slider (when a panel PWM exists),
  a 2-column `ngui_tile` grid for Network, Power, Date & Time, Appearance,
  Windows and About, and a right-aligned text-only Reboot / Shut down row.
  The Network tile's subtitle is the acquired IPv4 address.  Clicking a tile
  calls `SYS_WM_OPEN_SETTINGS`, closes the
  popover, and the WM opens or focuses the Settings window at that section.
  The Settings pages are the network devices/Wi-Fi/connection area (built with
  `ngui_section` and `ngui_list_row`), three power-mode rows plus brightness
  and AC/battery state, an inline date/time editor (fields, Set, Now, Sync
  NTP), an appearance page with desktop colours and an image file picker, the
  WM snapping/resistance toggles, a Mouse & Touchpad page (speed and
  acceleration sliders, Off/Two-finger scrolling and natural direction), and
  an About page.
  Hidden SSIDs are omitted, and
  BSSIDs that share an SSID/security collapse to the strongest entry (the
  active BSSID wins while connected).  `wifi.c` (the Intel
  7265D/3165 netdev, see the WiFi bullet) is
  last in the table; `struct netdev` has an optional `link_up()` hook
  (e1000e `STATUS.LU`, r8168 `PHYstatus`, e100 MDIO `BMSR`, ASIX probe-time
  `BMSR`, WiFi association state), the boot DHCP is skipped while it returns
  0, and a physically linked wired NIC keeps `wifi autoconnect` from
  overriding it.  `netmgr.c/h` — the automatic link policy, polled once a
  second from `system_housekeeping()`.  It prefers a present wired NIC whose
  link is up (the driver table order is the preference order; presence is
  cached in `netdev.c`'s `present_mask` when an `init()` succeeds, so the
  policy never re-probes absent hardware) and joins a saved WiFi network
  otherwise.  The preference is re-checked every second, and a cable *change*
  is what releases a manual selection (below) and restarts the WiFi backoff:
  a cable plugged in after boot switches to Ethernet, drops the WiFi
  association (`wifi_disconnect_link()`, firmware stays loaded) and runs DHCP
  again; an unplugged cable falls back to the saved networks.  Debounced two
  polls per edge; DHCP runs in a short-lived `netdhcp` kernel thread
  (`process_create_root()`, so a kernel command that triggered it exiting cannot
  kill it mid-run) and the supplicant
  in the normal `/ramfs/bin/wifi autoconnect` helper, so the kworker never
  blocks.  WiFi retries back off 15/30/60 s to 120 s while nothing is
  connected and only run when `/data/WIFI.CFG` exists; a lost DHCP is retried
  once 8 s later, then keeps the static address until the next edge.
  `netdev_select()` refuses while a TCP client or a raw owner exists, so a
  switch is retried every second instead of breaking a connection.
  `netmgr_note_manual()` (called from `SYS_NET_SELECT`, `netdev <name>` and a
  user `wifi connect` — `SYS_WIFI_AUTHORIZE` a3 = 0) suspends automation until
  the next Ethernet link edge; a user `wifi disconnect` (a3 = 1) sets
  `wifi_off` instead, which only stops automatic WiFi joins (a manual join,
  `netmgr auto on` or reboot clears it) while Ethernet stays preferred;
  `netmgr auto off` disables everything until reboot, and an automatic
  authorize (`wifi autoconnect`, a3 = 1) is refused while a cable is up, a
  manual choice holds or WiFi is off.  The `netmgr` kernel command prints the
  state.
  `net.c` — ARP + ICMP echo, IPv4/UDP
  send + parse helpers,
  shared ARP resolution (`net_arp_resolve`) and routing (`net_next_hop`), frame
  decode, `net_checksum()`/`net_checksum_tcp()`.  ARP entries expire after five
  minutes and their age slides on every hit, so a gateway or DNS entry is not
  lost during a long page load.  `dhcp.c` — minimal DHCP client
  (DISCOVER →
  OFFER → REQUEST → ACK; runs at boot when a NIC is present, 4 s budget, keeps
  the static address when no server answers; `dhcp` re-runs it; learns the DNS
  server from option 6). `netcmd.c` — the
  `netinfo`/`netrecv`/`netsend`/`netip`/`dhcp`/`pong`/`ping`/`netregs`
  commands.  `dns.c/h` — a minimal resolver (one recursive A query over UDP,
  name-compression aware, one query in flight plus a five-minute A-record
  cache for parallel stack callers; `netdns` shows/sets the server,
  `host <name>` resolves).  `ntp.c/h` — a minimal SNTP client (RFC 4330): one 48-byte
  request to UDP port 123, three one-second tries, origin-timestamp
  validation and the reply's transmit timestamp converted from the 1900
  epoch to UTC.  `SYS_NTP_SYNC` exposes it to the Settings Date & Time page; the
  default server is `pool.ntp.org`, the service takes the raw NIC receiver for
  the duration and is refused with `SYS_NTP_EBUSY` while another raw command
  or a TCP client is active.  `tcp.c/h` — a minimal TCP *client table*
  (connect/send/recv/close, one connection per process, in-order receive with
  a per-connection receive queue (64 KB from the frame allocator when it can
  find a contiguous run, 32/16 KB fallbacks) so data arriving during a send is
  never lost, one segment of retransmit; `net_pump()` dispatches frames to
  every client).
  `tcp_client_close()` sends FIN and frees the slot at once (all sends are
  synchronous, so nothing is unacknowledged); the peer's late FIN matches no
  client and is dropped.
  `curl` — the ring-3 command: `http://` or `https://` GET with DNS, ARP,
  a dumped status/headers/body, chunked decoding (redirects are followed,
  up to 5 hops); TLS 1.3 via `tls.c/h` + `tls_sha256.c`, `tls_chacha20.c`,
  `tls_x25519.c`, `tls_rng.c`:
  `TLS_CHACHA20_POLY1305_SHA256` + X25519, stream-oriented record
  layer, leaf SHA-256 fingerprint printed for a manual check.  The same
  ClientHello also offers TLS 1.2 (RFC 5246) for servers without 1.3
  (arstechnica.com's load balancer): ECDHE over X25519 or P-256
  (`tls_p256.c`, Montgomery 8x32-bit limbs, ECDH only) with
  ChaCha20-Poly1305 (`0xCCA8/0xCCA9`) or AES-128-GCM (`0xC02F/0xC02B`;
  `tls_gcm.c`, 4-bit GHASH tables on `wpa_crypto.c`'s AES), the extended
  master secret when echoed, an empty client Certificate on request and
  the P_SHA256 PRF (`tls12_prf()` in `tls_sha256.c`).  The ServerHello's
  supported_versions picks the state machine; the TLS 1.3 middlebox CCS is
  sent before the client Finished, not after the ClientHello (a 1.2 server
  rejects it there).  The 1.3 key share is X25519 only (no
  HelloRetryRequest), and the ServerKeyExchange signature is not checked.  Certificates
  are **not verified** (phase A: encryption without authentication; a
  MITM is undetected) and the DRBG (`tls_rng.c`: RDTSC jitter + ticks +
  MAC) is deliberately weak; on a VIA PadLock CPU the kernel enables the RNG
  MSR at boot and `tls_rng.c` uses the `xstore` instruction for the bytes,
  falling back to the software DRBG when it returns none.  The crypto files
  are pure freestanding C
  and have host vectors (`make test-crypto`, `tls_test.c`); the TLS code
  lives in the command pack, so `make net-cmds` updates it without a
  kernel reload.  Static IP default `192.168.178.240`, mask/gateway learned
  from DHCP (off-subnet traffic goes via the router).
- **WiFi (Intel 7265D/3165/8265, the HP Chromebook and Yoga)**: `iwl_trans.c/h` — PCIe
  transport after Linux iwlwifi (7000/8000 family): PCI scan for
  `8086:095a/095b/3165/3166/24fd`, D0, BAR0 mapped with `ioremap`,
  APM init, one legacy RX queue (256 x 4 KB RBDs), gen1 128-byte TFD queues
  with dword byte-count tables, firmware TLV parse and section DMA through
  the FH service channel (128 KB bounce, `LMPM_CHICK` for the extended
  range), polled `CSR_INT`.  Everything is page-allocated; the NIC is kept
  awake (MAC access request held) and INTx is disabled.  Host commands use
  the wide header (legacy ids go out as group 1, like Linux's `DEF_ID`).
  `iwl_mvm.c/h` — firmware commands for the 7265D-29 API: INIT image (BT
  config, NVM HW section -> MAC at word 0x15, TX antennas, PHY config,
  `CALIB_RES_NOTIF_PHY_DB` collection until `INIT_COMPLETE`), runtime image
  (PHY-DB replay, PHY config, BT config, DQA enable, aux station 1 on queue
  1, PHY context 0, CAM power, MCC `ZZ`, MAC context 0), LMAC scan
  (`SCAN_OFFLOAD_REQUEST`, wildcard active, 37 channels), connect (PHY
  context, binding + quota, `SCD_QUEUE_CFG` queue 4, AP station 0, time
  event), `ADD_STA_KEY` v1, `TX_CMD` v6 (fixed legacy rates: 1M CCK / 6M
  mgmt, 12M OFDM data), legacy `RX_PHY`/`RX_MPDU` parsing.  `wifi.c/h` —
  802.11 station: beacon/probe parsing (SSID, DS channel, TIM DTIM, RSN with
  PSK + CCMP pairwise/group), open-system auth and a non-QoS association
  request (no WMM/HT IEs), Ethernet <-> 802.11 data + LLC/SNAP + host-built
  CCMP header/PN, an EAPOL queue (ethertype 0x888e never reaches
  `net_pump()`), the `wifi` netdev and `SYS_WIFI` (110, multiplexed op).
  RX CCMP is decrypted in software (`ccmp.c`, AES-CCM, RFC 3610 vector in
  the host test) when the firmware reports `SEC_ENC_ERR`, because this
  7265D-29 firmware does not use correctly installed `ADD_STA_KEY` keys for
  RX even though TX (which embeds the TK in `TX_CMD`) works; there is no
  software replay window yet.
  The 8265 (Yoga 720, `8086:24fd`) uses `iwlwifi-8265-36.ucode` (API 36)
  through the same MVM command layer, but the 8000 transport path: the TLV
  section list is split into CPU1/CPU2 lists by separator entries, every
  loaded section is acknowledged in `FH_UCODE_LOAD_STATUS`, and the CPU
  reset is released through `RELEASE_CPU_RESET`/`WFPM_GP2` (Linux
  `iwl_pcie_load_given_ucode_8000()`); the APMG clock block is skipped
  (`apmg_not_supported`).  Its MAC address comes from the extended-NVM
  `MAC_OVERRIDE` section (11, offset 2), with the WFMP `0xA03080/0xA03084`
  registers as the fallback; the 7000 HW-section 0/word 0x15 path is
  unchanged.  Before the rings the transport writes the 8000 NIC config
  (`iwl_mvm_nic_config()`: MAC step from `CSR_HW_REV` bits 0-1, radio
  type/step/dash from the PHY SKU, `RADIO_SI` clear).  The runtime image
  pages part of the UMAC code from host DRAM: `send_paging()` copies the
  CSS block and the 39-page paging image that follow the `0xaaaabbbb`
  separator (`iwl_fw_paging()`) into a page plus 32 KB-aligned blocks and
  sends `FW_PAGING_BLOCK_CMD` (0x4f) right after the runtime ALIVE (Linux
  does this only for the regular image).  The firmware's API/capability
  flags select the 8265 command variants: `ADD_STA` v10 (48 bytes,
  `station_type`, api 30), `TIME_QUOTA_CMD` v2 (16-byte entries, api 38)
  and the UMAC scan (capa 2): `SCAN_CFG_CMD` (0x0c, `iwl_scan_config_v1`)
  once in the runtime bring-up and `SCAN_REQ_UMAC` (0x0d) v7 (adaptive
  dwell) per scan, completed by `SCAN_COMPLETE_UMAC` (0x0f); the channel
  configs are sized by `N_SCAN_CHANNELS` (TLV 31: 52 here, 40 on the
  7265D, which keeps the LMAC scan).  A command that ends in a firmware
  assert dumps the LMAC (24 dwords, `[23]` = last host command) and UMAC
  error tables once.  On the Yoga the firmware boots and scans; the
  connect path is not yet hardware-validated.
  The firmware is loaded on first use (`wifi` or the boot autoconnect
  helper), not during kernel init.
  `netdev_shutdown()` always calls `wifi_shutdown()` before a kexec (the RX
  ring would keep writing into reused pages).  The ring-3 side is
  `ucmd_wifi.c` (`wifi`, `wifi up|scan|connect <ssid> [pass]|disconnect`,
  `wifi connectfile <path>` for the Settings Network page's staged
  SSID/pass/BSSID record, `wifi saved` to list the saved networks, `wifi
  autoconnect` for the boot helper and `wifi forget [ssid]`),
  `wpa.c/h` (4-way + group handshake, key descriptor v2) and
  `wpa_crypto.c/h` (SHA-1, HMAC, PBKDF2, PRF, AES-128, RFC 3394 unwrap; host
  test `make test-wpa`).  After the handshake `wifi connect` installs the
  TK/GTK, calls `SYS_WIFI_AUTHORIZE` (data port open + `netdev_select
  ("wifi")`), runs DHCP and leaves `wifi __keep` running for group rekeys.
  A successful menu/CLI connect stores the SSID and passphrase through
  `wifi_store.c/h` in `/data/WIFI.CFG` (8.3, plaintext), a
  most-recently-used list of up to `WIFI_CFG_MAX` (16) fixed records behind
  a list header; the old one-record file is still read.  Re-connecting a
  known SSID replaces its record and moves it to the front, and a full list
  drops the least recently used network.  Each record leaves the BSSID zero
  so a mesh/repeater AP with the same SSID still works.  After the storage
  scan, the deferred USB mount pass and the boot DHCP attempt, `netmgr_start()`
  runs the first `/ramfs/bin/wifi autoconnect` attempt when /data holds a
  saved network and no wired link is up, and keeps retrying with backoff while
  nothing is connected (see the network bullet).  Autoconnect leaves a
  wired link that is physically up alone, and an already-linked WiFi card
  too.  Otherwise it scans once and joins the strongest network present whose
  SSID is in the saved list, moves on to the other saved networks found if
  one fails, and rescans after three seconds for a second pass.  An automatic
  join that the link policy refuses (a cable appeared, or a manual choice is
  in effect) is dropped again instead of staying associated unpolled.  `/data` is
  the persistent FAT volume from the installer.  `wifi forget` without an
  SSID removes the whole list, `wifi forget <ssid>` one record; the network
  menu marks saved SSIDs and its Saved view forgets them individually.  A FAT
  read may write a final partial sector past the requested length, so the
  credential reader keeps 512 bytes of slack on the stack.
  The helper's PTK and EAPOL replay counter are kept in the kernel
  (`SYS_WIFI_SET_PTK`/`SYS_WIFI_GET_PTK`) and fetched by connection ID, so
  the 64-byte `SYS_SPAWN` argument limit cannot truncate the rekey state.
  There is no QEMU model: test on the Chromebook over `make net-dev` with
  the RNDIS phone/ASIX dongle as the management link and `make netmon` for
  the `iwl:`/`wifi:` trail.
- **WiFi (Intel 6200/6300, the ThinkPad X201)**: the same transport and
  `wifi.c` drive the 6000 family through `iwl_dvm.c/h` (Linux iwldvm,
  `iwlwifi-6000-4.ucode`, API 4).  `wifi_fw.c/h` (formerly `iwl_fw.c`)
  dispatches every firmware call to `iwl_mvm.c`, `iwl_dvm.c` or the
  Realtek USB driver `rtl8821au.c`; the backend is picked when the radio
  comes up (a plugged-in RTL8821AU wins, otherwise the PCI family,
  `iwl_is_dvm()`) and stays fixed until `wififw_down()`.
  `iwl_trans.c` keeps per-family parameters in `struct iwl_family`
  (`fam_7000`/`fam_6000`): the 6000 family has 20 scheduler queues, the
  command queue on 4 (FIFO 7), 4-byte command headers, a byte-count table in
  bytes, the SCD chain-extension workaround, no shadow registers and the
  pre-TLV v2 `.ucode` (inst/data sections loaded at `0x0`/`0x800000`).  The
  DVM AC queues 0..3 (VO/VI/BE/BK, FIFOs 3/2/1/0) are programmed by the
  transport (`iwl_txq_enable_fifo()`), not by a firmware command.  PCI IDs:
  `8086:4239`/`422c` = 6200 (`6000i`, antennas B+C, 2x2 IPA radio SKU bit in
  `CSR_GP_DRIVER_REG`), `4238`/`422b` = 6300 (`6000`, antennas from the
  EEPROM).  `iwl_dvm.c`: the host reads the 2 KB OTP through
  `CSR_EEPROM_REG` (MAC at word 0x15, radio config at 0x48, crystal
  calibration at 0x128 behind the calibration link 0x67), `nic_config()`
  runs from the transport between APM init and ring setup; INIT image
  (ALIVE, AC queues, WiMAX coex off, crystal calibration,
  `CALIBRATION_CFG_CMD`, `CALIBRATION_RES_NOTIFICATION`s stored by op code
  until `CALIBRATION_COMPLETE`), runtime image (stored results replayed as
  `REPLY_PHY_CALIBRATION_CMD`, DC calibration, TX antennas, RXON, TX power,
  CAM `POWER_TABLE_CMD`).  A full RXON commit clears the association first,
  which wipes the firmware station table, so the broadcast station 15 and
  the AP station 0 are re-added with fixed-rate `LINK_QUALITY` tables after
  every unassociated RXON, and every retune is followed by
  `REPLY_TX_POWER_DBM_CMD` (15 dBm).  Association is `REPLY_RXON_TIMING`,
  `REPLY_QOS_PARAM`, then RXON with `RXON_FILTER_ASSOC`.  Scans are one
  `REPLY_SCAN_CMD` per band (2.4 GHz, then 5 GHz, kicked from the poll path
  because a synchronous command must not run inside the RX handler) over
  the channels the EEPROM regulatory tables mark valid (bands at 0x08,
  0x42, 0x5c, 0x74 behind link 0x66); probes only where a channel is ACTIVE
  and not RADAR.  On the X201's 6300 the earlier fixed 5 GHz list made the
  firmware SYSASSERT.  Any firmware assert (`CSR_INT` SW_ERR) now drops
  `wifi.c` to DOWN (`iwl_fatal()`), so the next scan/connect reloads the
  firmware instead of timing out forever.  Keys are `REPLY_ADD_STA` in
  modify mode on the AP station.  RX is the same `RX_PHY` + `RX_MPDU` pair
  as the 7265D (RSSI from the AGC/in-band fields, `IWLAGN_RSSI_OFFSET` 44),
  so the software CCMP fallback covers both.
- **Hot-reload (kexec)**: `kexec.c/h`, `kexec_tramp.S`, `entry.S`, and the
  host-side `kexec_send.c` — reload the kernel over serial without rebooting
  (C-light: reuses the current framebuffer, re-runs `kernel_main`).
  The transfer entry is `kernel_entry` (`entry.S`), which re-points ESP before
  any stack use: the jumping kernel's trampoline stack address comes from the
  *old* build's memory map, so a reload between different maps (e.g. after the
  kernel region grew) would otherwise land the stack inside the new image.
  `netkexec.c/h` + host-side `netkexec_send.c` do the same over UDP
  (`make net-dev BOARD_IP=…`): the WM loop auto-detects the header, the board
  acks every datagram with the next expected offset, verifies the checksum and
  jumps. While idle the same loop answers ARP/ICMP for our IP, so the board is
  reachable (and MAC-resolvable) without running any command.  The receive
  loop keeps answering ARP/ICMP for the receiving NIC as well, because a
  multi-megabyte upload outlives the host's neighbour entry: unanswered
  probes make the host drop datagrams while `sendto()` still succeeds.  The
  receive loop polls for 3 ms after each datagram before it sleeps (a sleep
  drops the CPU to the 100 Hz idle period, so a 1 ms sleep cost 5-10 ms per
  packet and capped the transfer at ~150-250 KB/s) and yields the BKL every
  64 datagrams so the WM and the terminals keep drawing; it answers stray
  frames with a yield, not a sleep, so a broadcast storm cannot hold the BKL
  either.  The host retransmits on a 100 ms ack timeout (a duplicate is acked
  from the current offset and never written), so a loss costs 100 ms instead
  of the old 500, and the tool prints the measured rate and retransmit count.
  Terminal statuses (`ACK_DONE`, `ACK_BADSUM`, `ACK_INSTALLED`,
  `ACK_INSTALL_FAIL`) are sent three times, so one lost final ack cannot make
  the host report a failure (or wait ten minutes) for a transfer that
  succeeded.  A whole transfer is capped at 300 s; a dead host is still
  detected by the board's 10 s per-datagram retry and the host's 10 s
  no-progress guard, and an `ACK_BADSUM` is reported as a failure instead of
  as completion.  A persistent install
  sends nothing while it writes and verifies the disk (minutes on an old
  PATA drive), so after the payload the host keeps waiting for
  `ACK_INSTALLED` for up to ten minutes and prints a `still writing` line
  every 10 s instead of reporting a failure while the board is still busy.
  `kexec_jump()` calls `smp_stop_aps()` first: every AP gets an INIT and is
  parked in the wait-for-SIPI state before the trampoline overwrites the kernel
  they were executing.  It runs with interrupts off, resets `sched_lock` (an AP
  may have been inside a scheduler critical section when INIT arrived) and then
  jumps; the new kernel starts the APs again from scratch.
- **WiFi (Realtek RTL8821AU/8811AU USB, e.g. TP-Link Archer T2U Nano
  `2357:011f`)**: `rtl8821au.c/h` ports the Linux rtw88 8821A/USB bring-up
  (`rtw88xxa_power_on()`, `__rtw_download_firmware_legacy()`,
  `rtw_parse_tbl_phy_cond()`, `rtw88xxa_set_channel()`) behind the same
  entry points as `iwl_mvm.c`, so `wifi.c`, `wifi`, the Settings network page
  and autoconnect work unchanged.  The USB device probe (registered before
  RNDIS; `USB_MAX_DEVICE_PROBES` is 6) matches the Linux `rtw88_8821au` ID
  list, takes the bulk-IN and up to four bulk-OUT endpoints and sets the
  configuration; nothing is powered on until the first `wifi` command.
  Registers are vendor control requests (`bRequest 5`, `wValue` = address);
  the 8051 firmware goes to `0x1000` in 196-byte requests per 4 KB page.
  Bring-up: card-enable power sequence, 512-byte eFuse (MAC at logical
  0x107, crystal cap, BB swing, RFE external LNA/PA flags, TX power base
  indices), power off, then the full power-on: LLT (256 pages, boundary
  248), firmware + `FW_READY` 0xC6, MAC table, page reservation, EDCA/
  beacon/USB burst setup, BB/AGC/RF-A tables, 2.4 GHz band switch, RCR,
  MAC address.  The register tables and power sequences (~11 KB) are read
  from `/ramfs/firmware/rtl8821a.tbl` (layout `rtl8821a_tbl.h`, built by
  `mkrtwtbl.c`), so the kernel only carries the code (~12 KB).  Every TX
  queue maps to one DMA queue/bulk-OUT endpoint (LOW with 3-4 OUT
  endpoints, NORMAL with 2), because the xHCI driver keeps one bulk-OUT
  ring and reconfigures it on every endpoint switch; a TX transfer that
  would be a multiple of 512 bytes gets the 8-byte `PKT_OFFSET` shift
  instead of a zero-length packet.  RX aggregation is off; one 8 KB-aligned
  8 KB buffer, up to 64 transfers drained per poll, RSSI from the PHY
  status.  The chip's crypto engine is unused: `wifi.c` decrypts CCMP RX in
  software (status 0) and the driver encrypts CCMP TX with
  `ccmp_tx_encrypt()`.  Fixed rates (1/6 Mb/s management, 12 Mb/s data,
  fallback off, hardware sequence numbers).  The scan is a software channel
  hop driven by `rtl8821au_poll()` (2.4 GHz 1-13 and 36-48 active with a
  wildcard probe, 70 ms; DFS/UNII-3 passive, 120 ms).  `SYS_WIFI` runs with
  interrupts off (`syscall_stub.S`), so `get_ticks_ms()` is frozen inside a
  call: every bring-up delay is a busy wait; only the dwell uses the tick.
  USB errors, a disconnected port or a re-enumeration set `fatal`, and
  `wifi.c` reloads on the next use.  Tested by QEMU `usb-host` passthrough
  on xHCI (C-cut chip, firmware 42.4): 2.4 + 5 GHz scan, WPA2-PSK connect
  and DHCP through the Settings Network page.
- **Mouse cursors**: the set is GNOME's Adwaita theme (adwaita-cursors 51,
  LGPL-3 or CC-BY-SA-3.0).  `assets/cursors/adwaita/` holds its Xcursor
  files trimmed to the 24 px images (`tools/xcursor_trim.py`; the X11 alias
  symlinks and `X_cursor` are not copied); `tools/mkcursors.c` converts them
  into one `NBCUR1` bundle (`include/cursor_abi.h`: header, per-shape
  w/h/hotspot/frames/delay/offset, premultiplied ARGB8888 frames), packed as
  `cursors/adwaita24.cur` in the **full pack only** (~146 KB, ~18 KB gzip;
  the floppy lite pack had ~2 KB of room left, so a floppy boot keeps the
  built-in 16x16 arrow of `cursor_shape.h`).  `CURSOR_LIST` (an X-macro in
  `cursor_abi.h`) is the shape id order, the bundle order and the CSS name
  table: 35 CSS cursor names (`move` maps to Adwaita's `all-resize`, since
  its `move` is a symlink to the arrow).  `wait`/`progress` keep every
  fourth of Adwaita's 60 x 16 ms frames (15 x 64 ms).  `cursor.c/h` copies
  the bundle out of the ramfs into its own pages after `ramfs_init()` and in
  `ramfs_replace()` (which frees the old pack), calls `mouse_cursor_reload()`
  and only then frees the previous copy.  `wm.c` resolves the shape in every
  `SYS_WM_POLL`: the WM override (`SYS_WM_SET_CURSOR`), else the cursor of
  the window holding the pointer capture, else the content cursor
  (`SYS_WIN_SET_CURSOR`, `struct window.cursor`) of the window under the
  pointer (not on a normal window's resize band), else
  `CURSOR_DEFAULT`; a WM restart clears the override.  The ring-3 WM
  overrides with resize arrows on the resize band and while
  resizing, the move cross during a title-bar drag
  (once it moved), and a hand over the start button, the start menu, the
  status cluster, the dock and a window's close icon.  ngui
  resets `ui->cursor` to the arrow for every redrawn frame (begin returned
  1), `ngui_text_input` asks for the I-beam (not-allowed when disabled),
  apps use `ngui_cursor_rect()`/`ngui_set_cursor()`, and `ngui_end_ex()`
  sends it when it changed.  The terminal sets the I-beam once; the browser
  parses the inherited CSS `cursor` (the keyword after the last comma;
  `br_style.cursor` is shape + 1, 0 = auto) and for `auto` uses a hand over
  links, the I-beam over text fields and `progress` while loading; the
  gallery's Cursors section shows every shape; `browser-linux` maps the
  shapes to SDL system cursors.
- **UI icons**: ngui's icons are GNOME Adwaita symbolic icons
  (adwaita-icon-theme 51, LGPL-3 or CC-BY-SA-3.0).  `assets/icons/adwaita/`
  holds the unchanged `*-symbolic.svg` files; `ICON_LIST` (an X-macro in
  `include/icon_abi.h`: enum suffix, short name, theme file) is the icon id
  order and the bundle order, so append only, and it generates
  `enum ngui_icon` (`NGUI_ICON_FOLDER` .. `NGUI_ICON_VIEW_LIST`,
  `NGUI_ICON_COUNT`) and `ngui_icon_name()`.  The same list generates
  `enum uwm_icon` in `uwm_lib.h`, so the ring-3 WM (which does not link
  ngui) uses the same ids for the bar's network and battery icons.
  `tools/mkicons.c` rasterizes
  each SVG with the browser's `svg_raster.c` into a 16x16 8-bit coverage
  mask and writes one `NBICO1` bundle (16-byte header + masks, 35 icons,
  ~9 KB, ~1.8 KB gzip) packed as `icons/adwaita16.icn` in **both** packs.
  Its XML reader handles only what symbolic icons use (`<svg viewBox>`,
  `<g>`, `<path>`, `<rect>`, `<circle>`, `<ellipse>`,
  fill/fill-rule/opacity) and
  fails the build on transforms, strokes, `style` or unknown elements.
  `ngui_icon()` reads the bundle once per process into a BSS buffer (not
  the libc heap, so the browser's `heap_reset()` cannot free it; the read is
  capped at the ids this build knows, so a newer bundle with appended icons
  still works) and blends the mask tinted with the caller's colour, centred
  in the rectangle and clipped.  `usurf_icon()` in `uwm_lib.c` does the same
  over the WM's bpp-aware shadow (returning 0 when the bundle is absent);
  the bar's battery clears the striped `battery` mask's interior to a dim
  shade of the state colour and draws its level fill over the lower part.
  There is no line-drawn fallback: without
  the bundle an icon is left blank (the old procedural drawings cost ~2 KB
  of code per app and the floppy has a few hundred bytes to spare).
  `browser-linux` symlinks the repository's `icons/` into its `/ramfs` like
  `fonts/`.
- **App icons**: the start menu and the dock use full-colour GNOME app
  icons rather than symbolic masks.  `assets/icons/apps/` holds the upstream
  SVGs unchanged (Console, Nautilus, Epiphany, Fractal, Text Editor, Adwaita
  Demo, Clocks, Palette, Mines, Aisleriot, Disk Utility, System Monitor,
  Tweaks, Settings and Calendar, plus the theme's generic Folder and
  text-x-generic artwork used by the Files icon view, plus `nebos.svg`, the
  in-tree start-button mark taken from the documentation site's header
  (`docs/style.css`, `.brand-mark`)), the per-file upstream
  commit and licence
  in its README, and a committed 96x96 PNG render of each; the PNGs are the
  build input and `assets/icons/apps/render_appicons.sh` (rsvg-convert) is
  the maintainer-only regeneration step.  This avoids both the in-tree
  SVG rasterizer's gradient/transform limits and a build-time rsvg
  dependency.  `include/app_icon_abi.h` defines the append-only
  `APP_ICON_LIST` and the `NBAPP1` bundle: 16-byte header plus one
  premultiplied RGB565+alpha image (3 bytes/pixel) per icon.
  `tools/mkappicons.c` decodes the PNGs with the in-tree image library and
  writes `icons/apps96.icn` (~486 KB raw, ~30 KB gzip), packed in **both**
  packs.  `uwm_lib.c` loads it once into BSS and `usurf_app_icon()` scales
  it (box filter for the 48 px dock, 18 px menu and 20 px start-button
  icons, bilinear for the
  magnified sizes) with correct premultiplied source-over for 16/24/32 bpp;
  the source spans and the bilinear step are precomputed per size, because
  the old code divided by the variable size twice per destination pixel (a
  hardware DIV in this -Os build, which made a dock redraw spend more time in
  divisions than sampling).  `ngui_app_icon()` does the same for the Files
  icon grid (a 2x2 box filter for 44 px cells and bilinear for the
  empty-folder placeholder), loading the same bundle into its own BSS
  buffer.
  The WM still has no image decoder.  Without the bundle the start menu and
  dock fall back to the coloured letter tiles.
- **Mouse**: `mouse.c/h` — cursor move/draw shared by the PS/2 path
  (IntelliMouse including the 4th-byte wheel, Cirrus/Radeon/Intel hardware
  cursor) and the USB backend.  `cur_x/cur_y` are the hotspot; the image is
  drawn with its top-left at hotspot minus the image hotspot, so it can be
  partly off the top/left edge.  The software cursor saves up to 32x32
  pixels (`CURSOR_MAX_DIM`) and blends the premultiplied ARGB over them
  (decoding RGB565 or BGR from the saved background); a shape change
  presents the union of the old and new rectangles at once.  Intel
  Ironlake and Radeon copy the image into their 64x64 ARGB planes (Intel's
  CURPOS takes sign-magnitude negatives; the Intel cursor gamma enable
  follows the matching primary plane's `DSPxCNTR` gamma enable, because the
  display palette sits after the plane blender and forcing cursor gamma on
  in a VBE mode whose primary bypasses it sends only the cursor through the
  palette and gives its antialiased edges a bright halo; Radeon clamps the
  position at 0 and skips the hidden part with `HORZ_VERT_OFF` and a
  `CUR_OFFSET` shifted by 256 bytes per row, like Linux's legacy path);
  Cirrus thresholds alpha
  at 50% into its AND/XOR planes (white/black by luminance) and clamps the
  position at 0.  An image upload never runs from IRQ12, which only moves.
  Animated shapes advance from `mouse_poll_update()`.  Scroll from every
  backend accumulates in `mouse_scroll_y` and `mouse_scroll_take()` hands it
  to the WM in pixels; one wheel notch is 48 px.  The IntelliMouse 4th byte
  and the USB HID Wheel usage have opposite raw signs; both map wheel-up to
  earlier content.  The software cursor's 32x32 background save is one
  frame-allocated page (hardware cursor backends never allocate it), so it
  does not move the kernel's BSS wall.  The PS/2 controller init does not
  trust the firmware's or a previous kernel's state: `mouse_init()` disables
  both ports, reads and verifies a known-good configuration (keyboard and AUX
  interrupts on, both clocks enabled, translation on — the 0x20 read can
  return a stale scancode or mouse packet, and writing that back could
  disable a clock or translation and leave one or both devices dead),
  re-enables the ports, resets the keyboard and the mouse with bounded
  ACK/self-test waits (the reset is retried, and the probe retries once), then
  probes.  The `ps2:` COM1 lines name the configuration and every reset/probe
  step for a serial-less board.  The kworker also drains AUX bytes *while
  IRQ12 is enabled*: if the interrupt is not delivered the controller's single
  output buffer would otherwise hold the mouse byte and block the keyboard
  behind it.  IRQ1 leaves the port to the init while `mouse_probe_active` is
  set, and is a no-op then.
  `pointer [speed N|accel N|scroll off|two|natural]` prints and
  changes the same settings for bring-up (`mouseinfo` shows them too).
  Pointer settings (speed, acceleration, scroll) live in `struct wm_prefs`
  and are edited by the Settings app; `mouse_poll_update()` refreshes the
  kernel copy once per pass.  `ptr_curve()` scales every relative delta in
  fixed point (16 = 1:1) and adds a quadratic term (`ptr_accel` 0..10), so
  small corrections stay precise while fast flicks cross the screen; it is
  applied to PS/2, USB HID and I2C touchpad motion.  Scrolling is the
  two-finger gesture of the I2C touchpads, driven through
  `touchpad_set_scroll()`; a relative PS/2 device reports no contact or
  position, so nothing can be synthesised from its motion (the edge-scroll
  experiment was removed).  The PCG-7H1M's pad is a plain relative PS/2
  device (the Synaptics identify knock returns no 0x47; it answers like an ALPS
  GlidePoint), so two-finger detection is impossible there.
  `usbhid.c/h` — USB HID devices: find
  + configure a mouse and/or keyboard, put a Logitech Unifying receiver
  into HID++/DJ mode, arm their interrupt endpoints, decode mouse reports
  and inject keyboard scancodes, watch for plug/unplug.
  `hid_report.c/h` parses a mouse's report descriptor: a report with X/Y and
  a wheel (Generic Desktop usage 0x38) runs in report protocol — boot
  protocol has no wheel field — with the descriptor's report ID, button bit
  offsets and X/Y/wheel field offsets/sizes; a wheel-less mouse, a descriptor
  it cannot use, or a refused protocol switch keeps the fixed 3-byte boot
  decode, and such a mouse whose descriptor advertised a wheel also reads
  byte 3 of the boot report as the wheel.  `hid_dj_mouse_decode()` decodes
  the Logitech DJ mouse report (report type 2, 16 buttons, 12-bit X/Y,
  wheel).
- **I2C touchpad**: `i2c.c/h` — polled Synopsys DesignWare APB I2C master
  for the LPSS blocks (fast mode, component-type probe, explicit LPSS
  reset-release so the FIFO drains); `touchpad.c/h` — Elan HID-over-I2C
  touchpad on Braswell LPSS I2C6 at `0xD1327000`, slave `0x15`, and the
  Synaptics 06CB:7F8F Windows-Precision touchpad on Sunrise Point-LP LPSS
  I2C0 at PCI 00:15.0, slave `0x2c`.
  `touchpad_init()` runs from `mouse_init()` at boot.  On Airmont `0x64C` it
  scans the two fixed LPSS windows (elsewhere the scan would reset-cycle 32
  MMIO windows that belong to nobody or to another device) and probes the
  Elan: reset, consume the 2-byte acknowledgement, read the HID descriptor,
  select absolute mode (`0x0300 = 1`), wake (`0x0800`) and query the native
  max-X/Y (`0x0106`/`0x0107`).  On Skylake/Kaby Lake it finds the PCI
  00:15.0/1/2 LPSS functions, enables their memory decode and puts them in
  D0 first (the firmware leaves the command register at 0: Linux logs
  `intel-lpss 0000:00:15.0: enabling device (0000 -> 0002)`), clears the
  LPSS `PMECTRLSTATUS` at PCI config `0x84` (the DSDT `LPD0(SB10)` target;
  the PMC `PWRMBASE + 0x84` address is a different register and leaves the
  I2C FSM power-gated), asserts/releases the LPSS reset at private
  `0x204` (the I2C clock is a fixed 120 MHz with no divider, as in Linux's
  `intel-lpss`, so private `0x200` is not written), maps the BAR and
  probes the Synaptics at `0x2c`.  The touchpad only ACKs once the EC was
  told an ACPI OS is running: the DSDT's `EC0._REG` writes `OSTY` (OS type)
  and `ECRD` (EC driver ready) into the EC memory window, and before that
  the EC keeps the touchpad (it NAKed its address under NebOS while the
  same controller setup works in Linux).  `ideapad_init()` does that write
  at boot (see the board-sensors bullet) and the I2C0 probe retries the
  address for up to a second.  The HID descriptor vendor/product
  `0x06CB/0x7F8F` filters out the Wacom touchscreen on I2C1.  The BIOS
  already leaves GPP_C16/C17 in native function 1 (Linux's `pins` shows
  `mode 1 0x84000702 0x58`), so the kernel does not rewrite the pads.  The
  Synaptics probe follows Linux i2c-hid: address ACK, read the HID
  descriptor from register `0x0020` (`TPD1._DSM`; the Elan's is `0x0001`),
  then power-on (`0x0800`), reset (`0x0100`) and the zero-length
  reset-complete input report, and finally selects touchpad mode like
  hid-multitouch (`SET_REPORT` feature 4 Input Mode = 3, feature 6 surface
  and button switches on): a Windows Precision Touchpad sends plain mouse
  report 2 until then.  `i2c.c` changes `IC_TAR` only with the controller
  disabled, as the DesignWare databook requires.  The report line is
  a GPIO with no driver, so `touchpad_poll()` reads the input register every
  25 ms (back-to-back reads stall the device).  The Elan `0x5D` vendor report
  carries a finger bitmask and five packed bytes per active finger; the
  Synaptics Windows-Precision report 3 carries five 5-byte finger records
  (bit 0 confidence, bit 1 tip, contact id, 16-bit X/Y; a contact counts
  while its tip bit is set), then scan time, contact count
  and the clickpad bit.  Both decoders feed the device-independent
  `touchpad_gesture.c/h` engine.  The engine owns
  pointer scaling, taps, the physical-button latch and two-finger
  scrolling, so another touchpad backend only has to decode its own
  reports into up to two contacts.  A short stationary tap synthesizes a
  button press: two fingers -> right click, one finger in the bottom-right
  zone (`x >= 75%`, `y <= 25%`) -> right click, one finger elsewhere ->
  left click.  The Elan raw Y grows upwards; the Synaptics frame is inverted
  by default to match, and `touchpad invert on|off` selects the direction
  for either backend.  A physical clickpad press is also latched at its
  leading edge: in the bottom-right zone it becomes the right button,
  elsewhere the left button, and the latch holds for the whole press.  Two
  fingers that move their centroid by more than ~30 device units scroll; the
  pointer freezes while two or more fingers are down and re-anchors when one
  remains.  Natural scrolling (two fingers up = later content) is the
  default.  `touchpad` prints the probe/status and takes
  `rightclick off|tap|corner|both`, `tapclick on|off`,
  `scroll on|off|natural|traditional` and `invert on|off`; `touchpad probe`
  reruns a failed boot probe and prints the LPSS PCI id/BAR/command, the
  DesignWare component type, the private 0x200 and 0x204 reset registers, and
  the PMECTRLSTATUS before/after clear on failure.
  `mouseinfo` lists the Elan/Synaptics VID/PID.
- **Gameport / joystick**: `gameport.c/h` and the `joystick` kernel command
  bring up the CT4170's ISA PnP gameport.  The card exposes it as PnP logical
  device 1 at port `0x201` (not the usually documented LD 3); the gameport
  init scans the card's logical devices for a port in `0x200..0x207` and uses
  `0x201` as the 558 read/trigger register.  `sb16.c` exports
  `sb16_pnp_logdev(logdev, activate, ...)` and stores the CSN found by the
  audio probe; `gameport_init()` logs the port at boot.  `joystick_read()`
  triggers the four one-shots by writing `0xFF` to `0x201`, counts port reads
  until each axis bit drops, and calibrates loops/ms against the PIT clock
  (2 ms edge-to-edge) so the 3 ms timeout and displayed microseconds are
  speed independent; the read runs with interrupts off for the pulse
  measurement.  Buttons are the active-low upper nibble (stored active high).
  `joystick [probe|read [n]]` prints `X` (axis 0), `Y` (axis 1),
  `throttle` (axis 3; axis 2 is unused on this stick), the button mask and
  trigger/thumb bits; the SideWinder Standard's Linux analog map is `0x003b`
  (axes 0,1,3 + buttons on port bits 4,5), and its readings confirm that
  map (axis 2 never pulses).  On the unpopulated gameport all axes print `-`
  and buttons `0x0`.  The Microsoft SideWinder Standard (part 96679,
  3-axis/2-button analog) is the intended stick.  `SYS_JOYSTICK` (146)
  returns `struct sys_joystick` (present, axes mask, X/Y/throttle
  microseconds and active-high buttons) to ring 3 without blocking; the
  `starship` game uses all of it.  Gameport calibration now runs once in
  `gameport_init()` (boot, interrupts enabled); `joystick_read()` uses the
  saved `loops_per_ms` so a syscall (which enters with IF=0) cannot spin on
  the PIT clock.  There is no generic input event or browser Gamepad API;
  polling is on demand.
- **USB**: `usb.c/h` — controller-agnostic core: device enumeration,
  descriptor parsing, hub recursion, bus scans, per-controller addresses, the
  hotplug watcher and the interrupt-IN consumers (mouse + keyboard).  It keeps
  a global controller table, so EHCI (high-speed) and its UHCI/OHCI
  companions (low/full-speed) are driven together; EHCI is scanned first so
  its port resets hand non-high-speed devices back to the companions.
  `usb_hcd.h` is the host-controller ops vtable; `uhci.c` (I/O-port UHCI,
  up to 4 instances, page-allocated frame list per instance), `ohci.c`
  (MMIO OHCI, up to 4 instances, HCCA + ED/TD lists, polling), `ehci.c`
  (MMIO EHCI, QH/qTD asynchronous schedule, up to 4 instances) and `xhci.c`
  (MMIO xHCI, USB2 and USB3 root ports; halt/HCH reset sequence and BIOS/OS
  handoff) implement it.
  `lsusb.c` — the `lsusb` command (lists every controller and its tree).
  A scan (`usb_scan`/`usb_hotplug_poll`) and every `usbmsc` command claim
  the controllers for the calling process (`usb_bus_claim()`/
  `usb_bus_release()`, nesting); the control/bulk wrappers also claim each
  individual transfer, so a NIC frame cannot reconfigure the shared host
  endpoint in the middle of a mass-storage command.  `usbmsc_read/write/flush`
  use `usb_bus_claim_wait(500)` to let a short foreign transfer (a NIC frame)
  finish; a scan that holds the bus longer makes the command fail with
  `USB bus busy`.  Every HCD delay, and the ASIX/RNDIS/
  usbmsc probe delays, go through `usb_delay_ms()`, and every HCD
  completion/port-reset poll loop calls `usb_poll_relax(t0)` outside its
  spinlock.  When the claim belongs to a sleepable scan — `lsusb`, the
  kworker's HID rescan/hotplug enumeration, or the `storage` rescan's
  `vfs_mount_all()` reading a USB disk — the delay sleeps and the poll
  yields once a wait passes 2 ms, both dropping the BKL; elsewhere
  (pid 0 at boot, preemption off, interrupts-off syscalls, normal file I/O,
  the installer) they busy-wait as before.  The poll yields rather than
  sleeping 1 ms because a sleep on an idle CPU wakes on the 100 Hz idle
  tick, which made each slow transfer cost ~10 ms.  So `lsusb` no longer
  freezes the WM (in QEMU the longest BKL hold dropped from ~105 ms in
  xHCI `port_reset` to under the 50 ms sampling threshold; on hardware
  the ASIX probe alone used to spin ~450 ms).  `usb_hid_foreign()` decides
  whether the kworker may poll the HID interrupt endpoints: a bus scan and a
  ring-3 storage command block it (the latter can run on an AP while the
  kworker polls on the BSP and the EHCI driver has no lock), while a
  kernel-thread format/install command on the BSP allows it.  USB NICs, the
  RTL8821AU and USB disks see a transient error when the bus is owned; a
  dropped network frame is preferred to a corrupted shared endpoint.
  `usbmsc.c/h` — USB mass-storage class driver (BOT/SCSI, multi-LUN) exposed as
  `usb0..`; its device probe is registered next to ASIX and `blk_scan()`
  registers the devices in the block registry.
  The devices work on every controller type and
  can be plugged in at any time (root-port connect-change watcher); `lsusb`
  re-enumerates the bus, after which `usbhid` re-inits itself via a scan
  generation counter.
- **Power/idle**: `idle.c` — `idle auto` (the default) asks `power.c` for
  the MWAIT hint.  Nehalem/Westmere use C6 (`0x20`); Airmont/Braswell uses
  C6N (`0x58`) when CPUID.5:EDX advertises the C6 substates and the MWAIT
  interrupt-break extension is present; older Bonnell Atoms and APs without
  ARAT keep HLT because of the old USB-legacy SMM hang (the UHCI/OHCI `0xC0`
  legacy-SMI disable addresses it).  `idle hlt|c2|c1e|c3|c6` (and the
  `c3ap`/`c6ap` AP-only variants) are explicit overrides for testing.
  Arrandale hints are C1 `0x00`, C1E `0x01`, C3 `0x10`, C6 `0x20`; the
  Airmont auto path uses the Cherry Trail C6N hint.  A CPU without
  MONITOR/MWAIT (the Pentium M) uses the chipset's legacy ACPI entry instead:
  `idle.c` reads `PM1_CNT` for C2 and `PM1_CNT+1` for C3 (the ACPI 1.0
  `P_LVL2`/`P_LVL3` registers; `acpi.c` exposes the FADT `P_LVL2_LAT`/
  `P_LVL3_LAT` gate and a `BM_STS` read/clear).  The read needs interrupts
  enabled (the PIT tick is the wake-up), C3 falls back to C2 for a pass when
  `BM_STS` says a bus master ran, and `power_auto_cstate()` returns C3
  (validated on the PCG-7D1M under PATA, USB and network load; it falls back
  to C2 when `BM_STS` is set or the FADT publishes no usable C3 latency).
  The BSP PIT and each
  AP's LAPIC timer run at 1 kHz while a process runs and drop to 100 Hz/10 ms
  while the CPU is idle (`timer_set_hz`, `lapic_timer_set_ms`); the PIT stub
  advances the global millisecond clock by `timer_tick_advance()`, and
  `smp_resched_wake()` shortens the idle period when new work arrives.
- **P-state/frequency power**: `power.c/h` — four platform paths, gated on
  the model allowlist so the MSRs are not touched elsewhere.
  Nehalem/Westmere (`0x1A/1E/1F/25/2C/2E/2F`) enable SpeedStep
  (`MISC_ENABLE` bit 16) and C1E (`POWER_CTL` bit 1), raise the package
  C-state limit in `PKG_CST_CONFIG_CONTROL` to C6 only when it is unlocked
  (bit 15), read min/max ratios from `PLATFORM_INFO`, and start at the
  maximum non-turbo ratio.  Their target ratio goes in bits 15:8 of
  `IA32_PERF_CTL` with the low byte zero (a preserved VID byte made the
  request silently ineffective); `IA32_PERF_STATUS` reports the current
  ratio in bits 7:0 (the X201 boot dump shows 0x12 at the 18x max non-turbo
  ratio).
  Airmont/Braswell (family 6 model `0x4C`) reads `MSR_ATOM_CORE_RATIOS`
  `0x66A` (min/max pstate), `MSR_ATOM_CORE_VIDS` `0x66B` (VID range),
  `MSR_ATOM_CORE_TURBO_RATIOS/VIDS` `0x66C/0x66D`, `MSR_FSB_FREQ` `0xCD`
  (the Airmont BCLK table) and `MSR_PLATFORM_INFO` as a fallback.  The
  N3060 reports pstates 6..20, BCLK 80 MHz (1600 MHz nominal), turbo pstate
  31 (2480 MHz) and VID 0x2D..0x3C.  It writes `IA32_PERF_CTL` as pstate in
  15:8 and the Linux-interpolated VID in 7:0; the governor starts at max
  non-turbo (pstate 20) and drops to min (pstate 6, 480 MHz).  Turbo is
  detected but deliberately not requested, so `cpufreq max` means max
  non-turbo.  No C1E/package-CST/auto-demotion MSR writes (coreboot
  configures them) and no package-energy MSR reads; APERF/MPERF are used
  only when CPUID.06H:ECX[0] says they exist.  C3/C6 residency is not read
  on Airmont.
  Kaby Lake (family 6 model `0x8E`, the Yoga's i7-7500U) uses HWP/Speed
  Shift: `IA32_HWP_CAPABILITIES` (`0x771`) gives highest/guaranteed/
  efficient/lowest, and the governor uses guaranteed..lowest (max non-turbo
  and minimum), leaving turbo unrequested.  `IA32_HWP_REQUEST` (`0x774`)
  carries min/max/desired plus EPP (`balance_performance` = 128), the
  `IA32_PM_ENABLE` bit 0 selects HWP, and legacy `IA32_PERF_CTL` is the
  fallback.  Linux reports `intel_pstate` active, 400-3500 MHz, 32 pstates,
  turbo 25% and `balance_performance`; `power`/`cpufreq`/Settings drive it.
  Pentium M (family 6 model `0x0D`, the VAIO PCG-7D1M's Dothan) has
  Enhanced SpeedStep but no `PLATFORM_INFO`, no APERF/MPERF and no
  MONITOR/MWAIT.  `power_init` takes the boot ratio from
  `IA32_PERF_STATUS` bits 15:8, the minimum ratio 6, and derives the FSB
  from the CPUID brand string (1.73GHz / 13 = 133 MHz).  Bits 7:0 of
  `IA32_PERF_CTL` are the **voltage ID** (`(mV-700)/16`), not reserved:
  writing it as zero requests ~700 mV, which hangs the CPU at 13x, so the
  governor keeps the boot (maximum-ratio) VID for every target and a lower
  ratio is only over-volted.  It runs the same governor; `power` prints the
  ratio, FSB, nominal MHz, boot VID and live `PERF_CTL`, and `cpufreq`
  drives it.  `power_kexec_prepare()` puts the ratio back to the maximum
  before a reload, because the new kernel takes the top ratio from
  `IA32_PERF_STATUS` and would otherwise read the throttled idle state as
  the part's maximum and disable itself.
  The per-CPU tick runs a race-to-idle governor: 100 ms windows pick
  min/max/linear target pstates (short busy streaks jump to max immediately)
  and each CPU writes its own `IA32_PERF_CTL`.  The `power` command prints
  the platform, effective MHz (`APERF`/`MPERF`), current/requested pstate,
  and on Nehalem the C3/C6 and package residency; the Airmont line adds the
  FSB, nominal MHz, turbo pstate/VID, VID range and the live `PERF_CTL`.
  `cpufreq [auto|min|max|off|<pstate>]` overrides the governor on both;
  `SYS_CPUFREQ` exposes the same mode set/get to the Settings Power page.
- **CPU temperature**: `thermal.c/h` — Intel DTS through `IA32_THERM_STATUS`
  (MSR `0x19C`).  Each CPU samples itself once a second from its scheduler
  tick (`struct cpu.temp_c`), and `SYS_CPU_TEMP` (`sys_info.c`) exposes the
  hottest core plus TjMax to ring 3.  The model allowlist follows coretemp
  (Core/Core 2, Nehalem/Westmere including the X201's Arrandale `0x25`,
  Bonnell, and Airmont/Braswell model `0x4C`) and is what keeps `rdmsr` away
  from CPUs that lack the MSR.  Nehalem/Westmere read TjMax from
  `IA32_TEMPERATURE_TARGET` (MSR `0x1A2`, bits 23:16; the X201's i5 M 520
  reports 105 °C); Airmont uses the coretemp 90 °C table instead of reading
  `0x1A2` (a missing MSR before the IDT is installed would triple-fault);
  Bonnell has no such MSR, so its TjMax stays table-driven (Atom 330 =
  125 °C, 230 = 100, other Bonnell = 90, otherwise 100).  The 330's 125 °C
  is Linux coretemp's empirical value; Intel only specifies TJ = 90 °C and
  Tcase-max = 85.2 °C, so `sensors` prints the raw delta and the 90/100/125 °C
  scales as well as the top bar's bare `43C` before the clock and, on
  ThinkPads and the HP Chromebook, the AC/battery icon at the far right (a
  plug while on AC, a level-filled battery on battery) and `cpuinfo`'s value
  plus EIST state.
  Kaby Lake-U (`0x8E`, the Yoga) is in the DTS/MSR TjMax list; Linux reports
  `x86_pkg_temp` 61-71 °C and the PCH `pch_skylake` 49-52 °C on this unit.
  The kernel exposes the CPU DTS only; the PCH/INT3403 `SEN1`/`SEN2`/`B0D4`
  ACPI sensors would need the DPTF tables.
  AMD family 15h models below `0x60` (Bulldozer/Piledriver, the FX-6350)
  read Tctl from `D18F3xA4` at PCI `0:18.3`: `raw = val >> 21`, `raw * 125`
  m°C, minus 49 °C when bits 17:16 are both set, TjMax 70 °C.  The probe
  runs on the BSP before the timer; the 1 Hz sample runs from the kworker's
  `thermal_housekeeping()` under the BKL (never from the per-CPU timer
  interrupt, where a PCI config access could race another CPU) and is
  published to every CPU.  No AMD MSR is touched, so there is no early
  `#GP` risk.  A platform with neither Intel DTS nor AMD `D18F3xA4` falls
  back to a board sensor: on the Sony VAIO PCG-7D1M the Pentium M has no
  DTS, and `sony_temp_c()` (the DSDT thermal zone's `TS1R`, in °C) is used
  instead (`thermal_board`).  The VIA EPIA's C3 has neither; `it87_temp_c()`
  probes the VT1211 Super I/O and uses its internal diode (temp2, ~50 °C)
  as the board/top-bar value while the remote diode (temp1, ~111 °C on this
  board, probably unconnected) stays visible in `sensors`.  Such a
  platform reports `tjmax_c` 0 and no delta, and `sensors`/`cpuinfo` print
  the value without a TjMax.  Nothing else hides the temperature.
- **Audio**: `audio.c/h` is the backend probe and the `struct audio_dev`
  interface (`init`, `prepare`, `set_rate`, `volume`, `start`, `stop`,
  `limits`, `pos`, `halted`, `dump`); the first backend that probes owns the
  stream for the boot.  `pcm.c/h` is the PCM core: a page-allocated 128 KiB
  ring (32 periods of 4 KiB, `AUDIO_PERIODS`/`AUDIO_PERIOD_BYTES`), blocking
  writes from ring 3 (`SYS_AUDIO_WRITE`), `SYS_AUDIO_CTL` (info/open/set-rate/
  volume/stop/tone/close), and `pcm_poll()` from the kworker every 2 ms,
  which turns the backend's byte position into consumed bytes, keeps the
  Intel controller's last-valid index ahead, stops the DMA when the ring runs
  dry, and wakes blocked writers.  One stream at a time, 16-bit signed
  little-endian stereo; the opening process owns it and the reaper stops it
  (`pcm_reap`), as does a kexec (`pcm_shutdown`).  `sys_audio.c` is the
  syscall bridge.  `ac97_core.c/h` is the codec half shared by both AC'97
  controllers (reset, powerdown, VRA, front DAC rate, Master/PCM Out volume
  as a 0..100 mapping); 48 kHz does not fit the 20-bit rate field, the
  codecs and the DXS both use `0xfffff` for it.
  `ac97_via.c` drives the VIA VT8233/8235/8237 AC'97 (`1106:3059`, function
  5, the EPIA's VT8237 with its VT1616/VT1617 codec).  That controller is not
  the Intel bus-master layout: one I/O BAR, four "DXS" scatter-gather
  channels at `0x00/0x10/0x20/0x30`, the AC'97 command register at `0x80`
  (codec id/read/valid/busy in the top bits) and the AC link enabled through
  PCI config `0x40`/`0x41` (enable, reset, PCM, VRA) with the Award BIOS MC97
  workaround.  Playback uses DXS 0 with a table of `{addr, len|flag}` pairs
  (FLAG `0x40000000` per period, EOL `0x80000000` last), stop index
  `0xff` so it walks the table forever, type bits `0x200000`/`0x100000` plus
  the 20-bit rate, per-channel volume bytes at `0x02`/`0x03` set to 0, and
  the current index (bits 24-31) and remaining bytes (bits 0-23) at `0x0c`.
  The link is reset unconditionally at probe (the SGD engine is only reliable
  after that); `start` rejects a channel whose status ACTIVE bit never sets.
  The codec stays at its native 48 kHz and `via_set_rate` puts the stream's
  rate in the DXS rate field, letting the DXS sample-rate converter produce
  it: that is the `VIA_DXS_SRC` policy Linux's via82xx applies to VIA
  subsystems (the EPIA reports `1106:aa01`).  Programming the codec's VRA to
  44.1 kHz instead is what the quirk avoids -- it distorted audibly on the
  EPIA, while the DXS SRC path is clean.
  `ac97_ich.c` drives the Intel 82801 family (`8086:2415/2425/2445/2485/24c5/
  24d5/2668/2698/27de/7195/7605`): NAM at BAR0 for the codec (CAS semaphore
  at NABM+0x34), NABM at BAR1 with PCM out at `+0x10`, a `{addr,
  length-in-samples|IOC}` descriptor list, cold AC-link reset and GLOB_STA
  PCR wait.  The controller halts at LVI, so the poll moves LVI ahead and
  re-arms the bus master when DCH is set; the position is CIV * period +
  PICB samples.  QEMU's `-device AC97` is this controller, so `make
  run-audio`/`test-audio` exercise it on the host.
  `sb16.c/h` drives an ISA Sound Blaster 16 and the CT4170 Vibra 16XV on the
  Pentium 1 board.  With BIOS `Plug & Play O/S = No` the card is already
  active: the driver scans the SB base ports with the DSP reset/version
  handshake, reads the assigned CSN/logical-device ports/IRQ/DMA from the
  ISA PnP config registers (`0x279`/`0xA79`, read-data port `0x213`; it
  writes no PnP resource and returns to wait-for-key) and falls back to the
  mixer `0x80`/`0x81` readback when PnP is absent.  The CT4170 has no real
  16-bit DMA channel: the DSP sends 16-bit samples through the selected low
  8-bit 8237 channel (D1/H1), so the controller gets a byte count and the DSP
  auto-init `0xB6` command a word count (`bytes/2 - 1`); a normal SB16 high
  channel 5-7 is also handled on the slave 8237.  The 128 KiB PCM ring cannot
  be an ISA DMA buffer (64 KiB boundary), so the backend owns a page-aligned
  32 KiB bounce buffer inside one 64 KiB page, runs it in auto-init mode and
  refills it from the ring behind playback as `sb_pos()` follows the 8237
  current address and `sb_limits()` copies the valid periods ahead.  The
  8237 has no atomic 16-bit current-address read, so `dma_offset()` takes two
  samples and accepts only a pair that advanced by at most a few DMA units
  (a torn read at 44.1 kHz stereo made `sb_limits()` overwrite bytes the card
  had not fetched yet, heard as clicks); `sb_limits()` also keeps a 256-byte
  guard behind the sampled pointer.  The
  card's IRQ stays masked at the PIC; the 16-bit IRQ latch is acknowledged
  by reading `base+0x0F` on each wrap.  The 5-bit master/PCM mixer registers
  `0x30..0x33` are set from the 0..100 volume, sample rate is clamped to
  44.1 kHz, and the CT4170 card is PnP-only (no jumpers); `sound regs` dumps
  its resources and DMA state.
  `pcspk.c` is the tone-only fallback (PIT channel 2): `sound tone` and
  `play --tone` work, `play <file>` reports that there is no PCM device.
  `user/apps/play/ucmd_play.c` (`play`) decodes WAV (RIFF PCM 8/16-bit,
  mono/stereo) and MP3 (vendored minimp3, `third_party/minimp3/`, CC0) and
  writes them through `SYS_AUDIO_WRITE`; it opens at the file's own rate (a
  VRA codec plays 44.1 kHz without resampling, otherwise a linear resampler
  converts), waits for the queued bytes to drain before stopping, and
  `--stats` prints decoded milliseconds, decode time and underruns.  The
  file is read whole through `u_read_file` in 16 KB chunks (so the system
  stays responsive) into one heap buffer and decoded from RAM, so playback
  is gapless; the 64 MB cap only guards the heap.  The MP3
  fixture decodes at ~18x real time on the EPIA's 1 GHz C3.  `play` is in
  the full pack only (`UCMDS_LITE_SKIP`), and `sound [info|tone <hz> [s]|
  volume <0-100>|stop|regs]` is the privileged kernel command (`regs` prints
  the controller and codec registers to the console).  Host tests:
  `make test-mp3` (decoder hash/length/rate) and
  `make test-audio` (QEMU AC'97
  with `-audiodev wav`, MP3/WAV playback through telnetd, zero-crossing
  frequency check of the captured DAC output; it retries while the WM's
  startup chime still owns the PCM stream).  Fixtures: `testdata/audio/`.
- **Board sensors**: `it87.c/h` — read-only probe of the IT87xx and VIA
  VT1211 Super I/O (the AT3IONT-I and the 970A-DS3P's IT8728F, and the VIA
  EPIA's VT1211 expose temperatures and fan tachometers), used
  by `SYS_SENSORS` and the ring-3 `sensors` command to cross-check the DTS
  and show whether the fans turn.  The VT1211 is at the 0x2E/0x4E config
  ports with its own 0x87,0x87 key, logical device 0x0B; its temp1 (remote
  diode) and temp2 (internal, -51 °C offset) and the NTC channel (when
  UCH_CONFIG enables it) are filled into the same snapshot, and fans 1/2
  use the 0x47 divider.  Nothing is written to the fan control.
  `tpec.c/h` adds the ThinkPad embedded controller of the X201
  (`SYS_TPEC_SENSORS` for temperatures/fan, `SYS_POWER_INFO` for AC/battery):
  a `_SM_` SMBIOS type 1 check gates the probe to Lenovo/IBM machines whose
  product or version string contains `ThinkPad`; IdeaPads/Yogas share the
  vendor but have a different ACPI EC register map, so the ThinkPad probe
  leaves them alone (the `ideapad.c` backend below handles theirs).  EC reads through ports 0x62/0x66 return the temperatures at EC 0x78..0x7F /
  0xC0..0xC7 (0x80 = absent, 0x00 = unimplemented; revision 3+ at EC 0xEF
  only uses the first block), the fan tachometer at 0x84 (LSB, always read
  first) / 0x85 and the 0x2F fan mode.  The power path reads 0x38/0x39
  (bit 7 present, bit 6 discharging, bit 5 charging) and 0x46 bit 4 (AC
  online), then selects the 0x81 battery information page (high nibble
  battery, low nibble page: 0 dynamic, 1 mode, 2 design, 5 manufacturer,
  6 model) and reads the 16-byte window at 0xA0..0xAF.  A pending EC output
  byte (a hotkey event, since there is no SCI handler) is drained before
  every command, and every wait is bounded; the only EC write is the 0x81
  page selector, restored when it changed.  `sensors` labels the EC
  registers and decodes the fan mode (auto / full speed / level); the ring-3
  `powerinfo` command prints AC/battery details and the WM top bar shows the
  AC adapter state plus the first present battery with a valid percentage.
  Machines without the EC show neither.
  `ec.c/h` is the shared ACPI EC protocol (ports 0x62/0x66, command 0x80
  read / 0x81 write, OBF/IBF waits, stale-byte drain, bounded polls);
  `tpec.c`, `cros_ec.c` and `sony.c` use it.  `cros_ec.c/h` probes the Chrome OS EC:
  ACPI memory version 2, the `'E','C'` memmap id, the device feature bits,
  and skips the probe when the ThinkPad EC is present.  The ACPI window
  0x20..0xFF mirrors memmap 0x00..0xDF: temperature sensors 0x00..0x0f and
  0x18..0x1f (raw - 73 °C), fans 0x10..0x17 (0xffff = absent), switches
  0x30 (lid/power button), and the battery block 0x40..0x7f (AC/present/
  charging/discharging flags at 0x4c, voltage 0x40, rate 0x44, remaining
  0x48, design 0x50, design voltage 0x54, last full 0x58, cycle count 0x5c,
  and the 8-byte manufacturer/model/serial/type strings at 0x60..0x7f).
  `EC_ACPI_MEM_BATTERY_INDEX` 0x12 selects the battery and waits for
  `BATT_INDEX` 0x4e; `EC_ACPI_MEM_STRINGS_FIFO` 0x16 supplies longer strings
  when supported.  The Cyan full-charge workaround is applied and the units
  are mAh/mA.  `SYS_CROS_EC_SENSORS` (107) exposes temperatures, fans, fan
  duty and switches; `SYS_POWER_INFO` reports source `SYS_POWER_SRC_CROS`.
  `ideapad.c/h` reads the IdeaPad/Yoga battery and AC adapter without an
  ACPI interpreter: the DSDT's `BAT1` methods take their fields from the
  PCH EC memory window at `0xFF000800` (a `SystemMemory` OperationRegion,
  not the 0x62/0x66 EC), so the backend maps that page with `ioremap()` and
  reads `BST0` 0xC1, `BRC0` 0xC2, `BPV0` 0xC6, `BDV0` 0xC8, `BDC0` 0xCA,
  `BFC0` 0xCC, `CYC0` 0xCF, `BAC0` 0xD2, `BFCB` 0xED and the `ORRF` 0xF1
  bit 6 / `ADPT` 0xA3 bit 7 flags.  `BAM0` (0xC0 bit 1) selects the 1/10
  capacity scale and the mA->mW rate conversion, and `BMF0` (0xC0 bits
  4..7, 6 = SIMPLO) the vendor string.  The probe validates design/full
  capacity, voltage and the status/vendor bits, so an address that is not
  this EC reads as absent.  Its only EC write is `EC0._REG`'s OS handshake
  at boot: byte `0xA3` gets `OSTY` = 6 (bits 0..3, OSYS `0x07DF` as Linux
  and Windows 10 report it) and `ECRD` = 1 (bit 6), a read-modify-write that
  keeps `ADPT`; the EC hands the I2C touchpad to the OS only after it.
  `SYS_POWER_INFO` reports source `SYS_POWER_SRC_IDEAPAD`; `powerinfo`
  prints `ideapad`, and the WM top bar and Settings use the same snapshot.
  `sony.c/h` covers the Sony VAIO PCG-7D1M (VGN-FS series, Pentium M):
  its DSDT (OEM `Sony`) declares `Device (EC)` with `OperationRegion (ECF2,
  EmbeddedControl, 0, 0xFF)`, and `BAT0`/`_BIF`/`_BST` plus the `THRM`
  thermal zone's `_TMP` read that map.  The SMBIOS type-1 vendor (shared
  `smbios.c/h` decoder, also used by `tpec.c`) gates the probe to Sony
  machines.  Fields: 0x00 bit 6 `BATP` (battery present) and bit 7 `RPWR`
  (AC online), 0x01 bit 4 `CHGE` (charging), 0x24/0x26/0x28/0x2A/0x2C/0x2E/
  0x30 the little-endian 16-bit `BDCL/H` design capacity, `BDVL/H` design
  voltage, `BAVL/H` present voltage, `BACL/H` present current, `RSCL/H`
  relative charge and `BRCL/H` remaining / `FCCL/H` last-full capacity, and
  0x35 `OMFH` bit 7 selecting the ACPI power unit (mWh/mW, capacities x10,
  else mAh/mA).  The DSDT reports no rate or voltage in `_BST`, so the
  percentage comes from remaining/full (as `_BIF`/`_BST` define it) and the
  rate/voltage from the cached SBS values.  `TS1R` at 0x40 is the thermal
  zone temperature in degrees Celsius (`_TMP` returns 273.2 K + TS1R,
  i.e. TS1R directly); `sony_temp_c()` feeds a board-sensor mode in
  `thermal.c` (no DTS/TjMax, sampled once a second from the kworker under
  the BKL and published to every CPU, never from the timer interrupt).
  `power_src.c` tries the ThinkPad backend first, then the IdeaPad EC, then
  the Sony VAIO EC, then the Chrome EC, so the WM top bar and the
  `powerinfo`/`sensors` commands work on all four.
- **Generic ring-3 USB client**: `kernel/sys_usb.c/h` (SYS_USB, 152) lets a
  ring-3 process claim one enumerated interface that no kernel driver owns
  and issue bounded control and bulk transfers (2048 bytes per call, through
  one page-allocated lowmem bounce buffer).  `usb.c` keeps a page-allocated
  table of up to 32 interface records from each configuration descriptor
  (vendor/product, interface class/subclass/protocol, alternate setting,
  bulk endpoints, config value); class 3 (HID) and class 8/6/0x50 (USB mass
  storage) are marked kernel-owned automatically and the ASIX/RNDIS/RTLS
  device probes mark their devices with `usb_client_claim_device()`.  The
  table is reset by a full scan and updated by hotplug.  Each transfer takes
  the USB bus with `usb_bus_claim_wait_hid()` (short-lived claim; HID
  interrupt polling stays allowed while bulk transfers are serialized), and
  bulk IN sleeps on 1 ms ticks inside the syscall until data or the caller's
  timeout, then resets the endpoint.  Sessions are per-PID and released by
  the reaper (`sys_usb_reap`).  The kernel stayed under the P1/P1-image
  limits by moving the EHCI controller state (`ctrls`) and the USB mass
  storage state (`msc`/names) to page-allocated memory and building
  `kernel.o`, `elf.o` and `kmalloc.o` with `-Oz` (kernel.bin is exactly 1024
  sectors, `_end` 0x9af20).
- **Scanner**: `user/lib/usbdev/` wraps SYS_USB; `user/lib/scan/` is the
  transport-neutral scanner frontend (`scan_discover/open/get_caps/start/
  poll/read/cancel/close`) with XML/HTTP framing in `scan_http.c` and
  `scan_caps.c`, and pluggable backends.  The first backend,
  `scan_ledm.c`, drives HP LEDM scanners over the `ff/cc/00` bulk interface
  (`0x01` OUT / `0x82` IN on the ENVY 110 series `03f0:a711`): HTTP GET
  `/Scan/ScanCaps` (falling back to `.xml`), `/Scan/Status`, POST
  `/Scan/Jobs` with HPLIP-compatible `ScanSettings` XML (JPEG/Color or
  Gray/Platen/8-bit, dimensions in 1/300 inch) and the trailing zero-chunk
  framing, polling the `Location` job URL until `<BinaryURL>` appears, then
  streaming the hex chunk-size image framing to a file and cancelling with a
  `PUT ... JobState Canceled` XML on failure/cancel.  It does not reset an
  already-configured device (the printer's mass-storage interface shares the
  configuration descriptor) and needs no firmware download.  `scan` is the
  CLI (`scan info`; `scan [-r dpi] [-m color|gray|lineart] [-o path]
  [path]`; default `/data/SCAN_001.JPG` else `/share/SCAN_001.JPG`; temp
  `.part` then rename); `scanner` is the ngui app in the start menu *Scan*
  with resolution/mode dropdowns, Scan/Cancel/Refresh/Open, progress,
  fit-to-pane JPEG preview decoded with the image library, and `APP_ICON_SCANNER`
  (`nebos-scan`).  Both commands are full-pack only (the floppy lite pack has
  no room); `make test-scan` host-tests the HTTP/chunk and XML parsers.
  Limits: USB bulk/control only (no interrupt or isochronous transfers in
  SYS_USB), flatbed only, JPEG output (what the device returns), one scan at
  a time, and network eSCL/other vendor backends are future additions.
- **Ring-3 address space**: the ELF image and 128 KB (32-page) stack live in
  the 4 MB `USER_BASE` (`0x40000000`)..`USER_STACK_TOP` (`0x40400000`)
  window, which is too small for a full-frame image.  Their frames, and the
  heap's, come from highmem when the machine has RAM above 1 GB.  The 4 MB
  slot at `0x4FC00000`, just below `USER_WIN_BASE`, is the kernel's kmap
  window (supervisor-only).  `SYS_MEM_ALLOC`/`SYS_MEM_GROW`/`SYS_MEM_FREE`
  (`sys_mem.c/h`) map/grow/delete a single anonymous arena at
  `USER_HEAP_BASE` (`0x60000000`), capped at 128 MB (`USER_HEAP_MAX`; the
  browser's DOM arenas plus the QuickJS heap need ~30 MB before images, and
  tagesschau.de peaked at ~59 MB live and ran out of the old 64 MB cap);
  pages are mapped only as the heap grows, so the cap costs nothing until
  used; the initial allocation is
  zeroed but pages appended by `SYS_MEM_GROW` are not (decoders initialize
  what they use), which keeps large image arenas fast to map.  The reaper
  frees it with the rest of the process and `top` counts its pages.  Ring-3
  commands use `user/lib/libc/malloc.c` (malloc/free/heap_reset), which owns this
  arena; the `SYS_MEM_*` calls are the libc backend (`user/lib/libc/ucmd_mem.c`) and
  are not called by application code.  The canvas mappings at
  `USER_WIN_BASE` (`0x50000000`, one 4 MB slot per window of the process)
  and the WM mappings are separate.
- **Ring-3 libc**: `user/lib/libc/include/` (stddef/stdint/stdarg/stdlib/string/ctype/
  assert/ucmd_heap, setjmp/errno/stdio/math/time/sys/time/sys/types, float/
  limits/inttypes/alloca), `user/lib/libc/malloc.c`, `user/lib/libc/string.c`, `user/lib/libc/strdup.c`,
  `user/lib/libc/stdlib.c`, `user/lib/libc/ucmd_mem.c`, `user/lib/libc/setjmp.S`, `user/lib/libc/errno.c`,
  `user/lib/libc/div64.c`, `user/lib/libc/dtoa.c`, `user/lib/libc/stdio.c`, `user/lib/libc/stdio_file.c`,
  `user/lib/libc/fd.c` (POSIX-style `open`/`read`/`write`/`lseek`/`close`/
  `pread`/`pwrite`/`ftruncate`, headers `fcntl.h` and `unistd.h`, translating
  `SYS_E*` to errno), `user/lib/libc/math.c`, `user/lib/libc/time.c`, linked as `libc.a` only into commands that
  reference it.  `malloc` is a boundary-tag first-fit allocator with
  immediate coalescing: 16-byte aligned, `calloc` zeroes, `realloc` grows in
  place when the next block is free, and the heap maps 64 KB lazily then
  grows in page-rounded steps with 64 KB slack up to the 128 MB arena cap.
  `heap_reset()` (`ucmd_heap.h`) discards every allocation and unmaps the
  arena for page-scoped apps such as the browser.  There are no threads, so
  there is no lock; application code uses this heap, and the libc backend is
  the only caller of `SYS_MEM_*`.  `stdio` provides integer/string/float
  `printf`/`snprintf`/`sprintf` formatting and an fd-backed `FILE`
  (`fopen` with `r`/`w`/`a` and `+` modes, `fread`, `fwrite`, `fseek`,
  `ftell`, `fclose`, `fileno`; stdout/stderr are console streams; stdin is
  EOF).  `ucmd_lib.h` wraps the new syscalls as `u_write`/`u_ftruncate`/
  `u_pread`/`u_pwrite`/`u_write_all`, and `u_write_file()` now opens/truncates,
  writes in chunks and closes through the fd API; apps use the shared libc
  wrappers (`textedit` load/save, `files` copy, `fopen`).  `time` uses `SYS_RTC_GET`/`SYS_RTC_SET`
  with UTC `gmtime`/`timegm` and 64-bit `time_t`; `localtime`/`localtime_r`
  apply the kernel's zone (`SYS_TZ` op 0) through the shared
  `common/tz.c` engine, cached per process and revalidated at most once a
  second, and `mktime` is local per POSIX.  `struct tm` carries the
  glibc/BSD `tm_gmtoff`/`tm_zone` extensions (QuickJS reads `tm_gmtoff`),
  `strftime` implements `%z`/`%Z` and `%s`, and the `__nebos__`
  `getTimezoneOffset()` branch in `third_party/quickjs/quickjs.c` uses them.
  `math` is the x87
  double set used by QuickJS (plus the C99 additions `hypot`, `cbrt`,
  `log2`, `log1p`, `expm1`, the hyperbolic functions and `lrint`, and
  `memchr`/`malloc_usable_size`).  `memcpy`/`memmove`/`memset` use
  `rep movsl`/`rep movsw`/`rep stosl` fast paths for aligned buffers (with
  byte fallbacks) instead of the old byte-at-a-time loops, which mattered
  most to ngui's canvas shadow copies and app buffers on the C3.  The
  archive plus
  `-ffunction-sections`/`--gc-sections` keeps unused code out of the legacy
  pack.  Host tests: `make test-libc` (malloc, format/dtoa, math, div64,
  setjmp, the bounded `strlcpy`/`strlcat`/`strnlen` helpers).
- **Ring-3 commands**: `ucmd_*.c` (including `user/apps/scan/ucmd_scan.c` and
  `user/apps/scanner/ucmd_scanner.c`), `ucmd_lib.h`, `ucmd.ld`, `mkpack.c`,
  `rootfs.h`, `mkrootfs.c`, `ramfs.c/h` — static ELFs linked at
  `USER_BASE` (`0x40000000`), packed by `mkpack` into `cmds.pack` (as
  `bin/<name>`), gzipped to `cmds_pack_gz.bin` and wrapped by `mkrootfs`
  with a `NBROOT1` header.  The pack is the system rootfs: the boot path
  loads it into RAM (legacy high-memory protected-mode copy / UEFI / kexec
  staging) and `ramfs_init` takes a private page-allocated copy, mounted
  read-only at
  `/ramfs`.  The
  shell finds them through PATH (`/ramfs/bin` by default), loads the whole
  ELF through the VFS and spawns it as a ring-3 process; `hello` is just
  `bin/hello`.  New command: create `user/apps/<name>/ucmd_<name>.c` and add
  `<name>` to UCMDS — the pack, the mount and the PATH listing pick it up
  automatically (a command that links libraries also needs an `.elf` rule).
  `init` and `service` are in both packs; `init` is PID 1 and refuses a
  user-run start through `SYS_IS_INIT`.
  `SYS_SPAWN` still loads ELFs from any VFS mount, so commands can also live
  on `/share` or a FAT disk (`path /share/bin`, or an absolute path).  Its
  `struct sys_spawn` carries a flags word: default parented, or
  `SYS_SPAWN_DETACH` to attach to the caller's parent (the session).  There
  is deliberately no old-ABI compatibility: the kernel, pack, `root.img`,
  UEFI payload and Linux harness must be rebuilt together.  The browser and
  gallery launchers spawn the real app parented and wait for it, so a
  terminal launch stays foreground and Ctrl-C/terminal close kills the app;
  files/disks/chat and the WiFi helpers use detached spawns.  They talk to the kernel through
  `int 0x80` (`syscall.h`: putstr/ticks/sleep/exit, the whole-file and
  handle file service in
  `sys_fs.c`, the state snapshots in `sys_info.c` and the network service in
  `sys_net.c`) and inherit the terminal's screen, so their output lands in
  the owning window.  Each process inherits the spawning terminal's working
  directory (`struct process.cwd`, exposed as `SYS_GETCWD`), and the file
  syscalls resolve relative paths against it, so commands keep working after
  `cd` (the shell passes arguments verbatim).  The one argument is passed as a
  C string on the top of the user stack (`process_create_user(..., arg)`), so
  `_start(const char *arg)` needs no crt0.  `ngui.c/h`, `ngui_file.c` and
  `ngui_dialog.c` are the shared userland GUI toolkit linked into `ucmd_files.c`,
  `ucmd_textedit.c`,
  `ucmd_mines.c`, `ucmd_solitaire.c`, `ucmd_starship.c`, `ucmd_process.c` and the external
  `gallery.elf` (buttons, menu items, text fields with a disabled state, the
  multi-line `ngui_text_area`, the modal `ngui_file_dialog`, dialog windows, icons, layout
  cuts and scroll panes);
  `files` opens the selected text file through
  `/ramfs/bin/textedit`, image files through `/ramfs/bin/view`, `.mp3`/`.wav`
  through `/ramfs/bin/player` and `.htm`/`.html` files through
  `/ramfs/bin/browser`.  `ngui_end_ex()`
  is the variant that runs the bookkeeping without publishing the canvas, for
  apps that poll input without redrawing.
- **Textedit**: `ucmd_textedit.c` is the Notepad-like plain-text editor (start
  menu/dock *Textedit*, or `textedit [path]`, and the target of the `files`
  text-file action).  The editor area is `ngui_text_area`: soft wrap at word
  boundaries, a caret with Home/End/PageUp/PageDown/arrow/word-jump movement,
  mouse and double-click word selection, Ctrl+A, Backspace/Delete and
  Ctrl+Backspace/Delete, Tab insertion and a vertical scrollbar.  The toolbar
  has New, Open, Save and Save As; Open/Save As use `ngui_file_dialog` (a
  directory list with the mounts at `/`, Up/Home/Refresh, a file-name field
  and Cancel/Open|Save).  A failed load/save puts the error back in the
  dialog and leaves it open instead of losing the chosen path.  Files are
  read and written through the VFS, so an installed board can edit `/data`
  files and `/share` always works.  CRLF/CR are
  normalized to LF on load; files are capped at 256 KB.  The text area caches
  its visual-line segment table (see the ngui drawing paragraph), so typing
  and scrolling only redraw the visible rows; an edit, resize or font change
  rebuilds the cache.  The status bar shows
  the 1-based line/column, byte count and the file name with `(modified)`.
  Ctrl+N/O/S work anywhere in the window, Ctrl+Q/W or Esc quit, and a modified
  buffer asks in a modal message dialog before it is discarded by
  New/Open/quit.  The main window's title-bar X still closes without a
  prompt (only dialog windows get `WIN_EV_CLOSE`).  The
  old `edit` command remains the 8x16 terminal-canvas editor for shell-only
  use.
- **Player**: `ucmd_player.c` (`player`, full pack only) is the GUI audio
  player: a canvas window with an Open button, icon buttons (the Adwaita
  `media-playback-start`/`pause`/`stop` glyphs for transport and the
  `go-previous`/`go-next` chevrons for -5/+5 s, added to `ICON_LIST`), a seek
  slider, a Volume slider with the `audio-volume-high` speaker icon (only
  when `SYS_AUDIO_CTL INFO` reports `SYS_AUDIO_CAP_PCM16`) and
  `m:ss / m:ss`.  It decodes through the shared
  `user/lib/audio/afile.c` (WAV PCM 8/16-bit mono/stereo and MP3 via minimp3,
  with the MP3 frame index) from the heap buffer.  Opening a file starts a
  chunked load (64 KB per main-loop pass, with a `Loading N%` status) and
  returns immediately so the first frame is drawn before any disk I/O; the
  decoder and playback start once the file is complete.  Each main-loop
  pass then decodes one chunk and writes
  it with `SYS_AUDIO_WRITE`, which blocks while the ring is full and paces
  the loop to real time (an earlier non-blocking reserve check let the ring
  drain under the 10 ms passes on the Pentium 1); the window repaints only
  when the displayed second advances or input/status changes, not every
  pass, so the full-window redraw does not starve the feed.  A seek flushes
  the ring (`SYS_AUDIO_STOP`) and restarts the decoder at the target frame.  Opening a
  file auto-plays it, and the Files app opens `.mp3`/`.wav` entries with it.
  Keys: Space play/pause, `S` stop, Left/Right seek 5 s, Up/Down volume 5%,
  Esc closes.  Pause stops the stream and re-seeks on resume, so the position
  is the audible one (`played - queued`).
- **Gallery**: `gallery.c` is the ngui widget gallery (`bin/gallery.app` in
  both packs): typography and
  truncation, the drawing primitives and clip stack, the theme palette, every
  icon in `ICON_LIST`, live buttons/icon buttons, a live `ngui_tabs` strip,
  a live `ngui_dropdown` whose selection is reported in the status line,
  a left `ngui_sidebar` that groups the sections under *Foundations* and
  *Components* captions (two-line rows with title and description,
  jump-to-section and an active-row fill that follows the scroll position),
  a live `ngui_progress_bar` (a slider drives the partial bar, next to a
  complete one that does not shimmer), a live `ngui_slider` section with a
  percentage and a 1..8 zoom value,
  text fields (including a disabled,
  read-only field) with event feedback, the multi-line text area, a live
  `ngui_file_dialog` example, the *Dialogs* section (a modal message box, a
  modal form, a non-modal tool window whose slider drives the gallery live,
  and a Reset confirm that is modal for the tool only, so the gallery stays
  usable), a nested draggable scroll pane and the
  `ngui_cut_*` layout helpers.  The real
  ELF ships in the pack as `bin/gallery.app`; `ucmd_gallery.c` is the tiny
  `bin/gallery` launcher, which prefers `/share/GALLERY` (development upload
  via `make gallery-dev`), then the pack copy, then the `GALLERY` disk
  fallback on `root.img`/FAT mounts.  Like the browser launcher it spawns
  the real app parented and waits for it.
- **Boot log window**: `ucmd_bootscan.c` is the `bootscan` window, a live
  tail with three `ngui_tabs` tabs: *Boot* (`bootcon_puts()`'s text log),
  *Serial* (the always-on COM1 capture) and *Scan* (`boot_storage_main()`'s
  own trail).
  `SYS_BOOTLOG` (122) selects one of the three sources with its op
  (`SYS_BOOTLOG_OP(src, STAT|READ)`): STAT fills `struct sys_bootlog` with
  total/start/capacity/active, READ copies one 1 KB chunk from an absolute
  offset and fails when that byte was already dropped, so the client re-reads
  the counters.  The Boot source is the linear 32 KB `bootcon_log()` buffer;
  the Serial source is the newest 128 KB of COM1 output (on overflow it
  drops the older half at a line boundary, which keeps the buffer contiguous
  for `seriallog save` and lets the window tail forever), seeded with the
  handful of characters `serial_putc()` captured before `mm_init` from a
  256-byte BSS buffer; the Scan source is the same 16 KB frame-allocated ring
  as before.  `boot_storage_main()` calls `bootcon_scan_begin()`/
  `bootcon_scan_end()`; while active, `serial_putc()` passes every COM1
  character through `bootcon_scan_char()`, which keeps only the owning
  thread's output (CRs dropped).  The ring survives the thread, so a later
  manual `bootscan` launch still shows the completed scan.  The deferred USB
  mount pass runs after `bootcon_scan_end()`, so its lines are in the Serial
  tab (and COM1/netmon) but not in the Scan tab; the Scan tab completes
  before the slow USB probe.  The WM spawns
  the window before the terminal, waits (2 s bound) for it to appear and
  places it flush right under the top bar, so the terminal is created last
  and owns the focus.  Each tab keeps its own scrollback and follows its tail
  while at the bottom (wheel/PgUp/PgDn/Up/Down/Home/End, scrolling up pauses
  the follow); a dot marks a hidden tab that received new output.  Click a
  tab, press 1/2/3 or Tab to switch.  `vfs:`/`blk:`/`[boot]` lines are
  coloured, and Esc or the title-bar X closes the window.
- **Process monitor**: `ucmd_process.c` — the graphical task manager (`process`
  or the start menu's `Tasks` entry), the ngui counterpart of `top`.  It
  samples once per second and keeps 60 s
  histories of CPU busy (summed `SYS_SCHEDINFO` idle ticks over all CPUs),
  physical memory in use (`SYS_MEMINFO`) and NIC throughput (the 32-bit frame
  byte counters in `SYS_NET_INFO`).  Three cards draw the graphs with ngui
  rectangles/lines; the process table is a tree: children are indented under
  their `parent_pid`, while each sibling group stays sortable by PID, state,
  CPU, memory, time or name (click a header).  PgUp/PgDn or the wheel
  scrolls.
  Selecting a row shows its pid/ppid and details; `End task...` asks in a
  modal confirmation dialog (closed again if the process disappears), then
  calls `SYS_KILL`, which also kills the process's descendants.  Kernel
  threads and the monitor itself are protected (`sys_procinfo.kernel_thread`,
  `SYS_GETPID`); init is protected in the kernel.  Esc closes the window.
- **Starship**: `ucmd_starship.c` (full pack only: `UCMDS_LITE_SKIP`, like
  solitaire/mines) is the small fake-3D wireframe space shooter launched from
  the start menu *Starship* entry or `starship`.  The camera/ship sits at
  `(ship_x, ship_y)` looking down +Z; stars, asteroids and drone wireframes
  project through a 320 focal length divide.  It reads `SYS_JOYSTICK` once
  per frame: at launch (or C) a 500 ms centre capture averages X/Y while the
  stick is held neutral; X/Y move the camera (longer pulse = right/up; the
  raw SideWinder direction was inverted for a cockpit),
  throttle maps 24..1100 us to 0..100% speed (260..1060 units/s), trigger
  fires a hitscan laser at the centre reticle (175 ms cooldown, 110 ms beam;
  nearest object within its screen radius is hit), thumb raises a shield
  (drains 30/s, recharges 12/s, absorbs hull damage while energy remains).
  Keyboard fallback: arrows steer, W/S throttle, Space fire, B shield
  toggle, R restart, Esc quit; game over restarts on trigger/Space/R.
  Asteroids/drones approach with throttle speed, drones fire aimed bolts
  (720 units/s, collision within 38 world units), sector advances every
  22 s and tightens spawn/fire rates.  Drawing bypasses ngui clipping with a
  direct RGB565 line/pixel path into `ui->px`, presents a full-frame damage
  rectangle each ~30 ms loop and keeps the HUD text in ngui's 10-11 px
  proportional face.  The laser and hit/explosion effects are 8,192-frame
  stereo PCM buffers (32 KiB each) synthesised in ring 3 at the actual device
  rate with integer math (descending triangle chirp plus filtered-noise burst)
  and queued through `SYS_AUDIO_OPEN`/`SYS_AUDIO_WRITE` only when the PCM ring
  has room for the whole 32 KiB block (so the loop never blocks on audio);
  firing waits 700 ms and retries if the startup chime still owns the device.
  The ELF is ~46 KB text / ~28 KB gzip.
- **Solitaire**: `ucmd_solitaire.c` (full pack only: the floppy lite pack
  omits it) — a Klondike game on the canvas service:
  green felt and the classic cards, with ngui chrome (a dark toolbar with
  Game/Help buttons and their menu items: new game, draw one/three, blue or
  red deck), four foundations, seven tableau piles, stock/waste,
  drag-and-drop (or click a card and then its destination),
  double-click to send a card home, auto-flip, standard scoring, a score/time
  status bar in the ngui panel style, a help/About panel with wrapped text
  and the bouncing-card win animation.  The cards use pip layouts
  with mirrored corner indices, notched corners and pixel-art J/Q/K portraits;
  the back is the castle.  The bar's "Cards" button launches
  `/ramfs/bin/solitaire`.
- **Browser**: the real browser ships in the full pack as `bin/browser.app`
  (not in the floppy lite pack: floppy boots load `BROWSER` from `root.img`)
  (it links ngui, the full image library, inflate, TLS, uhttp and the
  vendored QuickJS engine in `third_party/quickjs/`, but the rootfs is no longer
  constrained by the kernel's low-memory window).
  `ucmd_browser.c` is the tiny `bin/browser` launcher; it prefers
  `/share/BROWSER` (`make browser-dev` uploads it via the board's `websrv`;
  stop `websrv` before browsing HTTP, because it owns the NIC), then the pack
  copy, then the disk fallback; it spawns the real app parented and waits for
  it, so a terminal launch stays foreground and Ctrl-C/terminal close kills
  the app.  The launcher forwards its argument and cwd.
  `uhttp.c/h` is the shared ring-3 HTTP client extracted from curl: URL
  parsing/resolution (unsafe path bytes are percent-encoded; path
  normalization stops at `?`/`#`), redirects, chunked decoding (the empty
  line after the last chunk is a clean end, so the connection stays
  reusable: treating it as a dropped socket closed every keep-alive
  connection after a chunked response), timeouts
  and TLS; curl,
  the browser and chat use it.  `browser_html.c/h` is a tolerant HTML tree + the
  CSS subset: external `<link rel=stylesheet>` sheets (in document order,
  inline `<style>` last), one selector engine shared by the cascade,
  `querySelector(All)` and `matches` (type/class/id, attribute presence and
  `= ~= |= ^= $= *=` values with the `i` flag, descendant/`>`/`+`/`~`
  combinators with backtracking, `:root`, `:link`, the `first/last/only`
  child and of-type classes, `:nth-child`/`:nth-last-child`/`:nth-of-type`/
  `:nth-last-of-type` (`an+b`, `odd`, `even`), `:empty`, `:checked`,
  `:disabled`/`:enabled`, `:required`/`:optional`, `:not`/`:is`/`:where`
  with selector lists, and `:has` with relative combinators; user-state
  pseudo-classes such as `:hover` never match and their rules are dropped
  at parse time), `::before`/`::after` generated text (`content` strings,
  `attr()`, quotes; cascaded as an anonymous inline box per element by
  `br_pseudo()` and emitted as literal runs, so scripts never see it;
  an empty `content: ""` box with a size and a background -- an icon --
  is one `RUN_PBOX` run that fills the background colour and draws a
  `data:` background image at its `background-size`/`-position`, clipped
  to the box and rotated by `transform`; a flex row reserves its first/
  last column for such boxes (`margin-left: auto` pushes one to the right
  edge), `intrinsic_width()` counts them, and an empty `<button>` whose
  icon is such a box is laid out as an element),
  `data:` URLs (percent-encoded or base64; `data_url_decode()`) for
  background images, `<img>` sources and those icon boxes,
  colours/`rgba()`, legacy `bgcolor` attributes, solid backgrounds and
  `background-image` with
  `repeat`/`position`/`size` (`auto` keeps the legacy stretch, `cover` and
  `contain` scale the image), plus the `background` shorthand URL,
  font size (`px`/`pt` (4/3 px)/`%`/`em`/`rem`, resolved against the parent
  for `em`/`%`), a definite-width table centred by a `<center>` parent or
  `align=center` (not by CSS `text-align`; Hacker News),
  the `font` shorthand, numeric weights, `!important`, line-height,
  alignment, margins, padding, per-side borders, `list-style: none`,
  `text-transform: uppercase`, `display`, explicit/percentage block
  `width`/`height` with `min`/`max` and `box-sizing: border-box`,
  `margin: 0 auto`, `calc(percent ± px)` in widths, margins/padding,
  heights and min/max, `overflow: hidden` box clipping, `white-space: nowrap`,
  `position: relative`/`absolute`/`fixed`/`sticky`, `left`/`right`/
  `top`/`bottom` (pixels or percentages; percentage offsets resolve against
  the containing block width/height at layout time, fixed uses the viewport
  and relative top/bottom uses the containing block's definite height),
  `z-index`, `transform: translate`/`scale`/`rotate` with
  `transform-origin` (paint-time box and inline-image transforms), flex rows
  with `justify-content` (including `space-evenly`)/`align-items`, CSS grid
  (`layout_grid()`: track lists with px/%/em/rem/vw, `fr`, `auto`,
  `minmax()`, `fit-content()` and `repeat()` including `auto-fill`/
  `auto-fit`; `grid-template-areas`, named lines and their implicit
  `name-start`/`name-end` areas; `grid-column`/`grid-row`/`grid-area` by
  line, negative line, `span` or area name; row-major auto-placement; row
  and column `gap`; auto tracks sized from their items' max-content width,
  then stretched or shrunk toward min-content; rows laid out in order, a
  spanning item growing its last row; stretched items record their area
  height in `flex_stretch_h` like flex items, `center`/`end` use the
  measured `block_h`.  The CSS parser keeps grid templates and placements
  as raw strings in a per-document table, `br_rawv()`, because they are
  parsed against the container width at layout), `aspect-ratio`
  as the preferred height of an auto-height box (`aspect-video`/
  `aspect-square` frames), table colspan and percentage columns (columns
  whose one-line widths do not fit get their min-content width plus a share
  of the rest in proportion to max - min, as in CSS auto table layout, and a
  one-column fallback row is scaled down to the table as well as up: a
  Hacker News comment page used to lay out 5000 px wide; fallback rows
  cache the table's column widths per pass, which removed an O(rows^2)
  text measurement), a `<br>` on an empty line is one empty line, and
  `float: left/right` columns (a normal block after a float flows beside it:
  `float_active` stays set for the siblings and only the float's own
  container, `lay.float_owner`, clears it at its end; tables, flex/grid,
  `overflow: hidden` boxes and blocks with a background or border start
  below the float, since boxes paint in document order).  `display: inline`
  on a block tag (`li`/`div`/`form` navigation rows) lays it out as an
  inline box, except for the table tags, `html`/`body`, `hr` and `pre`;
  `display: list-item`/`flow-root`/`table-*` are blocks and unknown values
  (`contents`) drop the declaration.  Negative padding is invalid (dropped
  at parse time, clamped to 0 when a `calc()` turns negative at layout).
  A block's content box starts with an empty line (`line_x` reset): a stale
  `line_x` made `flush_line()` add a phantom 2 px line between adjacent
  blocks unless whitespace text happened to reset it.  Inline and inline-block `<svg>` icons are
  line runs like `<img>` (`RUN_SVG`), and an inline-block holding only
  inline text with no box of its own stays in the text line instead of
  starting a row of boxes.  An absolutely positioned or block `<img>`
  applies `max-width`/`min-width` against its containing block and keeps
  the attribute aspect ratio unless CSS sets a height.  A sticky box with a
  `z-index` (a site header) is painted in the deferred stacked pass, above
  the content after it.  Rules are indexed by their unescaped class
  (`.md\:flex` under `md:flex`) in `BR_RULE_HASH` (1024) buckets, each
  rule keeping the full 32-bit hash of its class/id (`br_rule.key_hash`)
  so a bucket scan skips the other names without parsing their selectors.
  A key compound without a class/id goes to its tag list, else (salted
  hashes in the same buckets) under its custom-element or constant-less
  tag name (`kbd`, `relative-time`, visited only by unknown-tag elements
  with that raw name) or under the attribute its first top-level
  `[name...]` tests (visited once per distinct attribute name the element
  carries, `attr_filter_for()`); only `*`, pseudo-class-only and similar
  keys stay in the universal list.  Every rule with such an attribute is
  also screened against a 64-bit filter of the element's attribute names
  (extra attributes, the known offsets and the parser's flag attributes),
  which took heise's rule tries from 3.5 M to 1.2 M per load;
  `selector_match()` keeps the split of arena-resident selectors in a
  512-entry cache (`split_cache`, cleared by `doc_reset`); a descendant or
  child selector records up to two keys (id, first class or known tag) its
  ancestor compounds require (`br_rule.anc`; a compound left of ' '/'>'
  counts even behind a sibling combinator, as in Tailwind's
  `.space-y-6 > :not([hidden]) ~ :not([hidden])`, and a custom-element
  name is a key too: heise's ~30 `a-teaser *` rules each walked every
  element's ancestors, 3.2 M compound tests per load), and the cascade rejects it
  without walking the ancestors when the element's ancestor Bloom filter
  (1024 bits of class/id/tag/custom-element hashes, cached for the last
  parent, dropped
  on every DOM mutation; `anc_filter_for()`) lacks one.  The ancestor
  walk itself (`sel_walk()`) stops as soon as a descendant combinator
  has walked to the root without a match, since every candidate an outer
  combinator would try next has the same or fewer ancestors (WebKit's
  "fails completely"); and an absent
  attribute's flag fallback (`attr_present()`) picks its candidate by
  name length.  `class`/`style` attributes keep up to
  2 KB (`BR_CLASS_MAX`): Tailwind class lists are 300-600 bytes, and the old
  120-byte cap silently dropped every responsive variant past it.  A
  stylesheet whose helper fetch fails is retried once synchronously
  (`[css] retry` on the log) instead of leaving the page unstyled.
  `@media` blocks (`min-width`/`max-width` and the `(width >= 997px)` range
  form) are evaluated against the browser canvas width when the page is
  parsed, and `window.matchMedia()` gives scripts the same answers
  (`br_media_matches()`).  `@layer` blocks are parsed and cascade in layer
  order (`br_rule.layer`, ranked by first appearance including `@layer a,
  b;` statements): precedence is a band per layer above raw specificity
  (`cascade_rank()`), unlayered rules above every layer, the `style`
  attribute above all, and `!important` reverses the layer order.
  Docusaurus/Infima ships its whole sheet in layers.  `@supports` blocks
  apply unless negated or asking for `selector()`; `@import`/`@keyframes`
  are skipped.  After `var()` expansion every `calc()` in a declaration
  block is folded (`css_fold_calc()`: `*`, `/`, nested parentheses, %,
  px, rem/em at the root size, vw, unitless) into a plain length or the
  `calc(P% + Npx)` form the property parsers read; `var()` substitution
  keeps token boundaries, so minified `font:var(--w)var(--size)` cannot
  glue into one token.  `min()`/`max()`/`clamp()` of same-unit arguments
  fold the same way, `light-dark(a, b)` becomes `a` (the browser is always
  light; Arch wiki's content box was black), and the `font` shorthand
  accepts spaces around its size/line-height slash (Svelte's
  `500 3.6rem / 1.2 ...`; numeric weight 600+ is bold there too).  A rule that uses or defines a custom property some
  non-root rule also defines (`BR_VAR_SCOPED`) keeps its raw block and is
  re-expanded per element in `br_style_for()` against the definitions of
  the element's own matched rules (`css_env_build()`; Infima's `.col--3`
  sets `--ifm-col-width`, `.col[class*=col--]` uses it).  Rules that
  reference a custom property also keep their raw block, so a runtime
  `style.setProperty` on `:root`/`html`/`body` (Pankow's border-radius
  slider) updates the document-wide variable table, re-expands those rules
  in place (`css_refresh_rules_for_var()`) and invalidates the style cache.  The flex shorthand
  and `flex-basis` map a definite basis onto the item width, and flex items
  are clamped by `min-width`/`max-width` (a capped growing item leaves its
  space to the others).  A single-line flex row takes its container's
  definite height (`lay.cb_h`), and `align-items: stretch` items without a
  height grow to the line (`flex_stretch_h[]`, set by the measure pass:
  before the item is laid out when the height is definite, else once the
  line is known); `align-items` parses `flex-start`/`start`/`baseline` as 3,
  separate from stretch (0).  A row with explicit `justify-content` or
  `align-items` uses the flex formatting context even for a single plain
  inline child (`inline-flex` avatar circles centre their initials), and
  flex items with an inline display are blockified; a `max-height` clamps
  the content height (`lay.cb_h`) that
  percentage-height children see, so tagesschau's header event box does not
  hand its flex button the page height.  `flex-direction: row-reverse` (also from the
  `flex-flow` shorthand, `br_style.flex_rev`) reverses each line's items and
  swaps start/end packing (Spiegel's hero figure is first in the markup and
  sits on the right); `column-reverse` is laid out as a column.
  `flex-direction: column` is
  `layout_flex_column()`: items stack with the gap, `justify-content`
  shares out the free height of the container's measured box in the draw
  pass, and `start`/`center`/`end` items shrink to their content width (a
  login form's button, a centred logo).  Absolute/fixed children of a flex
  container are out of flow (`layout_out_of_flow()`, shared with block
  layout), not items.  An empty in-flow flex item with no box of its own
  (`flex_empty_box()`: no width/min-width/height/background/border/padding/
  margin and only out-of-flow or empty children) takes zero width instead
  of the 8 px minimum, so Pankow's external SaveIndicator wrapper stays in
  the row and its absolutely positioned icon anchors to the button's right
  edge.  `justify-content: space-*` makes a row of even two
  plain inline items.  A box placed by `bottom` without a height uses its
  measured height, and a fixed box without `left`/`right` keeps its static
  x.  The page layout spans the full viewport (`page_gutter` is 0: the
  browser paints no page scrollbar and Chrome's overlay scrollbars consume
  no layout width), with `body`'s UA 8 px margin, so `body { margin: 0 }`
  starts at the canvas edge.  Every new box context resets `line_left` with
  `line_x`; a stale one made `flush_line()` emit an empty line and pushed
  later flex items, grid columns and table cells down 2 px.
  Flex rows account for vertical margins in their line height and
  cross-axis centring, keep a visible-overflow item's automatic
  `min-width:auto` at its min-content width (`flex_auto_min_w()`: Tagesschau's
  nav main column keeps its wordmark while the 100%-wide subnav shrinks),
  and treat an inline `<svg>` item as replaced content sized from its
  viewBox (the eye icon in Pankow's password reveal button).
  **Chrome layout parity**: UA heading sizes and vertical margins are
  em-relative (`h1` 2em .. `h6` 0.67em, `p`/`h*`/`ul`/`ol`/`blockquote`
  margins in em); adjoining block margins collapse, including parent/first
  and parent/last-child chains through border/padding-free wrappers
  (`block_outer_margins()` / `collapse_vmargin()`), with the absorbed
  margins suppressed on the inner child.  Line heights keep their exact
  fractional value in hundredths (`lay.line_frac`, `style_line_h100()`) and
  inline text is offset by its half-leading (`run_half_lead()`), so long
  code blocks and line-height:1.4 sidebar lists match the browser's line
  positions; explicit line-height below the font's normal height is no
  longer clamped.  `ufont` applies GPOS `kern` PairPos lookups (format 1/2
  and extension lookups) in the UTF-8 width and draw paths
  (`ufont_ttf_kerning_cp()`), and `face_text_width` adds a small 4 px wrap
  slack to absorb the remaining integer-run rounding (`emit_word()`).
  Inline boxes include horizontal padding/border in the line, paint their
  per-line background/border fragments before the text (`flush_line()`),
  and report padded boxes (`inline_box_add()`), which gives Pankow's inline
  code chips their grey rounded background and measure.  `BR_DECLS` is 128
  so long Pankow component rules keep all declarations.  Tables iterate
  rows through `thead`/`tbody`/`tfoot` and measure columns across every
  section; `colspan` and cell vertical alignment use the measured row/cell
  heights, and every cell stretches to the row height with its content
  vertically centred (a row whose inline code chip is 1 px taller no
  longer leaves a stepped border on its shorter cell).  A `<hr>` is a normal
  block with the UA border/margins, not a
  fixed 8 px line, so Pankow's `border:0;border-top:1px ...` dividers match.
  Form controls get the UA 13 px system font unless author CSS sets or
  inherits it (`font-family:inherit`/`font: inherit` are handled), text
  inputs use Chrome's intrinsic width/line-height height, and flex/grid
  item form controls record their measured `block_h` so alignment is
  stable (`default_input_content_width()`, `control_line_height()`).
  `hsl()`/`hsla()`, basic `color-mix(in srgb, colour, transparent N%)`
  backgrounds, `color: inherit`, background alpha, in-flow element opacity
  groups, empty absolutely-positioned `::before`/`::after` boxes, custom
  author checkbox/radio/popover/range styling and per-side rounded border
  colours (`draw_round_border_sides()`, the Pankow spinner arc) are
  supported.  UA `pre`/`code` reset to the built-in mono face; generic
  `pre` uses a 1.38 line-height like Chrome's monospace while
  `.code-block code`'s `line-height:1.5` overrides it.
  **Web fonts**: `scan_font_faces()` registers every `@font-face` as one
  entry per (family, `font-weight` value or variable-font range,
  `font-style`) in a 16-entry table (`BR_MAX_FACES`, `struct br_font_def`);
  a later rule with the same triple replaces the URL.  From the `src` list
  it takes the first two `url()`s whose `format()` hint (or, without one,
  the extension) is TrueType/OpenType, WOFF 1.0 or WOFF 2.0, so the usual
  `woff2, ttf` pair loads the smaller WOFF2 and keeps the TTF for the case
  where the WOFF2 cannot be fetched or decoded (a face that fails to open
  tries the second entry); `local()`, EOT, SVG and `data:` entries are
  skipped; a face whose `unicode-range` does not cover
  ASCII is dropped (Google Fonts lists the cyrillic/greek/latin-ext subsets
  of one family/weight before the latin one).  `font-family` and the
  `font` shorthand store the family's first entry id in
  `br_style.font_face` and mark the family used.  `load_font_faces()` runs
  after the sheets are parsed and before layout, fetches only used
  families (regular first, then bold, italic, the rest, so a full arena
  drops the rarest variants), unwraps WOFF/WOFF2 and opens each face; it then
  fills `font_pick[family][bold*2+italic]` with the face CSS font matching
  picks (style first, then the nearest weight, heavier for bold), which
  `style_face()`/`run_face()` read at layout.  A family without a loaded
  face uses the built-in set.  Local paths are read directly; remote fonts
  go through a fetch helper (a non-2xx answer is refused) and are cached
  for the boot as `/share/bfont-<hash>` (8 files).  Every outcome is logged
  as `[font] loaded|skipped|failed`.  `FontFace` and `document.fonts`
  exist in the prelude (a set that accepts faces, `ready`/`load` resolve at
  once, `check` is true), but a script-built face is not rendered.  The
  compatibility
  ladder is `testdata/browser/compat/`
  (`make compat-serve`); pages 010–084 and 030a pass (036a needs the
  POST echo server).  A closed `<details>` hides its content; a click on
  its `<summary>` toggles `open` (tagesschau's hamburger menu), and
  `<video>` gets a placeholder box.  Inline `<svg>` is rendered by `svg_raster.c/h`
  (freestanding, host test `make test-svg`): every path command including
  curves and elliptical arcs, `rect`/`circle`/`ellipse`/`line`/`polyline`/
  `polygon`, `<g>`/`<a>`/nested `<svg>`/`<use>` of a `<symbol>`, `transform`
  lists, viewBox + `preserveAspectRatio`, nonzero/even-odd fill, strokes,
  `opacity`/`fill-opacity`, `currentColor`, and a gradient `url(#id)` painted
  as the average of its stops.  Coverage is antialiased (4 vertical
  subsamples, exact horizontal spans) into an RGB565 + alpha layer that is
  cached per node and size (`SVG_CACHE_PIXELS`, page heap, dropped before
  `heap_reset()`) and blitted on repaint; `<text>` is drawn on top each
  frame.  SVG paint is its own inherited style state (`fill_mode`/`fill`/
  `stroke_mode`/`stroke`/`stroke_w`, `BR_PAINT_*`): CSS `fill`/`stroke` on an
  HTML element no longer paint its background or border, and
  `getComputedStyle` exposes `fill`/`stroke`.  `line-height` in `rem` is an
  absolute length, and an `inline-flex` box with only inline content stays in
  the text line.  Up to `BR_MAX_DEFERRED` (256) absolute/fixed boxes are
  painted after the flow; past that a box is painted in place against its
  containing block.  Painting a deferred box appends its subtree's own
  positioned boxes; `paint_deferred_list()` sorts and paints those right
  after it when it is a stacking context (z-index, opacity, transform), so
  tagesschau.de's absolute teaser images inside a `z-index: 1` picture stay
  below the `z-index: 121` fixed header when scrolled; children with a
  z-index of a non-context box are re-sorted into the top-level list.  An
  inline-level relative/sticky box with a z-index stays in its line instead
  of becoming a stacked block (BBC's `* { z-index: 3000 }` nav turned every
  inline-block `<li>` into its own row).  A row of inline-blocks
  (`layout_inline_blocks()`) is centred/right-aligned by the container's
  `text-align` when it fits one line, and `intrinsic_width()` counts the
  row's 8 px per-box slack and 4 px gaps, so a shrink-to-fit parent no
  longer wraps its last item.  A page with author CSS (`doc.nrules > 0`
  once the sheets are parsed) gets a normal browser's canvas:
  `page_theme_set(1)` makes the default text black, the canvas white, links
  blue and `<pre>` light grey (`br_set_theme()` feeds the cascade's UA
  defaults), because its stylesheet assumes that default (BBC paints dark
  text and a white header over a body without a colour).  A page without
  CSS, plain text, images and `about:home` keep `ngui_theme_dark` (dark
  page, light text, `theme.panel` for `<pre>`).  The `html`/`body`
  background fills the whole page canvas, so a site's page has no side
  gutters of another colour.  Grids nest: `layout_grid()` keeps its item,
  area and occupancy tables in one heap block per nesting level
  (`grid_states[]`, `GRID_NEST` 8, dropped with the page heap); they were
  static, and a grid inside a grid item overwrote its parent's items (BBC's
  24-column card in a 24-column section).  `grid-auto-flow: column`
  without a column template (Tailwind's `grid-flow-col auto-cols-fr`,
  heise's teaser rows) gives each item an equal implicit column in one
  row.  An inline `<svg>` with a percentage height resolves it against
  the containing block's definite height (`svg_cb_h`) and derives its
  width from the viewBox (a block `<svg>` box is that size, not the
  line), and an SVG decoded as an image keeps its
  intrinsic size as `native_w/h` even when rasterised at a box size (a
  placeholder decoded for its box kept the attribute height under
  `max-width: 100%` and covered heise's teasers).  `browser.c`
  opens at 1100x700 (960x640 and 780x540 fallbacks on smaller screens), the
  layout/render, URL bar, history, status bar and inline `<img>` decoding.
  **Media playback (`<audio>`)** is the player engine in
  `user/apps/browser/browser_audio.c` plus the glue in `browser.c`: it decodes
  WAV/MP3 through the shared `user/lib/audio/afile.c` decoder (`play`'s, with
  its MP3 seek index), owns the kernel PCM stream while a track plays and
  pumps from the browser loop, so `SYS_AUDIO_WRITE` never blocks the UI (it
  asks `SYS_AUDIO_INFO` how much of the ring is queued and decodes only while
  there is room). The device opens at the file's own rate on play and closes
  on pause/stop/end, so a terminal `play` can take it between tracks; another
  owner shows "Audio device busy". An `<audio>` with `controls` or `autoplay`
  is a 34 px block box (at most 420 px wide; without either attribute it is
  audio-only and takes no space) with a play/pause button, the format and
  `m:ss / m:ss`, and a progress bar; a click on the button toggles and a
  click on the bar seeks. While a visible track plays, the idle path repaints
  only the player box every 250 ms (and the page back buffer with it)
  instead of re-rendering the page. A `<source src>` child is used when the
  element has no `src`. Navigating to an `.mp3`/`.wav` URL (or a response
  whose type is `audio/*`) opens a small synthesized player page
  (`<audio controls autoplay src=...>`, the file name as title); the engine
  then fetches the track itself (12 MB cap, through the download helper: no
  gzip, `/share` body file removed after the read -- the helper's `FETCH_MAX`
  is 16 MB and its body buffer is sized per request now). Scripts get the
  media API on `<audio>`: `play()` (a resolved Promise; a failure fires
  `error` and names the reason in the status bar), `pause()`, `load()`,
  `canPlayType()` ("maybe" for MPEG/WAV), `paused`, `ended`, `currentTime`
  (get/set), `duration`, `volume` (per-element sample scaling), `muted`,
  `readyState`, and `loadedmetadata`/`durationchange`/`canplay`/`play`/
  `pause`/`ended`/`timeupdate` events; a changed `src` stops the track, and
  `new Audio(url)` works. One stream at a time: playing another element
  replaces the track, and `<video>` stays a placeholder with no playback.
  `make test-browser-audio` runs the engine over a fake PCM ring on the host,
  and `linux/audio.c` gives `browser-linux` an SDL3 stream for the same
  syscalls.
  A dotted input without a scheme that is not a known local file extension
  (`cloudron.io`) is treated as a hostname and skips the local-file stat;
  it is tried as `https://` first (skipping the usual http -> https redirect
  connection) and retried once over `http://` when the https connection is
  refused, reset, times out or fails the TLS handshake (the history entry is
  replaced, not duplicated).  Address-bar input that is none of those (a
  phrase, or a single word without a dot) is a search term and goes to
  `https://marginalia-search.com/search?query=` (Marginalia Search: an
  independent index with a server-rendered results page, so no JavaScript
  is needed and there is no account; DuckDuckGo's `/html/` page answers
  well from home connections but its bot check CAPTCHAs shared addresses,
  and `duckduckgo.com/?q=` only fetches its results with JavaScript).  The
  query is percent-encoded by `form_url_append()`.  A
  local file name still wins over the search, and a `host:port` pair such as
  `localhost:8080` still navigates.  `uhttp` drops a connection it redirects away
  from without a TLS close_notify, and keeps it for a same-origin redirect
  with a small length-delimited body.
  Origin-level redirects are remembered per process and in `/share/borigins`,
  so later visits to a bare domain go straight to its canonical scheme/host.
  Remote stylesheets are cached under `/share/bcss-*` for the current boot, so
  a reload or a fresh browser launch does not fetch the same CSS sheets again.
  **Visit history and URL-bar autocomplete**: every page that finishes
  loading (not `about:`, URLs under 512 bytes) is recorded in a 128-entry
  BSS table (`hist_tab`: URL, title, visit count, stamp; the page heap is
  reset per navigation, so it cannot live there).  The stamp is a counter
  carried in the file (max + 1 per visit), so it orders visits across
  windows and reboots without a wall clock; a full table evicts the lowest
  stamp.  The boot's windows share `/share/bhist`, rewritten on every visit
  after merging the current file in (max visits, newest title), and
  `persist_tick()` copies it to `/data/BHIST.DAT` (8.3, plaintext
  `NBHIST1\n` then `<visits> <stamp> <url>\t<title>\n`); startup reads
  `/share` first, else `/data`.  Ctrl+L focuses the address bar with its
  whole URL selected (again while it has the focus), so typing replaces
  it.  While the address bar has the focus a
  dropdown lists up to six entries: an empty bar shows the top sites, typing
  ranks prefixes of the URL (also without scheme or `www.`) over URL and
  then title substrings, plus visits and recency.  Typing at the end also
  completes inline to the next `/` of the best prefix match, selected, and
  Enter on that text opens the URL it came from (scheme included).
  Up/Down preview a row in the bar, Delete forgets the highlighted row,
  Esc closes the list (and drops the completion), a click opens a row.
  The in-session back/forward stack (`history[]`, 16 entries) is separate.
  **Downloads**: right-clicking the page opens an in-window context menu
  (`ngui.right_pressed`): over an `<img>` or a CSS `background-image` it
  offers *Save image*, over a link *Save link*, and anywhere *Save page*
  (not for `about:` URLs).  `dl_queue()` puts one job in a 24-entry static
  list; a dedicated fifth `curl __serve` helper outside `fetch_workers`
  fetches it, so a navigation that cancels the page's image workers does not
  cancel the download.  The request line is `<seq> <cap> DL <url>`; the
  helper skips gzip, reads the body in 16 KB slices and writes
  `/share/bf...prog` (`seq`, bytes received, Content-Length or 0) at most
  every 100 ms.  When `/data` is mounted the browser copies the body to
  `/data/DOWNLOAD`, else `/share/DOWNLOAD`, with a FAT-safe 8.3 name from
  the URL basename (MIME-type extension when there is none, `~N` collision
  suffixes), then drops the helper files.  The body cap is the helper's
  4 MB.  The toolbar's download button opens a panel with the newest twelve
  jobs: live percentage/progress bar for the active one, size for a finished
  file, error text for a failure, and a *Clear* action for completed
  entries.  The icon carries a progress bar while a job runs and an accent
  dot for unseen completions.  The list is `/share/bdownloads` plus
  `/data/BDOWN.DAT` (8.3, plaintext `NBDL1\n` then
  `state\nsize\nname\npath\n`), so history survives a reload/reboot; the
  panel reads `/share` first, else `/data`.  One download runs at a time
  (the extra helper keeps the page pool intact) and it continues while the
  page scrolls, a new page loads or the window loses focus.
  Images are prefetched up to four at a time and only when their measured
  position is within the viewport plus 160 px; deferred images are loaded as
  the page scrolls.  Network work runs in up to `FETCH_WORKERS` (four)
  headless `curl __serve` helper processes (`ucmd_curl.c`), each with its own
  `/share/bf<session>_<slot>*` files (`session` comes from the browser pid, so
  two browser windows cannot collide).  The browser
  starts jobs, harvests completed ones from its main loop and decodes them,
  so text and scrolling stay responsive while several TCP/TLS connections are
  in flight.  Stylesheet and external-script bodies are downloaded in parallel
  but parsed/executed in document order; one above-fold image starts downloading
  before the script phase so it overlaps the script fetches and execution.
  Each helper keeps its own
  TCP/TLS connection (TLS stays per-process).  Idle helpers stay warm across
  navigations, so a same-origin load reuses the TCP/TLS connection and a
  cross-origin job just drops the old one in `uhttp_open`; only busy helpers
  are killed when the page changes.  Each worker remembers the origin its
  connection is open to (`fetch_worker.origin`, from the request URL or the
  final URL after a redirect), and `fetch_worker_alloc(url)` prefers an idle
  worker already connected to the job's origin, then a cold one, then any;
  the pre-script image/preload batch leaves the page's own warm connection
  for the stylesheets and scripts that follow (`fetch_keep_page_conn`).
  Used `@font-face` files are downloaded on all helpers in parallel before
  they are opened (`font_prefetch()`).  A synchronous foreground fetch (the page,
  a module, a script's `fetch()`/XHR) that finds every helper busy takes
  the newest image job's helper (`fetch_worker_alloc_fg()`; the image node
  is re-armed and loads later) instead of failing with "network busy".  The helpers' DNS/TLS log lines (and the
  browser's own `[js]` lines, since `u_tty_create()` rebinds its output) go to
  a private 4 KB tty that nobody renders; the browser drains and discards it
  from every poll loop (`fetch_tty_drain`), because a full tty ring blocks its
  writers, and `tty_write` drops rather than sleeps when the ring's owner
  writes to its own full ring.  Helpers also exit after
  ten idle seconds, and the browser stops them at once when its window loses
  focus, so raw commands can acquire the NIC.  A page fetch that fails with a
  DNS error is torn down and tried once more after half a second.  The helper
  sends `Accept-Encoding: gzip`; the browser inflates a complete body
  with the whole-buffer `inflate_gzip_mem()` and falls back to the
  streaming inflater (with a progress hook that pumps the UI) only for a
  truncated body or one over the cap, where it keeps the decoded prefix.  While loading, the status bar reports
  the page fetch (headers and first-byte milliseconds); when the load is
  done it shows `Loaded in N ms: page P (headers H), parse, css C (net X),
  paint, js J (net Y)` for 12 s (and prints it as a `[load]` line), the
  phase breakdown to read before optimizing a page; `net` is the time the
  phase spent waiting for fetch helpers (`prof_wait_ms`).  QuickJS
  is compiled `-O1` (`QJS_CFLAGS`): faster than `-Os` and `-O2` on the
  store's scripts and ~170 KB smaller than `-O2`.  Page, CSS and
  image buffers come from the ring-3 libc heap; so does the DOM: a node
  arena sized per page by `br_parse()` (two nodes per tag plus 8192 for
  script-built nodes, at least `BR_NODES_MIN` 8192, at most `BR_MAX_NODES`
  32768, 320 bytes a node; a page that comes within 2048 nodes of the cap
  is parsed a second time with layout-irrelevant whitespace runs dropped,
  `ws_ignorable()`; `br_create_element()`/`br_create_text()` grow the arena
  on demand up to `BR_MAX_NODES`, so a menu or SPA route that builds nodes
  after parse does not get a null element), 2 MB of text, 4 MB of attributes and `BR_MAX_RULES`
  (32768) rules whose declarations live in one `BR_DECL_POOL` (196608)
  pool, stored once per selector list.  The ~62 bytes of per-node layout
  tables in `browser.c` (`node_tables_alloc()`: boxes, block heights, list
  markers, paint state) are page-heap too, which took ~1 MB out of the
  browser's BSS (the ELF image window is 4 MB).  Page bodies are capped at
  2 MB (the buffer is trimmed to the body after the fetch; it lives with
  the page because inline scripts point into it) and CSS sheets at 832 KB, 24 sheets (`BR_MAX_SHEETS`); `<link>`s
  that are `alternate`, `disabled` or whose `media` does not match are
  skipped, and a full rule table is logged as `[css] rule table full`.  Each image gets
  an `img_estimate()`-sized decode arena, freed as soon as the scaled bitmap
  exists.  Decoding reuses one scratch arena per page (`decode_arena_get`;
  above 8 MB it is released after its image), because a per-image
  malloc/free fragmented the first-fit heap until a page of 200 icons ran
  out of memory.  A background image is scaled to cover its laid-out box
  (an icon is decoded at 56 px, not 1000), and up to 256 bitmaps within a
  4 M-pixel budget (`BR_IMG_PIXEL_BUDGET`; 1 MB files / 8 MP decodes) are
  kept until the page heap is reset.  Background images load lazily like
  `<img>` (measure-pass `block_top[]` against the scroll position), an
  image job holds a fetch helper for at most `BR_IMG_JOB_TIMEOUT_MS` (30 s),
  in-flight nodes are marked `-3` so rescans skip them, and a script that
  sets `style`/`class`/`src` later (Angular `ng-style`) re-arms a node the
  first scan had marked empty; DOM changes from scripts trigger a rescan.
  Rounded boxes paint their background image inside the corner arcs.
  Images with a CSS/attribute box decode at those bounds:
  `img_options.max_w/h` lets the JPEG decoder choose a 1/2, 1/4 or 1/8
  scaled IDCT (Loeffler/IGJ 4x4/2x2/1x1) instead of decoding full size and
  then box-filtering to the 1000 px layout cap.  For remote `<img>` the warm
  `curl __serve` helper does that decode (the request carries
  `D <max_w> <max_h>` and the bitmap arrives as `/share/bf...px`), so the UI
  thread only reads and copies it; local files and backgrounds still decode
  in-process.  `<img>` uses its
  CSS/attribute width/height (or the parent layout box for
  `max-width:100%`), backgrounds use their box, so a 1200x800 photo painted
  at 400x267 decodes at roughly 600x400 and is scaled once.  A per-image
  display-size bitmap (`br_image.disp`) is built lazily from the capped
  source and `img_draw`'s 1:1 opaque-copy and integer-alpha paths make later
  paints memcpy.  Image-driven repaints are coalesced to 100 ms;
  helper-decoded `<img>` jobs only copy their px file, while local and
  background jobs decode in a 40 ms batch per main-loop pass, so a page
  no longer does a full layout+paint per image; a background decode keeps
  the measured layout (only `page_cache_valid` is cleared) and a decode
  below the fold does not invalidate the screen.  At batch end the status
  line and `/share/IMGSTAT` report wall, net (TLS), io, dec, scale, paint
  and reflow totals plus one line per image.
  Navigation calls `heap_reset()` and unmaps the whole
  arena, so a large image no longer reserves a fixed 24 MB.  `<script>`
  blocks are collected by `browser_html.c`; inline bodies run directly and
  `<script src>` bodies are fetched through the same local/network path as
  pages and CSS (4 MB cap) and run through the vendored QuickJS
  engine (`third_party/quickjs/`, 2026-06-04, ES2025: classes, arrow
  functions, `let`/`const`, template literals, destructuring, spread,
  async/await, Promise, Map/Set, BigInt, optional chaining; linked only
  into `browser.elf`), in the order a browser uses (`run_page_scripts()`,
  `script_order[]`): parser-blocking classic scripts while
  `document.readyState` is `"loading"`, then `defer` and module scripts
  (`"interactive"`), then `async` ones (`BR_SCRIPT_DEFER/ASYNC` from the
  tag); then `DOMContentLoaded` on `document`, `"complete"`, and
  `load`/`pageshow` on `window`, each state change with a
  `readystatechange` (`js_browser_set_ready_state()`,
  `js_browser_document_event()`).  The DOM is complete before the first
  script, so only the relative order matters.  `<script type="importmap">`
  (`BR_SCRIPT_IMPORTMAP`) is applied before any module resolves:
  `js_browser_importmap()` keeps `imports` and `scopes` as (scope, key,
  value) triples with URL-like keys/values pre-resolved, and
  `module_resolve()` takes an exact key or the longest `/`-ending prefix
  (GitHub imports `"react"` that way); a local page's `file:///` module
  URLs are read as paths.  Up to 96 scripts (`BR_MAX_SCRIPTS`); their URLs
  live in the page heap.  `js_mu.c/h` keeps the MuJS-style value-stack API
  the DOM layer was written against (C functions see `this` at index 0,
  userdata has/put/delete hooks become QuickJS exotic-class methods with a
  backing object for expandos, `js_try`/`js_typeerror` longjmp to the
  innermost try or C-function boundary, `js_ref` registry keys), so
  `js_browser.c/h` is unchanged in structure.  Outermost engine entries run
  on a private 1 MB stack from the page heap (`mu_stack_call`; the ring-3
  stack is 128 KB and QuickJS recurses on the C stack per call), Promise
  jobs run after each script/timer/event (never while a script is still
  on the stack), and every C function has QuickJS's constructor bit so
  `new Event(...)`/`new CustomEvent(...)` work.  `js_browser.c/h` is the
  DOM layer on top: one interned userdata wrapper per node, inheriting
  from `Object.prototype` (Angular calls `node.toString()`), (so `===` and library expando caches work) with
  `getAttribute`/`setAttribute`/`hasAttribute`, `appendChild`/
  `insertBefore`/`removeChild`/`replaceChild`/`cloneNode`/`remove`,
  `querySelector(All)`/`getElementsByTagName`/`getElementsByClassName`,
  `classList` (including `toggle`'s force argument), `dataset` (`in` is
  true only for an existing `data-*` attribute), inline
  `style` (`cssText`, property get/set and `getPropertyValue`/
  `setProperty`/`removeProperty`), `innerHTML` (fragment parser in
  `browser_html.c`), `textContent`/`nodeValue`, child/sibling/parent
  traversal, `matches`, `getBoundingClientRect` and `getClientRects` (a
  real rect, or an empty list for unrendered nodes; block/table/
  absolute/image boxes; an inline span, or an inline-block that stays in
  the text line, is the union of its placed line runs, built in
  `flush_line()` from each run's owning box, one line-box tall per line;
  the box also makes it a click target).  `<a>` elements expose
  the DOM URL components (`href`/`protocol`/`host`/`hostname`/`port`/
  `pathname`/`search`/`hash`/`origin`) resolved against the page URL.
  `document` exposes `createElement`/`createTextNode`/`createComment`/
  `createDocumentFragment`/`createAttribute`, `documentElement`/`body`/
  `head`, `readyState`, `currentScript` (set by the browser before each
  classic script from `br_script.node`; null for modules) and the live
  `scripts`/`images`/`forms`/`links`/`embeds` collections; `<template>`
  is inert (`BR_TAG_TEMPLATE`, display none) and the prelude moves a
  parsed template's children into its `content` fragment before any page
  script runs (Alpine's `x-for`/`x-if`/`x-teleport` clone it); `parentNode`
  of a child of node 0 (the tree root is the `<html>` element itself when
  the page starts with one) is that element, not null (`node_parent_idx`),
  which jQuery/Sizzle need to remove their probe elements; `navigator`, `history`, `matchMedia`,
  `getComputedStyle`, `setTimeout`/`setInterval`/`clearTimeout` and
  `requestAnimationFrame` exist, and due timers run from
  `js_browser_tick()` in the browser loop.  A local page (a bare path
  internally) is a `file://` URL to scripts (`location.href`, `String(
  location)`, `document.URL`), so `new URL(location.href)` parses, and a
  `#fragment` change on it stays on the page.  `location` carries the split
  protocol/host/hostname/port/pathname/search/hash/origin fields as live
  getters, and `document.URL`/`baseURI` follow the current URL, so
  Angular-style URL code works.  `history.pushState`/`replaceState` resolve
  same-origin URLs against the live location, update `page_url`, the address
  bar and the session-history entry without loading, and keep per-entry
  state; `history.state`/`length` and `back`/`forward`/`go` work through the
  browser's history stack, and same-document traversal fires `popstate` with
  the restored state (plus `hashchange` when the fragment changed).
  `navigator.clipboard` (`writeText`/`readText`, `write`/`read` with
  `ClipboardItem`) and `document.execCommand("copy"|"cut"|"paste")` use a
  browser-local 64 KB clipboard buffer; `<input>`/`<textarea>` implement
  `select()`, `setSelectionRange()`, `selectionStart`/`selectionEnd`/
  `selectionDirection` and `setRangeText()` for copy scripts.  jQuery 1.11,
  Bootstrap 3.2 tooltips and
  AngularJS 1.3 with ngRoute/ngSanitize run the Cloudron app store
  (`cloudron.io/store/`: hero carousel, 26 sections, 308 cards from a
  666 KB inline catalogue and an ES2015 controller).  `element.click()`
  dispatches a bubbling, cancelable `click` before the default action.
  A state is created after `heap_start()`, shared by the page's scripts and
  freed before `heap_reset()`.  `js_setlimit()` gives every script, timer
  and event a 20 s wall-clock budget (QuickJS's interrupt handler), so a
  runaway loop raises `InternalError: interrupted` instead of freezing the
  browser; errors are reported as `Name: message` plus the stack.  Math, Date and JSON come from the engine plus the
  libc math/time layers.  The parsed page is painted before scripts are
  fetched and run, and remote `<script src>` bodies are cached under
  `/share/bjs-*` for the current boot.  Classic scripts run sloppy by
  default (`"use strict"` and private class fields work).
  `<script type="module">` runs as an ES module (`js_browser_run_module`,
  `js_ploadmodule`): QuickJS's module loader resolves each specifier to an
  absolute URL (module name = URL, so every module is evaluated once) and
  loads it synchronously through `host.load_script` (the boot script cache,
  else one blocking helper fetch with input pumping off, since the loader
  runs inside JavaScript); `import()` and `import.meta.url` work, `nomodule`
  scripts are skipped, and the page's `<link rel="modulepreload">` targets
  are downloaded on all helpers in parallel into the script cache before any
  script runs.  The 20 s budget restarts after every blocking fetch, so it
  measures script time, not the network.  Unhandled promise rejections are
  reported (`JS_SetHostPromiseRejectionTracker`), as Vite apps boot from an
  async IIFE; like a browser, a rejection is held until the end of the job
  run (the microtask checkpoint, `mu_do_jobs`) and reported only if no
  handler was attached by then (`Promise.reject(e).then(f).catch(g)` used
  to print "Uncaught").  `js_prelude.js` (embedded by `js_prelude.S`, run once per
  state before the page's scripts; the build embeds
  `build/user/apps/browser/js_prelude.min.js`, which the host tool
  `tools/jsstrip.c` makes by dropping comments, indentation and the blanks
  that do not separate two tokens -- ~4 KB of gzip in the rootfs pack, with
  names and line breaks kept) implements the Web APIs in JavaScript on
  three C primitives (`__nb_http`, `__nb_storage`, `__nb_resolve`):
  an en-US-only `Intl` (QuickJS has none; the Cloudron dashboard's date
  helpers threw `'Intl' is not defined`): `DateTimeFormat` (fields,
  `dateStyle`/`timeStyle`, `formatToParts`, always UTC, which is also
  `resolvedOptions().timeZone`), `NumberFormat` (decimal/percent/currency/
  unit, compact, significant digits, sign display), `RelativeTimeFormat`,
  `DurationFormat`, `DisplayNames` (a small language/region table),
  `Collator`, `PluralRules`, `ListFormat` and a stub `Locale`; it also
  replaces `Date.prototype.toLocale*String`, `Number.prototype.
  toLocaleString` and `String.prototype.localeCompare` (ICU-like: case- and
  accent-blind first, whitespace < punctuation < digits < letters);
  constraint validation (`checkValidity`/`reportValidity`/`validity`/
  `setCustomValidity` on controls and forms: required, min/maxlength,
  pattern, email/url syntax, number min/max; `reportValidity` shows no
  bubble; the dashboard's domain dialog calls it on every input),
  `fetch`/`Request`/`Response`/`Headers`, `XMLHttpRequest`, `URL`/
  `URLSearchParams`, `TextEncoder`/`TextDecoder`, `btoa`/`atob`, binary-
  chunk `Blob`/`File` (typed-array parts, byte-accurate `size`, `slice`,
  `arrayBuffer`/`text`), `FormData` (urlencoded only), `AbortController`,
  `localStorage`/`sessionStorage` (a Proxy, so `localStorage.token = x`
  works), `crypto.getRandomValues`/`randomUUID`/`subtle.digest("SHA-256")`
  (PKCE; `queueMicrotask` uses the engine's Promise captured at startup,
  because core-js swaps in a Promise polyfill that schedules through
  `queueMicrotask`, and `PromiseRejectionEvent` exists so it keeps the
  native one), `performance` with a page-relative `now()`, `timeOrigin`,
  `timing.navigationStart`, User Timing (`mark`/`measure`/`clearMarks`/
  `clearMeasures`, `getEntries*()`; no resource or navigation entries) and
  an inert `PerformanceObserver`, the `CSS` namespace (`CSS.escape`, and
  `CSS.supports` answering like the cascade's `@supports`), `NodeFilter` and `document.createNodeIterator` (a document-
  order snapshot that skips nodes removed meanwhile; DOMPurify), real
  accessors on the shared node prototype for `nodeName`/`nodeType`/
  `parentNode`/`nextSibling`/`childNodes`/`attributes` and the
  `cloneNode`/`remove`/`removeAttributeNode` methods (DOMPurify reads them
  with `getOwnPropertyDescriptor(Node.prototype, ...)`; a wrapper's own
  lookup still reaches the C hook first), inert `MutationObserver`/
  `ResizeObserver`, an
  `IntersectionObserver` backed by the layout/clip geometry
  (`host.visible_rect`): each target's box is intersected with the viewport
  or its root element and every overflow-hidden/scroll ancestor, within an
  optional rootMargin (px), and re-checked when a target is observed, when
  the page or an inner scroll container scrolls (`js_browser_scroll_changed`
  runs `__nb_io_check` from the tick) and after DOM mutations; entries are
  batched per observer, observation is capped at 400 per page, and
  `IntersectionObserverEntry` exists so the common polyfill keeps it, Custom Elements
  (`customElements.define/get/whenDefined/upgrade`: `HTMLElement` as a base
  constructor returns the element being upgraded with its prototype
  switched to the subclass, as the polyfills do; upgrades run on
  `createElement` and from a scan after any DOM change (`__nb_ce_scan`,
  called from the tick when `host.changed` fired), `connectedCallback` runs
  once the element is connected, `attributeChangedCallback` only for the
  observed attributes present at upgrade), script-created `<img>` elements
  that fire `load` once they have a `src` (preload-then-swap code),
  `DocumentType`/`Attr` classes, `document.dispatchEvent` and
  `window.dispatchEvent`,
  `instanceof`-able DOM classes (`HTMLElement`, `Node`, ...), and Element
  methods (`closest`, `append`/`prepend`/`before`/`after`, `replaceWith`,
  `insertAdjacentHTML`, `toggleAttribute`, `*AttributeNS`, `hasAttributes`,
  `isEqualNode`, `<dialog>` `show`/`showModal`/`close`) on the node
  wrappers' own prototype.  For feature probes it also has the element
  classes by tag (`HTMLDialogElement`, `HTMLDivElement`, ...), `Option`/
  `Audio`, `select.add()`/`selectedOptions`/`option.text`, a live
  `DOMTokenList` for `classList` (`__nb_tokens`, called by the C
  `classList` getter: `add(a, b)`, `replace`, `item`, `[i]`, iteration),
  a live `TreeWalker`, reflected `hidden`/`tabIndex`/`lang`/`dir`/
  `htmlFor`/..., `DOMRect`/`DOMPoint`/2D `DOMMatrix`, a `Range` and an
  empty `Selection`, `document.styleSheets`/`importNode`/
  `elementFromPoint`/`write`/`domain`/`firstElementChild` (and a synthetic
  `<head>` when the markup has none), `postMessage` to the window,
  `MessageChannel`/`BroadcastChannel` (asynchronous, this realm only),
  `WebSocket`/`EventSource` that fail like an unreachable server, a denied
  `Notification`, WHATWG streams (`ReadableStream` with readers, async
  iteration, `tee`/`pipeTo`/`pipeThrough`/`from`, `WritableStream`,
  `TransformStream`, `TextEncoderStream`/`TextDecoderStream`; unbounded
  queues, no byte streams; `Response.body` is a one-chunk stream and
  `TextDecoder` keeps a split UTF-8 sequence with `{stream: true}`), a live
  `attributes` NamedNodeMap (`__nb_attrs` over the C `__nb_rawattrs`
  snapshot; React empties an element with `for (l = el.attributes;
  l.length;) el.removeAttributeNode(l[0])`) with real
  `get/set/removeAttributeNode`, `template.content` that picks up children
  set later through `innerHTML` (Vue reuses one template), the common node
  accessors on `Node.prototype` (Svelte 5 calls the `firstChild` getter),
  `<base href>` for resolving page resources, and `NodeList`/`HTMLCollection` that accept the arrays
  the DOM returns (`Array.prototype.item`/`namedItem` stand in for their
  methods).  `querySelectorAll`/`getElementsBy*` return every match (a
  `BR_MAX_NODES` result buffer; the cap used to be 256), in document order:
  the selector is split once per query (`struct query_sel`), each element
  is first tested against the rightmost compound's tag (a custom-element
  name only against unknown-tag nodes with that raw name), leading
  class/id or leading `[attr]` presence, a selector that is only a tag or
  only `[attr]` needs no further test, and the walk follows the tree instead of testing every arena
  node for detachment.  Computed styles are cached per node and a DOM
  mutation no longer resets the whole cache: `br_set_attr`/
  `br_append_child`/`node_unlink`/... queue what changed (`br_doc.dirty`,
  256 entries, overflow = full reset) and the next cascade
  (`dirty_flush()`) drops only the affected nodes: the node's subtree, the
  later siblings' subtrees when a rule uses `+`/`~` or a forward
  structural pseudo-class, all siblings for `:nth-last-*`/`:last-of-type`/
  `:only-of-type`, and the whole document when any rule uses `:has()`
  (`br_doc.sel_flags`, set as the rules are parsed).  heise.de used to
  recascade the whole page after each of ~900 mutations.  The element
  cascade also tests the `::before`/`::after` rules that declare `content`
  (`br_rule.pe_content`; a per-element `var()` block counts) and, when none
  matches, marks both pseudo-elements absent in `pe_state`, so
  `br_pseudo()` runs its own cascade only for elements that can have one:
  Tailwind's `*, ::before, ::after { ... }` used to cost two extra full
  cascades per element (spiegel.de: 42,000 pseudo cascades, now 4).  Reflected
  `src`/`href`/`action` are absolute URLs and `attributes` is an iterable
  array.  Element classes share the wrappers' prototype (a patch to
  `Element.prototype` reaches every element) while the document,
  fragment and text classes get their own, so a polyfill can patch
  `Element.prototype.querySelector` and then `Document.prototype.
  querySelector` (GitHub's popover polyfill) without redefining one
  non-configurable property twice.  `document.currentScript` was one node
  off (the previous sibling) before.  A node wrapper resolves names through the C
  hook, then its own expandos (the backing object), then its real
  prototype chain with the wrapper as receiver (`js_mu.c`).  The exception
  is a name a prototype between the wrapper and the one it was created
  with (`mu_ud.proto0`) defines, i.e. a Custom Element subclass: its
  accessor wins over the hook for get, `in` and set, as a class accessor
  shadows HTMLElement's in a browser (heise's `<a-opt-in>` normalizes
  `type="YouTube"` to its vendor key `Youtube` in a `get type()`; the
  hook's reflected `type` made akwa.js throw "YouTube is not a defined
  vendor").  So prototype
  getters/setters see the element and a Custom Element upgrade's prototype
  takes effect; an accessor defined on the element itself (GitHub's
  Catalyst attribute properties) also runs with the element as `this`.
  Script and module bodies are read into one 4 MB scratch buffer per page
  (`script_scratch()`, used by `read_url()` while `read_url_scratch` is
  set) and run from exact-size copies, so GitHub's ~60 modules do not
  need a fresh contiguous 4 MB block each from the fragmenting first-fit
  heap (late lazy chunks used to fail with "out of memory").  `innerHTML`/`outerHTML` serialize the live tree (escaped
  text, raw `script`/`style` text, quoted attributes, no end tag for void
  elements; 2 MB cap).  Attribute values in the getAttribute list are
  entity-decoded (`&amp; &lt; &gt; &quot; &#39; &apos;` and ASCII numeric
  references), and text set through `innerHTML` is decoded like the page
  parser's.  `isConnected` is true when the top ancestor is a child of the
  document root.  HTML comments stay in the page tree as `display: none`
  nodes with `data`/`nodeValue` (and lower-case `#comment`/`#text`
  `nodeName`s): Svelte 5 hydrates Spiegel by walking the server markup's
  `<!--[-->`/`<!--]-->` markers with the native `firstChild`/`nextSibling`
  getters.  `indexedDB` exists, but `open()`/`deleteDatabase()` fail
  asynchronously with an `UnknownError`, like a browser with blocked
  storage.  An `<img>` with a `data:` source shares the bitmap of an
  identical source (Spiegel repeats 27 placeholder SVGs 286 times), and an
  SVG image with no drawable element is one transparent pixel at its
  intrinsic layout size, so lazy-load placeholders no longer exhaust
  `BR_MAX_IMAGES` or the pixel budget.  A `<script>` that a script creates
  and inserts runs once, like in a browser (`scripts_inserted()` after
  `appendChild`/`insertBefore`/`replaceChild`, which the prelude's
  `append`/`before`/... also use): inline code at once inside the call
  (`text`, `textContent`, raw-text `innerHTML`, or a text child added to
  an empty inserted script), an external or module one from the next tick
  after a blocking `host.load_script` fetch, with `currentScript` set and a
  `load`/`error` event on the element afterwards (`dyn_scripts[]`, 64
  queued).  Parser- and `innerHTML`-created scripts carry
  `BR_NODE_SCRIPT_DONE` and never run this way, and non-JavaScript `type`s
  (JSON, templates) are skipped.  The `innerHTML` fragment parser keeps
  `<script>`/`<style>` bodies as raw text up to their end tag (Google Tag
  Manager parses `<script>if(-1<x)...</script>` through a div), and
  `script.text`/`a.text`/`title.text` are `textContent`.  `document.cookie`
  reads and writes the helpers' shared jar (`/share/bcookies`,
  `host.cookie`): a script's consent cookie goes out with the next request
  (golem.de tests for cookies this way).  Reporting an error whose `stack`
  getter throws again (DoubleVerify's TracedError on theverge.com) is
  caught instead of reaching `mu_throw_value()`'s `abort()`.  The timer table holds 1024 timers and a tick runs up to
  32 due ones (heise's components each await `setTimeout(0)`).  fetch()/XHR are synchronous inside a Promise:
  `js_host_http` submits `X <method> <len> <ctype> <url>` to a helper and
  returns the status and body whatever the HTTP status (2 MB response,
  allocated at the body file's size unless it is compressed, then trimmed;
  256 KB request body, `JS_HTTP_POST_MAX`/`FETCH_POST_MAX`; heise's ad
  script POSTs 20 KB).  The page's request headers are written to the
  worker's `hdr` file and forwarded by the helper, and `Origin` (cross
  origin) plus `Referer` are added; Tidal's auth POST needs them.  Its
  `FileReader` (the MD5 hasher pool) and a `Worker` shim that acknowledges
  event-queue `init`/`clear`/`persist` messages are present, and a
  `tidal.com`-scoped WebCrypto subset answers the credential store's
  PBKDF2/AES-KW/AES-CTR calls with a reversible copy (not encryption);
  the real `subtle.digest("SHA-256")` is unchanged.  A `403`/`429`/`451`/
  `5xx` page load is shown as an `HTTP <status>` error page instead of
  parsing the site's challenge body; `404`/`410` bodies still render.
  Web Storage is stored in `/share/bls<origin-hash>`
  (local) and `/share/bss<pid>-<origin-hash>` (session, per window), read
  once per document up to 1 MB an origin (`JS_STORAGE_MAX`; heise keeps
  ~190 KB, and the old 32 KB read truncated the JSON, so every visit
  started with an empty store) into a buffer of the stored size (a
  `host.storage` size query; `file_size()` stats the file),
  outside the page heap that navigation resets.  The helpers share one
  jar, `/share/bcookies`: `h.jar` is attached before every request
  (`uhttp_init()` after a POST clears it, which made the request after the
  OIDC login POST go out cookie-less: "authorization request has
  expired"), and a helper saves by re-reading the file and replaying only
  its own request's cookie additions/changes/deletions (`jar_save()` in
  `ucmd_curl.c`), so parallel helpers cannot clobber each other.  When `/data` is mounted
  the browser also persists the helpers' cookie jar (`/share/bcookies` ->
  `/data/BCOOKIES.BIN`) and localStorage (every origin in one
  `/data/BSTORE.DAT`: `NBLS1\n` then `<origin>\n<len>\n<json>\n` records,
  1 MB cap for all origins together; the loads and the rewrite allocate
  the file sizes, not the cap) across reboots: `persist_restore()` seeds `/share` from disk
  at start (a store missing from `/share` is looked up on disk on first
  use, and a cleared store is kept as `{}` so it cannot reappear), and
  `persist_tick()` in the main loop writes back what changed at most every
  3 s (`PERSIST_MS`).  The helpers only touch `/share`.  Both files are
  plaintext bearer credentials, like `CHAT.CFG`; sessionStorage stays in
  RAM.  Without `/data` the disk accesses just fail.  `console.*` print
  Error stacks.  `location.assign`/`replace`/`reload` navigate, except that a
  change of only the `#fragment` stays on the page: `location.hash` is a
  live accessor, `href`/`hash`/`assign`/`replace` and clicks on `#...` links
  update `page_url`, the address bar and history (`host.set_hash`), and a
  `hashchange` event fires on `window` from the next tick; back/forward
  between fragments of the same page do the same (hash-routed apps such as
  the Cloudron dashboard would otherwise reload on every menu click).
  Clicks on plain elements with listeners (`div role="button"`) reach the
  innermost laid-out box under the pointer; a `<button>` with element
  content (an icon `<svg>`) is laid out like a normal element instead of a
  "Submit" control.  An `<img>` reuses an already decoded bitmap with the
  same URL (`br_image.url_hash`), and `.svg` sources are no longer skipped.
  CSS `gap`/`column-gap` are parsed from the value (they used to be read
  from the block start and were ignored).  `<select>` exposes `options`
  and `multiple`, and an `<option>` without `value` reports its text.
  `offsetWidth`/`clientWidth` of an element without a laid-out box report
  the viewport width (Vue apps measure on mount and picked a phone layout
  for 0), and `window` gets a `resize` event after the first layout of a
  scripted page and whenever the page width changes.  The script viewport
  (`window.innerWidth`/`innerHeight`, `documentElement.client*`) is the
  page area below the toolbar and status bar, matching
  `getBoundingClientRect()` and `position:fixed` (menus that flip upward
  using `innerHeight` were a toolbar+status bar too low).  A geometry read
  after a DOM change (`offsetWidth`, `getBoundingClientRect`, ...) runs a
  synchronous layout first (`js_force_layout()`: measure + render into the
  page back buffer), like a browser's forced reflow.  The guard is a count
  (`FORCE_LAYOUT_PER_PASS`, 8 per main-loop pass), not a time budget: on
  the ION one cloudron.io re-layout takes longer than any sensible budget,
  and a refused reflow left Bootstrap placing its tooltip from stale boxes.
  **Partial page updates**: the browser presents explicit damage rects
  instead of running the full-canvas diff: toolbar/status strips and the
  page rect on a full render (or the whole window when the page covers all
  of it), and only toolbar/status when the cached page is still in `ui.px`
  (toolbar typing/hover no longer recopies or presents the page; an
  in-page popup forces a page blit for its frame and the next one).  Inline
  `style` changes to paint-only properties (`opacity`, colours, backgrounds,
  border colours, visibility, transform) report through `host.paint_changed`
  instead of `host.changed`: layout stays valid, `measure_page()` is skipped
  and `draw_page()` clears, re-renders and blits only the union of the
  node's/subtree's painted boxes clipped to the viewport (transform uses the
  whole page rect because the moved box is not known).  Running
  `opacity`/`translate` transitions mark the union of their subtree boxes
  (expanded by the translate range) as a partial paint instead of clearing
  `page_cache_valid`, so intermediate transition frames no longer re-render
  and recopy the whole page.  Other DOM/class/layout mutations still run
  the full measure + render pass (offscreen blocks are measured, while many
  paint paths cull pixel writes outside the viewport).
  `documentElement.clientWidth/Height` are the viewport.
  **Hover**: each frame the element under the pointer (`hover_target()`:
  the innermost box, or the link/control hit inside it) is compared with
  the last one, and `page_hover_events()` dispatches `mouseout`/
  `mouseover` (bubbling, with `relatedTarget`) and `mouseleave`/
  `mouseenter` on the ancestors left/entered (`js_browser_mouse_event()`),
  which is what jQuery's `mouseenter` and Bootstrap tooltips listen to;
  there is no `mousemove`.  An absolute/fixed box with `opacity: 0` or
  `visibility: hidden` keeps its box (laid out, not painted, not
  hit-tested) so scripts can measure it; in-flow ones are still dropped.
  An absolute/fixed box with an auto width and one horizontal offset is
  shrink-to-fit, absolute/fixed children add nothing to a parent's
  shrink-to-fit width and do not end a float row; percentage/calc widths
  on form controls are treated as auto for intrinsic sizing (a filter
  input's `calc(100% - 8px)` must not widen a fixed dropdown to the whole
  viewport), and `<a href="">` is a
  link to the page itself.  A fixed box pinned by `top` and `bottom` with
  an auto height spans the viewport between them (a modal backdrop).
  **Opacity and transitions**: `opacity` is a 0..255 alpha
  (`br_style.opacity`; `opacity_hidden` is alpha 0).  A translucent
  absolute/fixed box gets group opacity: the deferred painter saves the
  page area (`alpha_begin()`), paints the box and blends it back over its
  layout box (`alpha_end()`); in-flow elements still paint opaque.
  `transition`/`transition-property|duration|timing-function` reduce to a
  mask of opacity/transform, one duration and an easing (`tr_mask`,
  `tr_ms`, `tr_ease`).  The render pass remembers each element's last
  target opacity and `translate()` offset (`pstate[]`; `translate()` takes
  percentages of the own box, `tx_pct`/`ty_pct`); a changed target on an
  element with a matching transition starts an animation from the value on
  screen (`anim_value()`, up to 32 at once), the page re-renders every
  pass while one runs, and `transitionend` is dispatched when it ends
  (`anim_after_frame()`); animations of elements no longer painted are
  dropped.  The start value is whatever the previous paint saw, which is
  why a forced reflow is a paint pass: Bootstrap reads `offsetWidth` after
  showing the modal and before adding `.in`, so its backdrop fades in and
  the dialog slides down.  **Stacking for input**: each painted
  absolute/fixed box with a background or a `z-index` (and without
  `pointer-events: none`, parsed and inherited as `pe_none`) adds an
  occluder hit below its own link hits (`hit_add_occluder()`): links
  painted under it stop matching (`find_hit_ex()`), and the box search for
  clicks/hover is limited to the covering box's subtree, so a click on a
  modal's backdrop reaches `.modal` (Bootstrap closes it) instead of the
  page behind.  The logged-in
  dashboard (sidebar with expandable groups, header, app grid, hash-routed
  views) was verified in QEMU against a local stand-in that proxies the
  public dashboard assets and mocks `/api/v1` and the OIDC endpoints.  The
  Cloudron dashboard (`my.<domain>`: a Vite/Vue 3 app, 12 modules / 3.5 MB)
  boots, builds its PKCE request, and its OIDC login form renders, submits
  through `fetch()` with the interaction cookie and shows the server's
  verdict; the `authcallback.html` code exchange runs the same way.  `cloneNode`
  copies attributes to the clone (it used to stamp them onto the previous
  node, which broke every `ng-repeat`).
  `addEventListener`/`removeEventListener`/`dispatchEvent` dispatch real DOM
  events (capture/bubble, `preventDefault`, `stopPropagation`, `Event` and
  `document.createEvent`), and element `.click()` runs the default click
  action.  Form controls render, focus, edit, toggle, drag and select
  (text/password/textarea, checkbox/radio, buttons, select, and
  `<input type="range">` sliders drawn from the page's `accent-color` with
  `min`/`max`/`step`/`value`, pointer drag and arrow/Home/End/Page keys
  firing `input`/`change` and reflecting `value` to scripts); GET submission
  builds a query from successful controls and POST sends the same encoded
  body through the fetch helper, native reset works, and the DOM
  `value`/`checked`/`selectedIndex` properties read/write the live control
  state.  Forms expose `elements`/`length`/`submit()`/`reset()`; typing and
  checkbox/select changes fire `input` and `change`, and submit/reset fire
  their cancellable events.  A control with author CSS (background, border
  or radius -- `background:transparent;border:none` counts, which is why
  `background: transparent|none` is a real cascaded value, `PROP_BG_NONE`)
  is painted with that background/border/radius and text colour and sized
  from its padding, height, min-width and margins (buttons border-box);
  unstyled controls keep the ngui theme look.  Scripting is always on, so
  `<noscript>` is a raw-text, `display:none` element: google.com's
  noscript meta refresh plus `table,div,span,p{display:none}` used to hide
  the whole page.  URLs (`BR_URL_MAX`, `href`/`src` attributes, the helper
  request/meta files, `UHTTP_PATH_MAX`) hold 4 KB: google.com's script URL
  is ~3.7 KB.  Inline `<style>` text is collected up to 256 KB
  (`BR_CSS_SIZE`; google.com inlines ~94 KB).  Media features with a known
  answer are evaluated (`forced-colors: none`, normal contrast,
  `hover: hover`, `pointer: fine`, `prefers-reduced-motion: no-preference`,
  `display-mode: browser`); unknown ones stay true.  When the page starts
  with `<html>` (no whitespace after the doctype) that element is node 0:
  layout inherits from its cascade (`root_style()`), and selector
  combinators, `style_for_node()` and the preloader's `node_hidden()` treat
  node 0 as its children's parent (`sel_parent()`).  An unquoted attribute
  value ending in `/` (`<a href=/x/>`) does not self-close the tag, and
  `/>` is ignored on non-void HTML elements outside SVG.  `<svg>` is inline
  by default (an inline-block holding only an `<svg>` icon stays in the
  text line); an empty `<button>` has no label.  `font-weight` 500 picks
  the regular face (CSS matching with only 400/700 faces), 600+ the bold
  one.  Alpha without a leading zero (`rgba(0,0,0,.05)`) is parsed.  A
  float's `width` is its content box (margins, and padding/border unless
  `border-box`, are added to the column).  A fixed box's deferred
  background fill covers only its own columns, and a positioned box pushed
  past its containing block (`left: 100%`) keeps a one-line width instead
  of collapsing to 8 px.  Percentage `<img>` heights resolve against the
  containing block's definite height.  Flex/grid,
  basic tables, inline SVG and CSS
  variables are supported (see known issue 22 for the remaining CSS and DOM
  gaps).  `SYS_SPAWN`
  loads FAT ELFs through `kmalloc` now (the old 16 KB `fat_load_buf` is gone)
  and wraps the load in `sys_fs_enter/exit`,
  since the floppy needs IRQ 6.
- **Chat client**: `ucmd_chat.c` (`chat [config-path]`, start menu `Chat`
  entry) is a native Cloudron Chat client on ngui: channel/DM sidebar with
  unread badges, presence dots and previews; a timeline with circular
  profile-picture avatars (initials until the picture loads, or when there is
  none), author grouping, UTC times, day headers, reply snippets, inline
  image attachments, link-preview cards (thumbnail, site, title and
  description, matching the web client; clicking one opens the link in the
  browser) and an attachments/thread/reaction
  line; a composer; browse/join and new-DM pickers.  It talks to the Chat REST
  API (`/api/me`, `/api/channels`, `/api/dms`, `/api/channels/public`,
  `/api/users`, messages with `?limit=50`, `&before=` and `&after=`, POST
  messages with a `clientId`, `/read`, `/join`, `/api/dms`) through one
  `struct uhttp` with a cookie jar.  Message images and avatars are
  downloaded by a warm `curl __serve` helper (one worker, dispatched from
  `chat_media_tick()`; its DNS/TLS log lines go to a private tty), with the
  chat cookie jar written to `/share/bchat.jar` as the helper's optional
  jar-path argument.  The main loop only submits a request file and polls a
  done marker, so the window no longer freezes for the download.  Message
  images also carry `D 480 320`, so the helper decodes them and chat only
  copies the published bitmap; avatars still decode on the chat thread at
  32x32 (`img_options.max_w/h`), which keeps the square source the circular
  mask expects while a large JPEG avatar gets a reduced IDCT instead of a
  full 512x512 decode.  The in-tree image library (PNG/JPEG/GIF first
  frame/BMP/TGA/PNM/ICO/PAM) is the fallback for both.  A link preview is a
  card under the message (Open Graph site name, bold title and description
  from the server's `preview` object) with an optional 120x72 thumbnail; a
  thumbnail that cannot be fetched or decoded (for example WebP/AVIF) is
  hidden and the text card stays.  They live in a
  16-entry, 6 MB message-image LRU plus a 64-entry avatar cache.  The fetch
  is capped at 4 MB and the decoder at 4 MP / 12 MB of scratch.  The helper
  is stopped when the window loses focus, so its TCP socket does not pause
  the net-dev watcher.

  No WebSocket: the open conversation is polled every 2 s (5 s
  unfocused), the directory every 12 s (20 s), polling waits 1 s after
  input, and errors back off 2/5/10/30 s.  An open TCP socket pauses the
  netkexec watcher (`tcp_client_count()`), so keep-alive is kept only while
  the window is focused and the user was active in the last 30 s.  Up to
  240 messages are held (Latin-1 bodies up to 4 KB via a UTF-8 mapping with
  ASCII stand-ins for common typography/emoji); the response buffer is
  512 KB and the JSON pool 16384 nodes, all from the libc heap.
  `chat_login.c/h` is the native login: `GET /auth/login` (follows to the
  Cloudron OIDC `/openid/interaction/<uid>` page), the page's
  `cloudron-config` JSON `submitUrl`, `POST {"username","password",
  "totpToken"}` (401 / `twoFactorRequired`+`totpRequired` / passkey-only /
  `redirectTo`), then following `redirectTo` to `/auth/callback` (the consent
  interaction is a bare auto-submit form, so its `<form action=.../confirm>`
  is parsed and posted) and validating with `/api/me`.  External
  SSO and passkey accounts use the pasted-cookie screen.  The password is
  wiped after each attempt and never stored; the Chat host's cookie header
  and the server go to `/data/CHAT.CFG` when the persistent `/data` mount
  exists, otherwise `/share/chat.cfg` (or the given path), and are
  re-saved when the server rolls the cookie.  A session left in the old
  `/share/chat.cfg` is copied to `/data` once.  `uhttp_cookie.c/h` is the jar
  (48 host-only cookies, least-recently-set eviction, Path prefix match, Secure, Max-Age/1970-Expires
  deletion); uhttp stores every `Set-Cookie` (redirects too), sends matching
  cookies on each hop, splits requests/bodies into 1024-byte TLS records or
  MSS-sized TCP sends, takes `accept`/`extra_headers`, follows up to 8
  redirects with 4 KB paths and 4.5 KB header lines, and treats 1xx/204/304
  as bodyless.  `ujson.c/h` is the arena JSON DOM parser (caller-owned node
  and string pools, \uXXXX/surrogates to UTF-8, depth 48).  Host tests:
  `make test-chat`; `tools/mock_chat.py` mocks Chat + the OIDC provider on
  two ports and `tools/qmp_chat_test.py` (`make test-chat-e2e`) drives the
  app in QEMU.
- **Image library + viewer**: `img.h`, `img.c`, `img_mem.c`, `img_blit.c`,
  `img_png.c`, `img_bmp.c`, `img_gif.c`, `img_jpeg.c`, `img_tga.c`,
  `img_pnm.c`, `img_file.c/h` — freestanding RGB565 decoders with an optional
  8-bit alpha plane.  The codecs are independent of the OS and ngui: they take
  an input buffer plus a caller-provided `struct img_mem` arena, so the browser
  and the chat client can link the same objects and decode HTTP bodies.  `inflate.c/h` (DEFLATE,
  zlib, gzip, CRC32/Adler32) is shared with the boot pack.  Its whole-buffer
  helpers (`inflate_gzip_mem`/`_zlib_mem`/`_raw_mem`, used by `ramfs_init`
  and the image decoders) are a separate fast path: 10-bit Huffman lookup
  tables in the caller's `struct inflate` workspace, the output buffer as
  the LZ77 history, and one checksum pass at the end (the 3.7 MB pack went
  from ~1.1 s to ~0.25 s in QEMU).  A truncated stream fails as soon as
  the decoder has consumed more than the 4 bytes of zero padding its bit
  buffer may hold (`fz.over`); it used to decode the padding as literals
  and matches until the output buffer was full.  The streaming API (`inflate_gzip`
  with a source/sink and progress hook) keeps the bit-at-a-time decoder.  `img_sniff()` is a
  cheap header probe; `img_decode()` returns `struct img_image`; its
  `struct img_options` carries `max_pixels` and optional `max_w`/`max_h`
  output bounds.  JPEG honours the bounds with a scaled IDCT (1/2 4x4,
  1/4 2x2, 1/8 1x1, Loeffler/IGJ); other codecs ignore them and the caller
  scales with `img_draw()`.  The 4x4/2x2 paths are validated by
  `test_jpeg_scaled()` against a box-filtered full decode.  `img_draw()`
  is a clipped, scaled (box-filter down, bilinear up) RGB565 blit with alpha
  over a checkerboard or over the destination (for the browser and chat),
  with a straight row copy for a 1:1 opaque source and an integer 5/6/5
  blend for a 1:1 alpha source.  Progressive
  JPEG (successive approximation), EXIF orientation, ICO/CUR, PAM, SVG
  files in the browser (an SVG body is parsed into a detached subtree of
  the page and drawn by the inline-SVG renderer into an RGB565 + alpha
  bitmap: intrinsic size from width/height/viewBox, drawn at up to 4x for
  small icons (without a viewBox the user units are scaled to that
  raster), `currentColor` black, no `<text>`) and
  animated GIF frames are supported as well; arithmetic JPEG/CMYK are not.
  The viewer, `ucmd_view.c`, owns a canvas window and reads its file through
  `SYS_READ_FILE`; it uses fit/1:1/zoom/pan, shows format/dimensions/size,
  animates GIFs, and gives a clear error for unsupported variants.  Its
  toolbar's *Background* button (or `b`) calls `view_set_wallpaper()`: it
  reads `SYS_SCREEN_INFO`, cover-scales the image into a screen-aspect
  RGB565 buffer capped at 1440x810, writes `/data/WALLPAPR.BIN` or
  `/share/wallpaper` and signals the WM.  The status bar shows
  "Wallpaper set" (or the failure) for four seconds.  The chat
  client decodes fetched message images and avatars into a 480x320 / 32x32
  cache (passing those bounds to `img_options.max_w/h`) and draws them with
  `img_draw()`.  Host
  tests: `make test-images` (`img_test.c`, corpus in `testdata/images/`,
  generator `tools/gen_img_tests.py`).
- **Network service**: `sys_net.c/h` — the NIC and the stack stay in the
  kernel; ring-3 commands get `SYS_NET_INFO`/config, the DNS, DHCP and NTP
  clients and the raw frame paths (`NET_TX/RX/DECODE/REPLY/LOOPBACK/REGS/RESET`), so
  the packet-level commands ported unchanged.  Packet-level commands take the
  receiver exclusively through `netdev_acquire`; the background kexec watcher
  pauses while one owns it, and the reaper force-releases it if that process
  dies (`sys_net_reap`, driven by `netdev_owner()`/`netdev_release_all()`).
  TCP clients do NOT take that lease: `tcp.c` keeps a table of up to
  `TCP_CLIENT_MAX` (twelve) connections, one per process, each with its own
  receive queue (64 KB preferred, 32/16 KB fallback) and source port.
  The advertised window is capped by a budget shared by the open client
  connections (`TCP_RX_BUDGET`, 32 full segments split evenly, at least
  `TCP_RX_FLOOR` = 4 segments each), so parallel downloads (the browser's
  four module fetches) cannot overrun a small polled RX ring; without it
  the ION's RTL8112L dropped bursts and the page load stalled on
  retransmission timeouts.
  `TCP_CONNECT/PEER_MSS/SEND/RECV/CLOSE` keep
  their ABI and look the connection up by calling pid; `NET_NEXT_HOP`/`NET_ARP`
  provide the route to the peer.  Every stack syscall drains the NIC through
  `net_pump()` (`netcore.c/h`), which dispatches each frame to the client
  table, the WebDAV listener, a pending DNS query, the ARP cache and
  `netkexec_capture_frame()`, and answers ARP/ICMP.  Stack waits use
  `net_pump_burst()`, repeated pump passes, because drivers return -1 both for
  an empty ring and after an overflow reset, and one pass would otherwise
  leave DNS/ARP/TCP waiting on a full ring.  The pump runs under the
  BKL, so the shared receive scratch and protocol state stay serialized; waits
  yield with `process_sleep_ms()` and re-enable interrupts around driver TX
  timeouts (the syscall stub enters with them off).  A raw acquire fails while
  any TCP socket is open, and `SYS_TCP_CONNECT` fails while a raw owner exists;
  DNS/ARP keep their direct-poll path when the caller is the raw owner.
  `SYS_NET_ACQUIRE` is still the gate for `ping`/`netrecv`; DHCP and
  NTP return busy while TCP clients or a server connection are active.  The
  background netkexec watcher drains the active NIC through `net_pump()`
  (so listeners and clients see the frames it does not consume), pauses only
  for a raw owner or an active stack DNS/ARP operation (`net_stack_busy`),
  and the netlog flush pauses the same way so neither floods the small RX
  ring.

  The server side is a table of up to `TCP_LISTEN_MAX` (8) listening ports,
  each owned by one ring-3 process, plus `TCP_SCONN_MAX` (16) connections
  shared by them.  The tables and the per-connection receive queues (4 KB
  each) are one page-allocated block (`tcp_srv_tables()`), not BSS.  Every
  accepted connection has a handle (`slot + generation`), so websrv on 8080,
  telnetd on 23 and user servers/connections run side by side.  A listener's
  backlog holds four handshake-complete connections with a zero window and
  1 KB of early request (usually the HTTP headers); `tcp_srv_accept(port,
  pid)` promotes the oldest and opens the window, and the update is repeated
  when the final ACK arrives, so parallel gvfs clients queue without RTO
  stalls.  The closing tuple is kept briefly so a late FIN/ACK is absorbed.
  `SYS_TCP_LISTEN(port)` returns 0/-1 (a port belongs to one process);
  `SYS_TCP_LISTEN_CLOSE` (132) frees it; `SYS_TCP_ACCEPT(port)` returns a
  connection handle (> 0), 0 for none, -2 when the caller does not own the
  port, and -4 after a raw takeover.  The handle is stored in the caller's
  PCB (`tcp_conn`), so `SYS_TCP_SRV_RECV/SEND/CLOSE/PEER` stay
  three-argument and act on the selected connection; `SYS_TCP_SELECT` (133)
  switches to another connection the process accepted.  `SYS_TCP_LISTEN/
  ACCEPT/SRV_RECV/SRV_SEND/SRV_CLOSE` are called by `/ramfs/bin/websrv`,
  which serves HTTP/1.1 + WebDAV from the VFS (`/` lists mounts, `/ramfs` is
  read-only, FAT mounts accept VFAT long names up to 255 UTF-16 units with
  Windows-forbidden characters and trailing dots/spaces rejected, `/share`
  is the writable target).  While listening, `SYS_TCP_ACCEPT` also answers
  ARP/ICMP and captures a KXN2/KXNP header through `net_pump()`, so
  `make net-dev`/`make net-cmds` interrupts the server cleanly instead of
  waiting for header retries.  `PUT` creates or overwrites a file; an empty
  body (zero `Content-Length`, an empty chunked body, or no body headers at
  all) creates a zero-byte file, which is how WebDAV clients implement
  "new file".  `MOVE` uses the VFS rename (including directory renames and
  cross-directory moves) and falls back to a recursive copy + delete across
  mounts; `COPY` copies files or directories recursively (a `Depth: 0`
  collection copy creates an empty directory), with `Overwrite: F` returning
  412 and self/descendant destinations refused.  Directory listings skip
  FAT's `.`/`..` entries so PROPFIND does not expose them and recursive
  DELETE/COPY/MOVE terminate cleanly; child names are kept up to the full
  VFS name length (not the old 63-byte buffer).  PROPFIND reports
  `supportedlock`/`lockdiscovery` (exclusive write locks) alongside the basic
  properties; LOCK/UNLOCK remain a lightweight token without actual conflict
  enforcement, and `getlastmodified` is a fixed date (no ETag yet).  Request
  bodies are buffered whole from the
  per-process arena, in a buffer sized from the request and grown in 64 KB
  steps up to 64 MB (a larger PUT gets 413, an allocation failure 507); a
  chunked body reallocates while preserving the bytes read so far; the
  TCP receive path sends a window update whenever the application drains the
  queue (otherwise a full receive queue deadlocks until the peer's
  zero-window probe).  No auth: it is a trusted-LAN service, and `/share` is
  writable by anyone who can reach it.
  Responses go out in up to four-segment bursts with a cumulative ACK
  (`TCP_RETRY_MS` 500 ms) rather than one segment per ACK, and PROPFIND XML
  is batched into 8 KB chunks instead of one chunk per entry.  Keep-alive is
  deliberately not used: a server handles one accepted connection to
  completion, and an idle persistent connection would block the parallel
  connections Nautilus opens (a process may hold several accepted
  connections and switch with `SYS_TCP_SELECT`).

  Listeners are always shared.  `SYS_TCP_LISTEN` only needs a probed NIC with
  no raw owner; `SYS_TCP_ACCEPT` runs `net_pump()` and `tcp_srv_accept()`
  instead of reading the device, and `SYS_TCP_SRV_RECV` drains the
  connection's receive queue (pumping and `process_sleep_ms()` in between, so
  the waiter sleeps instead of spinning).  `SYS_TCP_SRV_RECV/SEND` return -4
  when the listeners were taken over.  A packet-level command's
  `SYS_NET_ACQUIRE` calls `tcp_srv_kick_all()`: FIN every accepted
  connection, drop every listener, remember each owner, whose next accept
  returns -4; telnetd/websrv then sleep and call `SYS_TCP_LISTEN` again until
  the raw owner releases the NIC.  `sys_net_reap()` closes a dead process's
  listeners and connections.  `tcp_srv_accept()` does not promote a closing
  slot, `srv_new()` ignores a SYN that matches a closing connection (a late
  duplicate used to resurrect the session and send a second banner), and a
  SYN with the same 4-tuple but a different sequence number is treated as a
  new connection (QEMU's slirp reuses the client port), clearing the stale
  entry instead of answering with an unusable SYN-ACK.  The housekeeping
  netkexec watcher (`netkexec_pending()`, called from `wm_handle_kexec()`)
  now drains the active NIC through `net_pump(8)` instead of raw-reading it,
  so an idle listener cannot lose SYNs/segments to the watcher; a distinct
  management link still keeps its direct poll.
  `/ramfs/bin/telnetd` (service `telnetd`, autostart,
  port 23) is the remote shell: builtins `cd`/`pwd`/`clear`/`help`/`exit`,
  otherwise `/ramfs/bin`, `/share/bin`, then the kernel command registry,
  run on a private tty whose ring is streamed to the socket (LF->CRLF), ^C
  while it runs kills its subtree, 15-minute idle timeout, one session at a
  time, no auth.  It offers `IAC WILL ECHO` at connect and echoes accepted
  input itself, so a stock telnet client turns off its own tty echo (which
  otherwise printed a literal `^M` for the CR of an empty line); `DO ECHO`
  enables server echo, `DONT/WONT ECHO` keeps client echo, and `telnetd 23
  raw` skips the offer for `nc`/script use.  There is no pty (ttys are output-only), so full-screen/GUI
  and packet-level commands are refused: `format`/`install` need `-y` and
  `ping`/`host`/`netrecv`/`dhcp`/`websrv` must run from the local terminal
  (`service start websrv` is the supported remote way to start WebDAV, which
  closes the session first).

## Shell commands

`cd [path]`, `ls [path]`, `cat <path>`, `save <path> <text>`, `rm <path>`,
`mkdir <path>`, `rmdir <path>`, `hello`, `acpidump [dir]` (writes the DSDT,
FADT and up to four SSDTs into `dir`, default `/share`, for a host AML
disassembler), `ecdump [path]` (hex-dumps EC RAM 0x00..0xFF through the
ACPI EC protocol and optionally writes the text to a file), `reboot`,
`poweroff`,
`display [blit sw|auto]`, `cpuinfo`, `mouseinfo`, `gfxbench`, `sound [info|tone <hz> [s]|volume <0-100>|stop|regs]`, `joystick [probe|read [n]]`, `starship`, `lsusb` (vendor/product/class names from `devids/devids.bin`), `touchpad [probe] [rightclick off|tap|corner|both] [tapclick on|off] [scroll on|off|natural|traditional] [invert on|off]`, `lspci [filter]` (BARs and vendor/device/class names; the filter matches hex ids and names), `peek <addr> [len]`, `poke <addr> <val>`, `storage`, `disks` (the ngui storage manager), `meminfo`, `top`, `process` (the ngui task manager), `bootscan` (the live boot-log window with Boot/Serial/Scan tabs), `bootlog [save <path>]` (the boot console text), `seriallog save <path>|show` (the newest COM1 capture), `sched`, `format [-y] <device> [size] [ext4]` (binary units, e.g. `format ide0 100mb` or `1gb`; no size formats the whole disk; `ext4` writes the ext4-lite formatter instead of FAT; `-y` skips the prompt), `install [-y] <target> [source|self]` (clone the live image, or write the running image; a target without the NebOS layout gets one created, BIOS-only; auto-detects the source, preferring `usb0`; `auto` targets the only non-USB NebOS disk),
`ps`, `renice <pid> <weight>`, `kill <pid>`, `idle [auto|hlt|c2|c1e|c3|c6]`, `power`, `powerinfo`, `cpufreq [auto|min|max|off|<pstate>]`, `date [-u] [+FORMAT]` (the local classic date line, UTC with `-u`, `%z`/`%Z` supported), `tz [list|<zone>|UTC+hh:mm|posix <SPEC>]` (show or set the time zone; saved to `/data/TZ.CFG`), `spin [ms]`, `membench` (ring-3 speed check: TSC, ALU, heap/BSS memcpy, syscall rates), `backlight [0-100|up|down]` (also `probe`), `keytest` (raw scancode tap), `help`, `clear`, `serial test`, `kexec`, `dbg`, `service [list|status <name>|start|stop|restart|kill <name>|logs <name>|logtail <name>|--gui]` (init's client; `websrv` is the first service and a shared TCP listener), `view <file>` (image viewer; PNG, baseline/progressive JPEG, animated GIF, BMP, TGA, PNM, ICO, PAM), `textedit [file]` (Notepad-like plain-text editor; start menu/dock *Textedit*), `browser [url|file]` (disk app launcher; waits for the app so a terminal launch is foreground), and `chat [config-path]` (Cloudron Chat client).

Network: `netinfo`, `netrecv`, `netsend`, `netip [a.b.c.d]`, `dhcp` (re-run the
DHCP client), `netdev [name]` (kernel command: show the active NIC driver or
switch it, e.g. `netdev asix`), `netmgr [auto on|off]` (automatic Ethernet/WiFi
link policy: status, or disable it until reboot), `pong` (responds to ARP/ICMP for our IP for 30 s),
`ping <host|a.b.c.d>` (active ARP + ICMP echo with RTT; resolves DNS names,
goes via the gateway when the target is off-subnet), `netloop` (PHY loopback
TX/RX self-test), `netreset`
(full NIC re-init), `netlog <text>` (one UDP datagram to port 19290),
`netconsole on|off|host <a.b.c.d>` (the debug-output mirror, see below)
`netregs` (register dump, decoded ISR + counters), `netdns [a.b.c.d]` (show or
set the resolver) and `host <name>` (one DNS A query).  `curl <url>` fetches
`http://` or `https:// host[:port]/path` with a minimal HTTP GET and dumps the
status line, headers and body (redirects are followed, up to 5 hops; numeric
hosts skip DNS).  `https` uses the phase-A TLS 1.3/1.2 client (no certificate
verification; the leaf fingerprint is printed).  On
boot, if a NIC is present, a DHCP client runs with a 4 s budget (requesting the
current address) and falls back to the static default when no server answers.
The board also answers ARP/ICMP for its IP while idle.
`lspci` lists every PCI function (one line each); with a filter (`lspci 8168`,
`lspci 02`) it also prints BAR details, type and size for matching functions.
`peek <addr> [len]` hex-dumps physical memory, MMIO registers too (through
`paging_debug_map()`: highmem via `kmap`, MMIO via its ioremap mapping).
`poke <addr> <val>` writes one 32-bit dword and prints the read-back (for
driving MMIO experiments from the shell).

Each terminal has a current working directory (shown in the prompt as `[dir] > `),
changed with `cd`; paths may be absolute (`/floppy1/…`) or relative (`.`, `..`,
nested). `/` is the read-only VFS root listing the mounted filesystems (the
filesystem commands operate inside a mount, e.g. `cat /floppy1/HELLO.TXT`).

`cpuinfo`, `ls`, `cat`, `save`, `rm`, `mkdir`, `rmdir`, `meminfo`, `top`, `process`, `play`, `player`, `spin`,
`clock`, `colors`, `date`, `tz`, `files`, `textedit`, `disks`, `gallery`, `chat`, `view`, `sensors`, `powerinfo`, `mouseinfo`, `storage`, `netinfo`, `netip`, `netdns`, `host`, `dhcp`, `ping`,
`pong`, `netsend`, `netrecv`, `netlog`, `netconsole`, `netregs`, `netloop`,
`netreset`, `websrv`, `curl`, `wifi`, `netmenu`, `settings`, `solitaire` and `hello` are files in `/ramfs/bin`
(packed by the Makefile), found through the shell's PATH; the rest are kernel
commands spawned as processes, or builtins (`cd`, `path`, `help`, `clear`).

## Serial hot-reload (kexec) workflow

Develop without reflashing the floppy. The serial link (COM1 ↔ `/dev/ttyUSB0`)
runs at **115200 baud**. The WM loop watches the serial ring buffer for the
`"KXE2"` magic and auto-spawns the reload, so `make dev` alone boots a fresh
kernel + rootfs. The manual `kexec` command is kept as a fallback that waits
for the same image.

Wire protocol (host → target, sent immediately; no handshake):
`[magic "KXE2"][entry u32 LE][kernel_size u32 LE][pack_size u32 LE]`
`[kernel][rootfs gzip][checksum u8]`.
`kexec_send` sets the tty to the matching `B9600`..`B230400` constant (passing
the raw number to `cfsetispeed()` used to be ignored, so the port kept whatever
speed it was left at, e.g. 9600 after `picocom` closed) and paces the
KXE2/KXNP header at one byte per 20 ms before holding the payload back for two
seconds.  An idle board polls COM1 from the 100 Hz PIT; a back-to-back 16-byte
header can overrun the 16550 FIFO before the kworker's housekeeping pass
(`wm_handle_kexec()`) sees the magic and starts the receiver.
`pack_size == 0` tells the receiver to keep the running rootfs (kernel-only
reload). A full reload stages both in one page-allocated buffer, copies only
`kernel_size` bytes over `0x7E00`, and publishes the pack range in boot info;
the new kernel copies/inflates it and frees the staging tail. The rootfs-only
runtime update (`make cmds-dev`) keeps the old framing
`[magic "KXNP"][entry u32][size u32][raw pack][checksum u8]` and replaces
`/ramfs` in place (see below). On SMP the APs are INIT-parked just before the
jump, and the serial receive drops the BKL while it waits for bytes so the WM
and the other CPU's syscalls stay responsive during a `make dev`.

**Every iteration:**
```sh
make dev            # kernel.bin + cmds_pack_gz.bin (atomic; ~46 s at 115200)
make kernel-dev     # kernel only; the new kernel keeps the running rootfs
make cmds-dev       # runtime raw-pack update, no reboot
```
The reload is automatic. On boot the kernel prints `NebOS v<version> booted`
to COM1, so a serial monitor can confirm the new build headlessly:

```sh
make monitor       # tail the serial line (picocom; Ctrl-A Ctrl-X to exit)
```
Run it in a second terminal, then `make dev` in the first — each reload prints
the `... booted` line.

Notes: the kexec path rebuilds a flat GDT at `0x900` before jumping (the old GDT
lives inside the overwritten kernel region), so it's safe to edit any file,
including `vesa_stage.S`/`boot.S` layout — but the video *mode* itself is only
re-applied on a full floppy/USB boot (C-light reuses the current LFB).

## Command pack rootfs (cmds.pack / cmds.img / cmds-dev)

The commands live in `cmds.pack` (`bin/<name>` entries, built by `mkpack`),
compressed with `libdeflate-gzip -12` when it is installed (falling back to
`gzip -9`) to `cmds_pack_gz.bin` and wrapped by `mkrootfs` with a
one-sector `NBROOT1` header (magic, version, exact `pack_bytes`, checksum,
gzip flag).  The build rejects a pack above the `PACK_MAX` cap (4.5 MB,
`CMDS_GZ_MAX` in the Makefile, `PACK_MAX` in `vesa_stage.S`, the embedded
cap in `boot/efi/main.c`; all three must match);
`libdeflate` buys several KB over `gzip -9` and is still preferred.  The boot
path loads the gz pack into RAM — the legacy stage copies it directly to
`0x900000` with its protected-mode `rep movsb`, the UEFI loader into a
loader-data buffer below 512 MB, kexec via its staging buffer — and
`ramfs_init()`
inflates it into page-allocated memory and mounts it read-only at `/ramfs`.
The kernel image no longer contains it, so the pack no longer moves `_end`;
the high-memory legacy path supports up to 4.5 MB (known issue 8).  Hot
reloads stage kernel + gzip pack, or a raw runtime pack (`cmds-dev`/
`net-cmds`, up to the 10 MB ramfs cap), in one buffer of at most `KEXEC_MAX`
(10 MB, `kexec.h`; the check in `netkexec_send.c` matches).  The UI
font subsets live in the pack under `fonts/`, the WiFi firmware under
`firmware/`, the mouse cursors at `cursors/adwaita24.cur` (full pack only),
the UI icons at `icons/adwaita16.icn`, the full-colour app icons at
`icons/apps96.icn` (both packs), the device names at `devids/devids.bin`
(both packs; the lite one has no device tables), the WM's startup chime at
`sounds/welcome.wav` (full pack only; mono 22.05 kHz PCM, ~82 KB gzip,
provenance and the format conversion in `sounds/README`), the flat kernel at
`install/kernel.bin` (full pack only;
`install self` reads it) plus the image-builder sectors `install/mbr.bin` and
`install/boot.bin` (both packs: they let `install self` and `net-install`
create a layout on a blank disk).  The floppy images use `cmds-lite.pack` (no
firmware, cursor bundle, `install/kernel.bin`, `bin/browser.app`, device
names or startup chime, to stay inside 1.44 MB; the browser launcher falls
back to `BROWSER` on `root.img`).

`rootfs.bin` is the floppy append (header + lite pack); `rootfs-full.bin`
is the header + full gzip pack used by `make net-install`; `cmds.img` is the
8 MB rootfs partition image written to USB partition 2.  `cmds-dev`/`net-cmds`
send the *raw* `cmds.pack`, which `ramfs_replace()` validates and installs
directly in the running kernel.  A running board can replace the pack without
a kernel reload:

```sh
make cmds-dev       # serial:  ./kexec_send  --payload $(SERIAL_DEV) $(SERIAL_BAUD) cmds.pack
make net-cmds       # network: ./netkexec_send --payload $(BOARD_IP) $(NETKEXEC_PORT) cmds.pack
```

The pack is received into page-allocated memory (magic "KXNP" over serial,
the same stop-and-wait protocol with a "KXNP" header over UDP), validated
*before* the swap, so a truncated or corrupt transfer leaves the running
commands untouched; a good one is installed by `ramfs_replace()` and the
previous heap copy is freed.  Existing processes are unaffected (they already
loaded their ELF), and the next spawn picks up the new files.  The WM idle
loop auto-detects the kernel/rootfs (KXE2/KXN2) and the runtime pack (KXNP)
transfers, so a plain `make cmds-dev`/`make net-cmds` is enough.  Runtime
updates are RAM-only; a cold boot uses the flashed rootfs (USB partition 2 or
the floppy append), so reflash after changing the bundle.

## Network hot-reload (net-dev) workflow

For boards without a serial console (the ASUS AT3IONT-I), the same reload runs
over the network instead:

```sh
make net-dev                    # kernel + rootfs to BOARD_IP (default 192.168.178.240)
make net-dev BOARD_IP=192.168.178.42
make kernel-net-dev             # kernel only; keeps the running rootfs
```

The board must be idle at a shell prompt: the WM loop polls the NIC, answers
ARP/ICMP for its IP, and auto-detects the `"KXN2"` header datagram (UDP port
19288).  The header is `magic, entry, kernel_size, pack_size, checksum`; the
host tool (`netkexec_send.c`) sends the kernel then the gz rootfs as one
stop-and-wait stream, the board acks every datagram with the next expected
offset, verifies the 32-bit checksum, writes boot info for the staging tail
and jumps.  `pack_size == 0` keeps the running rootfs.  The receive loop polls
between datagrams instead of sleeping on the first empty read (see the kexec
bullet), so a 100 Mbit link runs at several MB/s: the 455 KB kernel takes
~0.1 s and kernel + the 3.3 MB gzip pack ~0.5-1 s (QEMU's e1000 measured
~8 MB/s; a lost datagram then costs the host's 100 ms ack timeout).  While a
raw command owns the receiver
(`netrecv`/`ping`/`netloop`), a stack DNS/ARP wait is active, or a kexec is
in progress, the auto-detect pauses; shared TCP listeners and clients do not
pause it (the watcher pumps through `net_pump()`).  The receiver itself still
refuses while a TCP client socket is open (`tcp_client_count()`).

The persistent variant uses a `"KXI2"` header:
`magic, entry, kernel_size, pack_size, checksum, target[16]`, with the kernel
followed by a full `NBROOT1` rootfs image (`rootfs-full.bin`).  The board
writes P2, then the P1 kernel, patches the P1 boot sector's exact
`kernel_sectors`, verifies the result, acks `ACK_INSTALLED`, and jumps into
the new kernel.  It never touches P4 or the MBR.  `NETINSTALL_TARGET ?= auto`
picks the only non-USB NebOS disk; override it with `mmc0`, `sata0`, etc.
`install self` refuses a raw runtime pack, so after `cmds-dev`/`net-cmds`/
`kernel-dev` use `make net-install` to persist.
The UEFI loader reads the same P1/P2 image, so no ESP rewrite is needed after
the first full install of this layout.

The old `KXNU`/`KXEC` magics are deliberately not understood by this kernel
(and it uses `KXN2`/`KXE2`/`KXI2`), so a board still running a pre-rootfs
build must be flashed once; the new `make net-dev` is then atomic.

The board's address comes from DHCP when a server is present (the DHCP client
runs at boot; `netinfo` shows ip/mask/gateway and the lease), so use
`make net-dev BOARD_IP=<leased address>` — or `netip` on the board to pin one.

## Network console (`make netmon`)

The serial console is mirrored to UDP port 19290, so a board without a serial
port gets the same visibility as `make monitor`:

- everything written to COM1 (`serial_puts` — driver bring-up trails, MTRR
  dumps, kexec progress) and
- everything written to a terminal screen (`io_putstr` — shell output, command
  results, `netrecv` dumps)

is buffered in RAM as it is produced and flushed from the WM loop as
line-sized datagrams, which carry the broadcast MAC even when a unicast
destination is configured (so no ARP entry is needed): an access point that
filters wired-to-wireless broadcast therefore hides the mirror from a WiFi
host, and the board's terminal or `bootscan` tabs are the log there.  A
network reload hands the sender's address to the new kernel through the
boot-info block's `reserved[4]` (`kexec_set_netlog_host()`, read by
`netlog_init()`), so `make net-dev` points the reloaded mirror at the host
that sent the image.  On the host:

```sh
make netmon                 # builds + runs netmonitor (Ctrl-C to exit)
make netmon | tee board.log
./netmonitor 19290          # different port
```

The mirror is **on** by default and broadcasts; `netconsole host <laptop-ip>`
narrows it to one host (datagrams carry the broadcast MAC, so the board needs
no ARP entry for it), `netconsole off`/`on` toggles it, and `netlog <text>`
sends an ad-hoc line.  Nothing is sent before the NIC is up, the producer
never blocks (a full buffer drops characters and reports it), and the flush
pauses while a raw command owns the receiver or a TCP/stack network operation
is active (its broadcast traffic would otherwise compete with the replies).
The producer path is
`netlog_char` (via `screen_putchar`/`serial_putc`) and is non-blocking;
`SYS_NETLOG` is the direct-send command path — never call it from the WM or
from any BKL holder, because a blocking NIC TX can wedge the whole board.

## USB HID (mouse + keyboard) / host controllers

`usb.c` is controller-agnostic; the drivers implement the `usb_hcd_ops`
vtable (`usb_hcd.h`): control transfers, root-port queries/reset, bulk
transfers and up to six interrupt-IN slots. `usb_hcd_init()` brings up every
controller type and builds one global controller table: EHCI first, then
UHCI, OHCI and xHCI.  A machine with EHCI and UHCI/OHCI companions therefore
enumerates high-speed devices on EHCI and low/full-speed devices on the
companions; a port reset hands a non-high-speed device back to its companion
before the companion is scanned.  A single device address is per-controller,
so addresses do not collide.  The first `SET_ADDRESS`/`GET_DESCRIPTOR` uses
the USB default 8-byte EP0; the descriptor's real `bMaxPacketSize0` is
adopted afterwards (a full-speed device may have an 8-byte EP0, and the old
64-byte guess made the 970A's OHCI drop the mouse).  A failed port
enumeration is retried up to three times with a fresh port reset and a
20 ms settle, and the boot scan gives OHCI a second pass 60 ms after the
EHCI-first walk, because the EHCI handback can leave a companion port
briefly reporting disconnected.

- **EHCI**: MMIO BAR0, page-allocated frame list/QH/qTD/bounce buffers, QH/
  qTD descriptors in the identity-mapped kernel space.  Control, bulk and
  interrupt endpoints all live in the asynchronous schedule (a circular QH
  list with the control QH after the reclamation head); the periodic list is
  not used.  Polling only (no IRQs).  Ports are claimed from the companions
  with CONFIGFLAG; `port_reset` holds PORT_RESET for 50 ms, then clears it
  while keeping PED (a high-speed chirp can complete while PR is still set,
  and clearing PED there demoted the EPIA's Alcor card reader to its UHCI
  companion, where it STALLs SET_ADDRESS), waits for PED and, only after a
  second reset attempt, sets PORT_OWNER for a non-high-speed device: a K
  line state before the reset (low speed), or no PED after it whatever the
  line state (EHCI 4.2.2; the ION's MCP79 reads SE0 there for a full-speed
  receiver, which used to loop through controller resets that also stole the
  companions' ports).
  Handed-off ports are remembered (`cc_ports`) so a later scan does not take
  them back; the stuck-reset controller-reset retry is only for controllers
  without companions (HCSPARAMS N_CC 0).  `ehci.c` supports up to four
  PCI instances.  The operational-register base is the controller's
  CAPLENGTH (the VIA VT8237 reports 0x10; 0x20 is common but not required, and
  requiring 0x20 kept the EPIA's 8-port EHCI offline).  The async schedule is
  enabled only while a control/bulk
  transfer or an armed interrupt endpoint needs it (`ehci_sched_get/put`);
  with nothing attached the controller stops fetching QHs and qTDs, which
  keeps package C-states reachable (the port watcher only reads PORTSC).
  A control transfer counts as complete when its status and data qTDs
  finished even if the setup qTD carries a latched `XactErr`: the VT8237
  retries a timed-out setup and leaves the bit set while the descriptor data
  is valid (the EPIA's Alcor reader does this on every descriptor read).  A
  20 ms settle follows each control transfer, because the same reader
  exhausted its setup retries when the 32-byte config descriptor read
  followed the 9-byte header immediately.
  Disabling clears ASE and acknowledges `STS_IAA`; leaving the IAA doorbell
  status set stalls the next enable.  Bulk `out` splits a transfer into
  chained qTDs of at most 16 KiB (`EHCI_TX_CHUNK`) because one qTD can name
  only five 4 KB buffers: a 62-sector (31 KiB) mass-storage data stage in one
  qTD overran the list and halted the whole controller.  Bulk `in` uses one
  qTD per call with the same five-page limit (the 2 KB bounce buffer fits).
  A bulk-OUT transfer that ends on a max-packet boundary appends a
  zero-length packet only when the caller asks (`zero_packet`): USB Ethernet
  delimits messages by a short packet, while Bulk-Only Transport carries the
  exact length in its CBW and a real device NAKs an unexpected ZLP forever
  (the mass-storage data stage therefore passes 0).  A NAKing OUT qTD waits
  `EHCI_TX_TIMEOUT_MS` (5 s) so a flash flush can finish; a qTD error or a
  halted controller ends the wait at once.
  A bulk-IN qTD is armed with exactly the length of the call that
  starts it and is not pre-armed for a later, possibly shorter chunk: a
  device that ends a transfer on a max-packet boundary without a zero-length
  packet (a USB stick's 512-byte READ(10) data stage) would otherwise leave a
  larger qTD ACTIVE forever.  The two bulk QHs are shared by every device and endpoint, so
  the data toggle travels with `(address, endpoint)` (`bin_toggle`/`bout_toggle`,
  page-allocated bit tables, 256 bytes each): resetting it to DATA0 on a
  device switch made real hardware discard the first CBW/data packet, and
  keying only by address broke multifunction devices whose interfaces use
  different bulk endpoint pairs (QEMU ignores toggles).  A halted controller (`USBSTS.HALT`, typically a host-system
  error) is detected before transfers and in their wait loops: the driver
  restarts it, drops the bulk/int state, bumps the USB generation so the HID
  watcher re-enumerates, and fails the transfer at once instead of burning
  the 2 s qTD deadline per retry.  The HCD vtable's optional `bulk_reset` disarms
  the endpoint's qTD,
  clears its data toggle and the per-address toggle entries and drops the
  bulk state, so a timed-out bulk-IN
  transfer cannot leave the endpoint permanently armed; xHCI stops the
  endpoint before dropping its ring.  After an async-transfer gap of 100 ms
  (and before cancelling a stuck bulk transfer) the EHCI driver rings the
  async-advance doorbell (`IAAD`) and waits for `STS_IAA`: the MCP79 can
  keep a halted QH's old qTD cached, and without the handshake the first
  USB-disk read after enumeration/`kexec` stays ACTIVE and times out.
  There is no transaction translator: low/full-speed devices behind a
  high-speed hub stay invisible to EHCI (use the companion controller for
  them).
- **Hubs**: `usb.c` sets a class-9 hub's configuration with
  `SET_CONFIGURATION` before issuing hub-class requests, powers every
  downstream port (honouring the hub descriptor's `bPwrOn2PwrGood`) and waits
  for `PORT_ENABLE` after the port reset.  This is needed for the X201's PCH
  internal `8087:0020` hubs, which sit between the EHCI root ports and the
  external USB ports.  Downstream devices are enumerated recursively; a
  full-speed device behind a USB 2.0 hub would need split transactions (not
  implemented).
- **OHCI**: BAR0 MMIO (`ioremap()`), static 16-byte-aligned ED/TD sets and a
  256-byte HCCA per controller in dedicated uncached pages.  Control
  transfers run on the control list (`HcControlHeadED` + CLF) and are polled
  via each TD's condition code
  — a NAKed TD stays queued and is retried by the controller. Both HID EDs
  (F = 0) are chained and referenced from all 32 HCCA interrupt-table slots,
  so their TDs are serviced every frame. No IRQs: software harvests retired
  TDs and acknowledges `WDH` (`HcInterruptStatus` + HCCA DoneHead) each pass.
  The ED/TD/setup and interrupt-buffer structures live in the dedicated
  `ohci_dma_page`, the four HCCAs in `ohci_hcca_page`; `paging_init()` maps
  both uncacheable (PDE 0 is split before paging is enabled), and
  `ohci_init()` starts with `wbinvd` so stale write-back BSS lines cannot
  land on them later.  The SB950's legacy OHCI DMA does not snoop
  dirty CPU lines: without the uncached pages the controller sometimes read
  an empty ED, skipped the transfer and never re-armed the endpoint (the
  mouse cursor froze with no error), and the DoneHead clear could stay in
  cache so the controller kept seeing a non-zero done head.  Control
  transfers still use `wbinvd`
  around their caller-supplied data buffers, which remain write-back.
  The interrupt poll also detects a persistently empty ED with a still
  unaccessed TD (`head == tail` over two consecutive polls), re-arms it and
  logs `ohci: int arm lost slot N`, so a lost arm cannot freeze the pointer
  silently.  **TDs must be initialized with
  CC = NotAccessed (0xF)** — OHCI has no active bit, and a zero CC makes
  software think a fresh TD already completed. TD data toggles are explicit:
  DATA0 = `0x02000000`, DATA1 = `0x03000000` (`0` means "use the ED carry
  bit"); a wrong value makes the first control transfer fail with a toggle
  mismatch on real hardware while QEMU (which ignores toggles) is happy.
  Control queues use a dummy TD as the tail anchor; the data stage is one
  TD (the controller splits it into MPS-sized packets itself).  Before the
  first reset, if `HcControl.IR` says the SMM owns the controller, the driver
  requests ownership (`HcCommandStatus.OCR`, clear `HcControl.IR`) with a
  bounded 200 ms wait.  On AMD SB600/SB700/SB800/SB950 it also clears the
  southbridge USB SMI enable (SMBus device `1002:4385`, config `0x64` bit
  15) once, so the firmware cannot take the OHCI ports back after handoff.
  Both are no-ops on Intel/QEMU.
- **UHCI**: I/O ports, one page-allocated frame list per instance, control QH
  + one QH per interrupt slot + a bulk-IN and a bulk-OUT QH, all serviced
  every frame while the controller keeps running.  Up to four PCI instances
  are driven (the EPIA has four UHCI companions plus EHCI); each instance
  owns its page-allocated `struct uhci_ctrl`, frame list and schedule, and
  `int_slot_ctrl[]` maps the global HID slot to the controller that owns it.
  Bulk builds chains of one-packet TDs
  (32 max, page-allocated) for storage and USB NICs; see the mass-storage
  bullet. The last QH loops back to the control queue (full-speed bandwidth
  reclamation: one TD per queue per pass, several passes per frame), and
  `qh_advance()` writes the QH element pointer by hand when the controller
  leaves it on a completed TD and stalls the rest of the chain (the
  PIIX3/PIIX4 bug, Linux's `uhci_advance_check` workaround). The PCI scan
  checks **all functions** (real PIIX3/PIIX4/VIA
  layouts put the USB function at 0:07.2 / 0:01.2) and ignores controllers
  whose BARs the firmware left unassigned.
- **xHCI**: MMIO BAR0 (PCI class `0c03:30`), up to two controllers
  (`XHCI_MAX_HCD`), polled.  The Yoga 720 has the Sunrise Point-LP PCH
  controller and, behind its Thunderbolt bridges, the Alpine Ridge
  USB-C/Thunderbolt xHCI (PCI `3e:00.0`); the driver used to stop at the
  first one, so the Lenovo hub and the Logitech receiver were invisible.
  Each instance has its own state struct (page-allocated to keep the
  kernel BSS below the `0x9C000` wall) and the vtable's local index selects
  it; the interrupt-slot table records which instance owns each slot
  because `int_in_poll()` gets only the slot.
  The Supported Protocol extended capabilities include both USB2 and USB3
  protocol entries; direct SuperSpeed root-port devices are enumerated with
  a 512-byte EP0 and the port speed in the slot context.  The slot context
  also carries the 20-bit route string for devices behind a USB2 hub (the
  root port is in its own field) and the parent hub's slot id/port as the
  TT fields for a low/full-speed device behind a high-speed hub, plus the
  device's own speed (the root port runs at the hub's upstream speed), so
  the Logitech receiver on the Yoga's Lenovo hub enumerates.  The TT fields
  are the slot context's `tt_info` dword (`p[2]`), not `dev_info2`, and a
  hub slot is moved to Configured with a slot-only Configure Endpoint after
  Address Device: the xHC does not change the slot state from the USB
  `SET_CONFIGURATION` request, and a high-speed hub must be Configured
  before a downstream TT Address Device (otherwise the child gets
  Parameter Error `cc=0x11`).  A hub slot must also carry the **Hub** bit
  and its **Number of Ports** (the core calls the HCD's `set_hub` after
  reading the hub descriptor); without them a low/full-speed child's
  periodic `Configure Endpoint` is rejected with the same Parameter Error.
  A low/full-speed interrupt endpoint also encodes the descriptor's
  `bInterval` as xHCI Interval `floor(log2(bInterval)) + 3` (legal 3..11),
  not a fixed 1 (`int_interval()`), or the VL805 returns Parameter Error.
  An interrupt-transfer error is sticky: `int_in_poll` returns -1 until
  `usbhid`'s consecutive-error threshold detaches the device and the
  watcher rescans.  Re-arming after an error left no pending TRB on a
  Stall/transaction error, so the endpoint silently never delivered another
  report.  USB3 hub port-status decoding is not implemented.  `xhci_init()` waits for `CNR=0`,
  clears `RS` and waits for `USBSTS.HCH` **before** `HCRST` (the xHC may
  ignore the reset while running), waits 1-2 ms after the HCRST write before
  touching any other register (Intel CherryView/Braswell requires this, or
  the reset can be left partially applied), does the BIOS/OS handoff with a
  bounded wait for the BIOS-owned semaphore to clear, and only programs
  `CONFIG`/`DCBAAP`/scratchpads/`CRCR`/`ERST` once the post-reset controller
  is halted.  Port reset clears stale change latches, waits for `PRC` then
  `PED`, and adds the 10 ms USB2 reset-recovery delay.  Only a USB2 port
  is disabled (PED write) before the reset: on a SuperSpeed port that puts
  the link into SS.Disabled, which a hot reset does not leave.  Address
  Device programs the speed's fixed EP0 max packet size (8 low, 64 high,
  512 SuperSpeed) whatever the core passes; only a full-speed EP0 takes the
  core's 8-byte first guess and is then corrected with an **Evaluate
  Context** once the core reads the real `bMaxPacketSize0`.  Without that
  the VIA VL805 (`1106:3483`) on the 970A-DS3P kept an 8-byte EP0 for a
  high-speed stick, and the 18-byte descriptor read failed with Babble
  Detected, so a USB-booted stick never became `usb0` for `install`.  The
  Setup TRB's Transfer Type field is only set on xHCI >= 1.0 (reserved in
  0.96).  The init line (`xhci: <pci id> hci <ver> ...`) and every failed
  control transfer (request, completion code, PORTSC, slot/EP0 state) are
  always logged to COM1/netmon.  Enumeration uses the traditional scheme: **SET_ADDRESS before
  the first descriptor read**.  The xHCI SET_ADDRESS intercept creates the
  slot in the Enabled state and issues Address Device with **BSR=0**
  directly (Enabled -> Addressed), never leaving the slot in the Default
  state; the Default-state EP0 transfer was unreliable on the Braswell.
  The input slot context's Device Address stays **0** — the xHC assigns
  the USB device address and reports it in the output context, which the
  driver stores for later Configure Endpoint commands (writing a target
  address there makes Address Device fail with Parameter Error).  Control
  transfers wait 1 s, re-ringing the EP0 doorbell every 100 ms.  EP0 stages
  are encoded the way EDK2's XhciDxe does it:
  **each stage is its own TD** (IOC on the Setup, Data and Status TRB, no
  CHAIN).  This Braswell xHC never completes a chained multi-TRB control TD
  (CHAIN on setup+data, IOC on status only): the data stage hangs and no
  transfer event is ever posted, while the per-stage encoding completes and
  returns the descriptor.  IN data stages also
  set `TRB_ISP`.  PORTSC writes preserve only the read-only
  and RWS bits (`portsc_neutral()`, Linux's `xhci_port_state_to_neutral`):
  writing the raw read value back with just the RW1C bits masked re-asserts
  PR/WPR and resets the device *after* SET_ADDRESS, so the xHC then talks to
  an address the device no longer uses.
  Devices plugged in after boot bind through `asix.c`, which calls
  `netdev_hotplug()` so the dongle becomes the active NIC when the boot
  probe found none.
- **Mass storage** (`usbmsc.c/h`): the device probe claims a class 8 /
  subclass 6 / protocol 0x50 (SCSI transparent, bulk-only) interface, parses
  its bulk IN/OUT endpoints, sets the configuration and identifies the media
  with INQUIRY plus READ CAPACITY.  A multi-slot reader is probed per LUN
  after GET_MAX_LUN (up to eight slots; the EPIA's Alcor AU6362 maps LUN 0
  SD, 1 CF, 2 SM, 3 MS).  An INQUIRY identifies each slot, then capacity is
  checked in ascending order; the AU6362 stalls READ CAPACITY on an empty
  slot or an unsupported card and then refuses every later CBW, so the scan
  stops at the first stalled LUN (a later port reset recovers it) instead of
  spending the 5 s bulk-OUT timeout on each remaining slot.  The core runs
  the device probes after `probe_config()`, so a probe that wedges the
  control endpoint can no longer fail the enumeration and trigger three
  port-reset retries.  Commands use BOT CBW/CSW with the slot's LUN,
  512-byte blocks and at most 32 sectors (16 KiB, one EHCI qTD) per data
  stage; the 31 KiB stage made a cheap stick NAK the second qTD for seconds
  while it flushed the first 16 KiB.  READ(10), WRITE(10),
  SYNCHRONIZE CACHE, a BOT reset and endpoint-halt clear are implemented.
  Short bulk-IN chunks are accumulated within a BOT data stage; a READ(10)
  that completed with a non-zero CSW status gets REQUEST SENSE (a transport
  timeout goes straight to the reset), then three retries and a 1-sector
  fallback.  WRITE(10) has the same recovery now (sense, BOT reset,
  SET_CONFIGURATION once, three retries, a 1-sector fallback only after a
  SCSI status error, never after a transport timeout) and uses a 10 s
  CBW/CSW deadline (`MSC_WRITE_MS`) so a flash flush does not force a BOT
  reset mid-write.  SYNCHRONIZE CACHE gets a 60 s deadline (`MSC_FLUSH_MS`):
  a stick can spend tens of seconds committing its whole write cache, and
  the old 3 s timeout turned that into a failed flush plus reset/retry.  A
  flush rejected with ILLEGAL REQUEST / invalid operation code is reported
  as unsupported and treated as success (the stick has no cache command);
  other statuses log the stage/sense instead of resetting and repeating.
  Because the HCD keeps
  one bulk endpoint state per direction for every device, the driver resets
  the target's endpoint toggles (BOT reset + CLEAR_FEATURE on both endpoints)
  before the first command after switching devices; without it the first CBW
  or data stage was discarded and the command timed out for 3 s, then failed
  on the retry.  The first WRITE(10) after enumeration (or a full scan) also
  starts with such a reset, because the boot probe is read-only and leaves the
  write toggles at a parity the shared endpoint state need not carry.  BOT
  data stages pass `zero_packet = 0` to `usb_bulk_out()`:
  the CBW carries the exact length and real devices NAK an unexpected
  zero-length packet forever, which used to fail the first 512-byte write
  after a 2 s qTD deadline (QEMU accepts it, so only hardware showed it).
  A failed command logs the operation, LBA/count, HCD, ctrl/
  addr, BOT stage, CSW status/residue and sense key (transport failures say
  `transport`), so `format`/`install` output names the real cause.
  A timed-out bulk-IN transfer is cancelled through the HCD's
  `bulk_reset` and the BOT reset clears both host-side data toggles after
  the CLEAR_FEATURE requests, matching the device's DATA0 state (QEMU
  tolerates the mismatch, real EHCI hardware does not; without this a single
  timeout/unit-attention wedged every later transfer).  After the first
  failed attempt the driver also re-applies SET_CONFIGURATION once, which
  resets the device's endpoints/toggles without a port reset while keeping
  its address and endpoint numbers.  The boot background pass sets
  `usbmsc_set_probe_only(1)` so a stuck first media read is abandoned after
  5 s instead of running the reset/retry chain; a `storage` rescan uses the
  full path.
  `blk_scan()` registers present devices as `usb0..` (`BLK_USB`), so
  `storage`, the VFS mount path, `format` and `install` can use them.  A
  storage rescan does not re-enumerate the USB bus, so `usbmsc_blk_scan()`
  first drops a slot whose root port reads disconnected (an unplugged `usbN`
  must not reappear in the block registry).  A full `usb_scan` clears every
  slot up front (`usbmsc_scan_begin()`), because `device_probe()` only runs
  for devices that are present and a scan with no mass-storage device left
  would otherwise keep the last slot.  A reinserted device that enumerates
  at a new address on the same root port reuses the old slot instead of
  becoming a second `usbN`.  Bulk transfers exist on UHCI, EHCI and xHCI; an
  OHCI companion still leaves a storage or USB-NIC device unclaimed.  The
  UHCI driver chains max-packet-sized TDs (a UHCI TD moves one packet), up to
  32 per batch, and keeps separate bulk-IN and bulk-OUT queues so an armed
  receive cannot block a send.  A NAKed TD that the controller retired (QEMU
  does; real UHCI leaves it active) is made active again in place, so the
  same packet is retried with its toggle and buffer; the data toggles are
  tracked per direction across batches.  Every poll also nudges the QH
  element pointer forward when the controller left it on a completed TD
  (`qh_advance()`), which is what made multi-packet bulk transfers work on
  the PIIX3: the probe's single-TD commands succeeded and the first
  512-byte READ(10) stalled before.  The schedule's last QH loops back to
  the control queue for bandwidth reclamation only while a bulk chain is
  queued: an idle loop makes the controller walk the whole schedule every
  frame, and on a slow machine that PCI traffic visibly slows the framebuffer
  flush and PIO disk I/O.  `usb_delay_ms()` uses
  `get_ticks_ms()` only while interrupts are on and falls back to a
  port-0x80 delay when they are clear, because the tick cannot advance with
  IF=0.  Full speed caps a stick at
  about a megabyte per second.  The xHCI bulk-IN path arms one transfer per
  call and does not auto re-arm, so a consumer can alternate CBW, data and
  CSW buffers.  The installer reads the live image from `usb0`; direct
  USB3 root-port sticks work, a UHCI or EHCI stick works at its link speed,
  while USB3 hubs, UAS-only and 4Kn sticks are not usable.
- **Devices** (`usbhid.c`): every HID (class 3) interface with an
  interrupt-IN endpoint gets its own interrupt slot (USB_HCD_INT_SLOTS = 6).
  Boot interfaces (subclass 1, protocol 2/1) are used as-is in boot
  protocol; other class-3 interfaces are classified by reading their HID
  report descriptor (a mouse/pointer collection or relative X/Y input is a
  mouse, a keyboard collection is a keyboard; absolute pointers/tablets are
  ignored).  Composite devices (keyboard + mouse behind one receiver) and
  several devices can therefore coexist; mouse reports from all slots are
  merged.  Mouse reports are 3 bytes (`b0&7` buttons, signed dx/dy; HID's
  +y is flipped to the PS/2 convention).  Keyboard reports are 8 bytes
  (modifier byte + 6 keycodes); they are diffed against the previous report
  and decoded through a HID-usage → scancode-set-1 table (including 0xE0
  extended keys), then injected with `io_inject_scancode()` so the
  terminal/WM see exactly what a PS/2 keyboard would produce.  Since a boot
  keyboard only reports changes, `io.c` adds software typematic repeat
  (500 ms delay, 33 ms rate) for the last make code; real PS/2 hardware
  repeat keeps resetting the same timer.
  A Logitech Unifying receiver (`046d:c52b`) is handled specially on its
  DJ interface (2): the probe claims it, sends the HID++ switch-to-DJ
  command on attach (output report 0x20 `ff 80 3f 00`, then the short 0x10
  notification-enable report after 50 ms), and decodes the paired device's
  DJ reports (`report_type 2`, 12-bit X/Y, wheel) as a normal mouse.
  `report_type 1` is decoded as the eight-byte boot keyboard layout, so a
  paired Unifying keyboard keeps working after the switch.  A failed switch
  leaves the receiver in boot mode and the boot mouse interface (1) in use;
  that interface is decoded with its known high-resolution layout (report
  ID 2, 16 buttons, 12-bit X/Y, wheel) even when its report-descriptor
  request fails, and runs in report protocol regardless of a refused
  `SET_PROTOCOL`, so a receiver whose control endpoint is wedged on a UHCI
  companion still moves and scrolls.  The HID descriptor's
  `wDescriptorLength` is used for the report-descriptor request, so a short
  descriptor does not overrun a UHCI control-IN chain, and the optional DJ
  switch is skipped when that request or `SET_CONFIGURATION` failed, so a
  wedged control endpoint is not poked again.  Unlike Linux's
  `hid-logitech-dj` there is no HID++ notification or keepalive handling.
  The interrupt slots take a report length separate from the endpoint's max
  packet size (`USB_INT_MAX` 32), because the receiver's endpoint is 32
  bytes; boot HID devices keep 8-byte reports.
  `usbhid_poll()` (from `mouse_poll_update()`) also runs the hotplug
  watcher: root-port connect changes are enumerated (throttled to 250 ms).
  A port read must report disconnected three times in a row before the
  device is detached, and the TD error threshold is 50, so a single CCS
  glitch or a short low-speed error burst cannot kill a working device.
  Any detach sets `need_rescan`, which runs a clean full `usb_scan` from the
  watcher: a false port-loss leaves no CSC to wake the per-port path, so
  this is the only reliable recovery on the SB950.  A full scan (`lsusb`)
  also bumps `usb_generation()`, which makes `usbhid` detach and rescan, so
  `lsusb` can't leave the devices dead.  The BIOS PS/2 legacy emulation is
  deliberately disabled (PCI config `0xC0`) because the kernel now owns
  these devices.
- **Debug**: `ohci:` / `uhci:` / `ehci:` / `usbhid:` lines go to COM1 (and
  through the netlog mirror on serial-less boards); `mouseinfo` shows the
  active mouse backend, the Elan/Synaptics VID/PID when the I2C touchpad is
  present, whether a USB keyboard is attached, and the USB mouse's protocol
  (boot/report/DJ) and wheel support; a control transfer that fails logs its
  request, port and TD/qTD status words (`uhci: td ...`, `ehci: ctl ...`),
  always on.  `usb.c`'s
  `USB_DEBUG` and `usbhid.c`'s `USBHID_DEBUG` (both default 0) add
  scan/report tracing.  Headless tests: `make test-usb` runs
  `tools/qmp_cursor_test.py` (injects mouse motion with QMP
  `input-send-event`, verifies the cursor with `screendump`) and
  `tools/qmp_keyboard_test.py` (types with QMP `send-key`, verifies the
  screen output); the cursor test takes `--uhci`, `--uhci72`, `--multi` and
  `--hub` (a USB2 hub with the mouse on its downstream port) and both take
  `--hotplug`, `--xhci` and `--ehci`.  `make test-hid` feeds synthetic
  report descriptors (padded 8-bit, 12-bit and 16-bit axes, report IDs,
  buttons, wheel) to `hid_report.c` and checks the decoded frames, plus the
  Logitech DJ mouse report (short/long report, device index, 16 buttons,
  12-bit X/Y, wheel).
- **Limits**: EHCI drives high-speed root-port devices only (no TT/split
  transactions for low/full-speed devices behind a high-speed hub), hotplug
  watches root ports only (a device behind a hub is only enumerated when a
  scan runs).  A report-protocol mouse with a wheel is decoded from its
  descriptor (report IDs, button bits, X/Y and wheel), but a wheel-less
  report-protocol mouse and a report-protocol keyboard still use the fixed
  boot layout, so a device with an unusual report ID there decodes as
  garbage; a mouse whose descriptor is longer than the 240-byte read window
  and has its wheel beyond it falls back to the boot layout (no wheel).  The
  Logitech Unifying DJ receiver is decoded explicitly (the HID++ switch is
  sent on attach, DJ keyboard reports are decoded, and a boot-protocol mouse
  whose descriptor advertised a wheel reads byte 3 as the wheel), absolute
  pointers/tablets are ignored, and no USB keyboard means no keyboard at all
  if the BIOS legacy emulation was the only other source (`make net-dev`
  still reloads the kernel).  Only vertical wheel notches are used: the DJ
  AC Pan and the M705's tilt wheel are ignored, and HID++ high-resolution
  wheel multipliers are not implemented (one notch is 48 px).

## Serial debug monitor (`dbg`)

A ring-0 debugger driven over the serial link. On the PC type `dbg`, then drive
commands from the host with `make monitor` (picocom):

```
r <addr> <len>          read len bytes at addr -> hex dump
w <addr> <b0> [b1 ...]  write bytes at addr
i <port>                inb (read I/O port)
o <port> <val>          outb (write I/O port)
h                       help
q                       quit
```

The monitor runs inline (blocks the terminal), so it owns the serial ring buffer
and doesn't conflict with the kexec auto-detect. Reading arbitrary physical
memory is safe (no paging); writing can corrupt the kernel, so the usual loop is
inspect → `q` → `make dev` a fresh build.

## Headless debugging via serial (no display, no keyboard)

The terminal is framebuffer-only, so a headless QEMU gives you no easy way to
*type* commands or *see* output. The reliable workflow (used for `lsusb`) is to
temporarily mirror `io_putchar` to COM1, and to invoke the code under test
directly at boot — no keystroke injection needed:

1. **Echo the framebuffer to serial** — in `io.c` add `#include "serial.h"` and a
   `serial_putc(SERIAL_COM1, c);` at the top of `io_putchar`. Every `io_putstr`/
   `io_putchar` call (terminal prompt, echo, command output) now also lands on
   COM1. `serial_puthex`/`serial_putdec` (`serial.h`) are available for structured
   dumps inside drivers.
2. **Call the code at boot** — temporarily call the function under test from
   `kernel_main` (e.g. `usb_enumerate_and_print();` before `terminal_run()`), or
   `process_create(...)` from `terminal_run()` to exercise the process context.
   QMP `send-key`/`input-send-event` and HMP `sendkey` do **not** reliably reach
   the PS/2 keyboard in headless/VNC-without-a-client mode, so don't script
   keystrokes — script the call site instead.
3. **Run QEMU headless and read the log**:
   ```sh
   qemu-system-i386 -M pc \
     -drive file=floppy.img,format=raw,if=floppy \
     -drive file=root.img,format=raw,if=floppy \
     -serial file:/tmp/opencode/serial.log \
     -display none -vga std
   # ...then: cat -A /tmp/opencode/serial.log
   ```
   The `NebOS v<version> booted` line is already written to COM1 at boot, so
   serial is live before the framebuffer is up — a crash in early init still shows.
4. **Revert before committing** — remove the `io.c` echo and any boot-time call;
   `git status` should show `io.c` and `kernel.c` unchanged.

QEMU gotchas that bit once:

- The default `-M pc` (QEMU ≥ 11) has **no USB controller**. The `run-floppy`
  and `run-usb` targets therefore add `-device pci-ohci -device usb-mouse`
  (the OHCI path, same controller type as the ASUS ION); `make run-uhci` runs
  the same images with `-device piix3-usb-uhci -device usb-mouse` to exercise
  the UHCI backend. To keep the controller but leave a device out (hotplug
  test), drop it and use QMP `device_add`/`device_del`. A USB keyboard can be
  added the same way (`-device usb-kbd`); QMP `send-key` then types on it
  while the QEMU window's own keys still go to the PS/2 keyboard, so the dev
  loop stays usable. Cross-check the guest's view of the tree with the
  monitor `info usb`.
- `pkill -f qemu-system-i386` matches *your own shell command line* (it contains
  the string) and kills your script; use `pkill qemu` (process-name match) or
  kill by PID.
- When a harness drives a `-serial unix:...` chardev, connect **before** the
  guest boots (immediately after QEMU starts): QEMU discards guest output
  written while no client is attached, so a late-connecting reader misses the
  boot log (kexec tests that wait for it then mis-report a failed reload).

### Serial-less boards: save the COM1 capture to a file

`serial_putc()` feeds an always-on 128 KB COM1 capture (`bootcon_serlog_char()`,
allocated from the frame allocator by `bootcon_log_init()`), independent of
the `bootscan` thread.  The first characters are captured in a 256-byte BSS
buffer before the allocator exists and replayed into the capture once it is
up, so the log starts at the very first kernel line.  The capture keeps the
newest bytes: when full it drops the older half at a line boundary, which
keeps the buffer contiguous for the file write and lets the bootscan Serial
tab keep tailing.  `seriallog save <path>` writes it to a file; on a
laptop with no legacy COM1 (the Yoga 720), write it to the USB ESP and read
it from Linux after a reboot:

```
touchpad probe
seriallog show
```

`seriallog show` prints the whole capture on screen, so the trace is readable
even when no USB volume is mounted; `seriallog save /usb0p3/USBLOG.TXT` writes
the complete capture to the boot stick's FAT ESP instead.  The file contains the xHCI init lines for every controller,
every `usbhid:` attach/detach/first-report line, USB port-reset/Address
Device errors (with the completion code), and the touchpad probe's serial
copy (`tp_serial_status()` includes the LPSS id/BAR, component type,
private/reset registers, PMECTRL before/after and pad configs).  `/data` is
the installed data volume and `/share` is RAM-only.  `bootlog save` remains
the early boot-console log; `seriallog` is the COM1 driver log.

## Fatal exception screen (`panic`)

The on-screen debug overlay (`kdbg`: live counters, heartbeat, boot info rows)
has been removed.  The one diagnostic screen left is the fatal exception
banner: on a ring-0 fault, `exc_handler()` (`kernel.c`) calls
`panic_report()` (`panic.c/h`), which draws straight into the VESA LFB
(bypassing the shadow buffer and the WM) and mirrors the same data to COM1,
then halts.  Faults from ring 3 do not halt: the process is killed (with a
short message in its terminal and on serial) and the kernel keeps running.

What the banner and the COM1 dump contain:

- vector name/number and the CPU error code (`#PF` also decodes P/W/U/RSVD/ID),
- EIP, CS (ring), EFLAGS, and the faulting ESP (ring 0) or user ESP/SS,
- EAX..EDI and EBP,
- CR0, CR2, CR3, CR4,
- current pid/name and uptime ticks,
- up to 16 bytes at EIP (read only from mapped RAM and clipped at the page
  boundary, so the dump cannot fault again),
- a few stack dwords plus return-address candidates found by scanning the
  faulting stack page for values in the kernel image (`0x7E00..__bss_end`).
  `-O2` omits frame pointers, so there is no EBP-chain backtrace; the
  candidates are hints, not a true trace.

COM1 additionally gets 32 stack dwords and every candidate, each with its
offset from the faulting ESP.  Addresses are raw kernel addresses: resolve
them with `nm kernel.elf` / `addr2line -e kernel.elf <addr>`.

Wiring: `timer.S` builds a `struct exc_state` (GPRs via `pusha` and the CPU's
exception frame, including the error code that the old stubs discarded) and
passes it to `exc_handler()`; `panic.h` documents the layout.  The banner
caches the LFB geometry lazily, so no boot hook is needed.  The MTRR dump and
the NIC bring-up trail that used to fill the info rows now go to COM1 only
(`mtrr.c`, `r8168.c`).  The IRQ1 storm guard still masks a storming keyboard
and the WM falls back to polling (`io_keyboard_irq_masked()`).

## Conventions & gotchas

- **Freestanding C** — the kernel has no libc, no `malloc`, no `printf`; use
  `io_putstr` / `io_putchar` / `io_puthex` (`io.h`).  Ring-3 commands link
  the in-tree `libc.a` when they need allocation or standard string/stdlib
  functions; the `SYS_MEM_*` syscalls are internal to the libc backend.
- **Paging is on but flat** — identity-mapped 4 MB pages (`paging.c`), so
  physical == virtual for lowmem (below 1 GB).  A frame from
  `mm_alloc_user_page()` may be highmem: never dereference it by its
  physical address, use `kmap()`/`kunmap()`. Still no per-process address spaces or process
  isolation: everything runs ring-0 and shares the address space.
- **Fresh memory is not zeroed** — `mm_alloc_page`/`kmalloc` hand out whatever
  RAM contained; QEMU starts guest RAM cleared, real hardware does not, so a
  structure whose fields are read before being written must be cleared on
  allocation.  `clear_proc()` (`process.c`) exists for exactly this: a stale
  `procs[i].cr3` made the boot-time MMIO mapping (then `paging_map_mmio_cr3`,
  now `process_sync_kernel_pde`) fault on the board while QEMU was fine.  Anything between `MM_MAX_PHYS` (1 GB) and
  the user windows is *unmapped*, so a wild pointer there is an instant #PF.
- **All drawing goes into the current render target** (the shadow buffer by
  default; `vga_target()`, see the graphics bullet); the main loop flushes the
  pending damage rects to VRAM on every iteration (byte
  budget, see `VGA_FLUSH_BUDGET_BYTES`) so small updates (cursor, a keystroke)
  reach the screen within a loop instead of waiting for a fixed tick. A window
  drag flushes its rectangles immediately (`wm_drag_shadow`) so each step is
  one consistent frame. Full-screen programs call `vga_clear_rgb`.
- **FAT is read/write** — FAT12/16/32 read plus write/delete/mkdir/rmdir
  and rename/move (same-directory renames and cross-directory moves; a
  moved directory's `..` is repointed at its new parent).  A created or
  rewritten entry is stamped with the local wall clock (creation, write and
  access date/time); an RTC before 1980 clamps to the FAT epoch, so an entry
  never reads back as the invalid 1980-00-00.
  FAT32 allocation uses an FSInfo-seeded free-cluster hint; the FSInfo
  free-count is not updated.  Directories grow by appending zeroed clusters
  (FAT32 root and subdirectories; the fixed FAT12/16 root cannot grow), and
  every FAT entry update writes all FAT copies so the mirrors stay equal.
  VFAT long names have VFAT `0x0F` entries before the short entry: reading
  accumulates/validates the sequence and checksum, writing generates a `~N`
  short alias when the name is not an exact 8.3 name (or an upper-case exact
  alias for a lowercase 8.3-shaped name), and lookup matches the long name
  and the short alias case-insensitively (UTF-8 <-> UTF-16, up to 255 units).
  Deletes/renames remove all LFN slots; names are validated against the
  Windows-forbidden characters and trailing dot/space.  A new file's data
  chain is written before the directory entry commits and the old chain is
  freed only afterwards.
- **Keep the memory map in sync** — hardcoded addresses appear in `.S`, `.c`, and
  linker scripts; changing one without the others breaks boot/loading.
- **Parent death is the default** — `parent_pid` is part of every PCB; exit,
  kill and the reaper kill descendants.  Spawn sites that must outlive their
  launcher use `SYS_SPAWN_DETACH` (attach to the caller's parent/session).
  Do not make a daemon a root process just because it is long-lived: put it
  under init or detach it to the session.  Kernel threads are roots.
- **No syscall ABI compatibility for now** — `struct sys_spawn` grew a flags
  word and `TTY_MAX`/the tty API changed.  Rebuild the kernel, command pack,
  `root.img`, UEFI payload and Linux harness together; an old rootfs or an
  old command on `/share`/FAT is not expected to work.
- **Ring-3 data segments** — when an IRET returns to ring 3, the CPU nulls
  DS/ES/FS/GS whose DPL is below CPL 3.  Every stub that loads 0x10 to run
  kernel code must therefore restore the user data selector (0x23) before
  returning to a ring-3 context: use `IRQ_RETURN_DS <cs_offset>`
  (`irqret.inc`), as `switch.S`, `timer.S` and `syscall_stub.S` do.  The
  macro also disables interrupts before the selector load and the IRET: a
  syscall handler may enable them (SYS_WM_PRESENT does around the damage
  flush), and a timer tick landing in that window would enter with a ring-0
  frame, restore DS=0x10 and let the final IRET null the user's DS.  QEMU
  does not model this nulling, so a missing restore only fails on real
  hardware (symptom: ring-3 #GP on its first data access, e.g. a store
  through a pointer).

## Known issues (candidates for future tasks)

1. `power.c` still has no AMD P-state path.  The FX-6350 (family 15h model 2)
   runs at the BIOS P0 and `power`/`cpufreq` report unsupported; the CPU
   temperature is supported through `D18F3xA4`.  A minimal family-15h
   governor would read `MSRC001_0064..006B` (COF = `100 * (FID + 0x10) >>
   DID`) and write the 3-bit index to `MSRC001_0062`, but it is not required
   for boot or the desktop.  The AMD WC MTRR path is supported through the
   separate free-entry/zero-high-mask path described above; the Intel/ION WC
   paths are unchanged.
2. `vga.c` `draw_flush_debug_square()` — leftover debug artifact, still draws a
   color-cycling 32×32 square in the corner on every flush.
3. No per-process address spaces or process isolation (paging is identity-mapped).
4. FAT: FSInfo free-count not updated; the fixed FAT12/16 root cannot grow
   (directory chains of FAT32/subdirectories do grow).
5. `disk.c` `fdc_reset()` and `fdc_init_once()` overlap/duplicate logic.
6. Highmem limits: RAM above 4 GB is ignored (it would need PAE), and on a
   4 GB board the PCI hole leaves ~3-3.5 GB usable.  Highmem only backs
   ring-3 pages, so the 1 GB lowmem zone (kernel structures, canvases,
   contiguous buffers) can still run out first.  One process is still capped
   by `USER_HEAP_MAX` (128 MB) and the 4 MB image/stack window; raising that
   needs demand paging (`[USER_BASE, IOMAP_BASE)` is free for it now that
   MMIO lives in the ioremap window).  The window is 1 GB of 4 KB pages
   with 96 mapping records and no unmap: a driver that keeps remapping
   would exhaust it (ioremap logs `window full` and returns 0).
7. `display` (needs a GPU snapshot) and `lsusb` (a 45-byte wrapper around
   the USB tree printer) are the last non-privileged commands still living in
   the kernel, plus the privileged ones (`peek`, `poke`, `dbg`, `serial`,
   `kexec`, `reboot`, `poweroff`, `format`, `install`, `ps`/`kill`,
   `backlight`/`keytest`).
8. The rootfs pack is inflated into one contiguous page-allocated run at
   boot, capped by `RAMFS_MAX_DECOMPRESSED` (10 MB); a larger pack fails to
   load (the USB rootfs partition is 8 MB, so this only bites if the
   compressed image outgrows it).  The legacy stage copies the
   compressed pack directly to `0x900000` with a protected-mode
   `rep movsb`, so the cap is `PACK_MAX` 4.5 MB (raised from 1 MB for the
   WiFi firmware, from 2 MB when the browser grew and from 4 MB when the
   rebuilt ring-3 commands crossed it; it ends at `0xD80000`, inside the
   16 MB no-E820 fallback).  A 4.15 MB pack was boot-tested on the legacy and
   UEFI paths and over `net-dev`.  The browser and
   its ring-3 dependencies are compiled with function sections and linked
   with `--gc-sections`; the current full pack with the UI fonts, the three
   WiFi firmwares (7265D 1,036,312 bytes, ~442 KiB gzip; 8265 2,432,528
   bytes, ~945 KiB gzip; 6000 454,608 bytes, ~204 KiB gzip), the RTL8821A
   firmware and tables (31,898 + 11,668
   bytes), the 18 full-colour app icons, the pci.ids/usb.ids name bundle
   (1,531,755 bytes, ~0.5 MB gzip), the startup chime (91,434 bytes, ~82 KB
   gzip) and `install/kernel.bin` is
   ~4.27 MB gzip (~444 KB under the cap), inflating to ~10.01 MB, which adds
   about two seconds to the boot; the floppy lite pack is ~926 KB gzip
   (vendors and classes only, no device names) and deliberately omits the
   firmware, the cursor bundle, `install/kernel.bin`, `bin/tz`, the startup
   chime and the browser
   (`BROWSER` on `root.img` is the floppy copy).  `libdeflate-gzip -12` is
   still preferred.  Over 115200 serial a raw `cmds-dev` pack (9.8 MB) now
   takes about twelve minutes; use `net-cmds` (~45 s in QEMU).
9. SMP is **ACPI/MADT only**: no Intel MP-table fallback, so a Pentium II SMP
    board that exposes only MP tables stays UP (deliberate; there is no test
    hardware).
10. There is no IOAPIC driver.  The BSP keeps the 8259 PIC on LAPIC LINT0
    (ExtINT); `lapic_init_bsp()` runs in `timer_init()` before `sti` and again
    in `smp_init()`, and the PIC IRQ stubs send the LAPIC EOI too.  After ACPI
    init, `ioapic_mask_all()` masks every normal IOAPIC redirection
    entry (ExtINT entries are left alone in case the 8259 is routed through an
    IOAPIC pin).  APs mask LINT0/LINT1 and only use their LAPIC timer/IPIs.
    Device IRQs never reach an AP, and `pit_irq_stub` should be treated as
    BSP-only.
11. The BKL serializes all kernel execution: a long FAT/disk operation, a
    non-network driver wait or a big shadow-buffer operation can stall syscalls
    on the other CPUs for its duration.  Disk *reads* are split into 16 KB
    chunks by the chunked readers (`u_read_file`, `afile`'s fd window, the
    ELF loader), so the stall is one chunk; a whole-file `SYS_WRITE_FILE`
    (a large WebDAV PUT), a mount rescan or a format still holds it for its
    full operation.  `bkl_pause()`/`bkl_resume()` is used
    for serial/raw-network waits, the format raw-sector loop and the installer's
    target writes; the installer keeps the BKL only for its source-read burst
    so a USB source cannot be re-enumerated mid-read.
12. Kernel threads (kworker, kexec/payload, kernel commands) are pinned to
    the BSP.  Only ring-3 processes use the APs, so a single CPU-bound kernel
    driver still limits throughput.
13. Page-table updates for another CPU's running process (e.g. an MMIO mapping)
    rely on not-present TLB entries not being cached; there is no cross-CPU
    TLB shootdown.  No process shares an address space with another, so normal
    process teardown is unaffected.
14. Image library limits: arithmetic JPEG and CMYK are rejected; EXIF
    orientation is applied but ICC/gamma is ignored; animated GIF frames are
    composited (the viewer plays them), but APNG/WebP remain unsupported.  The
    whole file is read into memory (4 MB cap in the viewer) and very large
    photos still need DCT-scaled/streamed decode before they fit the 128 MB
    arena.
15. `img_draw()`'s box-filter downscale runs on the CPU.  The browser now
    caches a display-size bitmap per image (`br_image.disp`) and paints 1:1;
    remote `<img>` decodes in the warm `curl __serve` helper at the CSS box
    (the UI only reads the published RGB565+alpha bitmap), so the UI thread
    no longer runs the IDCT.  Local images and backgrounds still decode
    in-process; the viewer caches one image at its window size, and chat
    caches 480x320/32x32 bitmaps.  The in-process paths are still limited by
    the full-size `img_estimate()` arena (24 MB browser, 12 MB chat), so an
    image above the arena cap is rejected before the reduced decode runs.
16. `files` recognises images by file extension only (`.png .jpg .jpeg .gif
    .bmp .tga .ppm .pgm .pbm .ico .cur .pam`); a magic-based fallback would
    also open extensionless files in the viewer.  Automatic decode-at-scale
    for oversized images is still missing.

17. WebDAV limits: one request per accepted connection (the server handles
    it to completion before accepting the next; up to 8 listeners / 16
    connections system-wide, four-slot backlog per listener, each queued
    connection holding its first 1 KB with a zero window),
    files are buffered whole (the buffer is sized from the request and grown
    in 64 KB steps, capped at 64 MB; a larger PUT/COPY gets 413, an allocation
    failure 507), so MOVE/COPY across mounts (and COPY of a larger file or
    tree) is bounded by that 64 MB per-file buffer; PROPFIND treats Depth:
    infinity as one level, ignores requested property lists and returns a
    fixed `getlastmodified` with no ETag; LOCK/UNLOCK return a token but do
    not actually block conflicting writes; PROPPATCH is answered 200 without
    persisting; there is no authentication.  Sends use a four-segment window,
    and keep-alive is off, so parallel gvfs clients serialize but do not
    wedge.  The body read timeout is an idle timeout (progress restarts it),
    so uploading a large file is bounded by the link speed rather than a
    fixed total time.
18. FAT limits: VFAT long names are read and written (UTF-8 converted to
    UTF-16, at most 255 UTF-16 units; Windows-forbidden characters and
    trailing spaces/dots are refused), but there is still no permissions,
    symlink or journal support, names are case-insensitive, and a power loss
    during a rename/delete can leave leaked clusters or duplicate entries
    (the short entry is committed last on create/write; there is no fsck in
    the image).  A FAT12/16 fixed root directory cannot grow, and the FSInfo
    free-count is not maintained.
19. The shared TCP stack (client sockets and listeners) and the packet-level
    net commands are mutually exclusive: a raw acquire
    (`netdev_acquire`) fails while any TCP socket is open, and
    `SYS_TCP_CONNECT`/listeners fail while a raw owner exists.  A raw acquire
    drops every listener (with its connections) and the servers re-listen
    when it releases the NIC.  With no raw owner, up to 8 listeners and 12
    client sockets run together.
20. `/share` is RAM only: a reboot/kexec starts empty, and the 16 MB cap is
    charged against the 1 GB lowmem zone.

21. The TCP listener/connection tables and their 4 KB receive queues are
    page-allocated (one block, ~86 KB in the lowmem zone), not BSS; the
    old 8 KB of early-request buffers and the shared 4 KB queue moved out
    of the image.  The FAT listing cache also lives in a page-allocated
    block.
    The command pack is out of the kernel now; after the WiFi/install code
    and the per-connection TCP queues moved to the frame allocator, `_end` is
    ~0x8ef20 before (with the 6200/6300 DVM layer, the RTL8821AU driver, the
    8×16 boot-console font, the IOAPIC/AMD-thermal additions and the safe
    AMD MTRR path, the 32x32 cursor save buffer and the mount-policy table)
    ~0x8bf20 once the frame bitmap moved out of BSS; with the ioremap
    window, the EHCI handoff fix, the boot-scan log ring, the init bootstrap,
    parent-pid tree kill, the tty control syscalls and `TTY_MAX` 16, the
    early BSP LAPIC/EOI, the boot-stage markers, the Synaptics touchpad, the
    HID report-descriptor mouse layout and the three-source boot log
    (Boot/Serial/Scan) it is ~0x8fda0, ~0.6 KB below the then-`0x90000` wall.
    Moving the 3 KB window table to the frame allocator (dialog windows)
    left `_end` at 0x8fdc0; the EHCI bulk qTD chain, per-address toggle
    state and the USB mass-storage diagnostics bring it to 0x8fe60.
    The xHCI hub-slot/interval diagnostics and endpoint recovery bring it
    to 0x8fea0.  The ext2/3/4 driver, ext4 formatter, GPT reader and the
    wider VFS name/path buffers bring `_end` to 0x995e0.  The AC'97/VIA/
    Intel audio backends and the PCM core (`ac97_via.c`, `ac97_ich.c`,
    `ac97_core.c`, `pcm.c`, `audio.c`, `pcspk.c`, `sys_audio.c`, all `-Os`)
    bring it to 0x99c60 (`make size`), ~9 KB below the 0x9C000 wall.  The
    OHCI HCCA page
    adds 4 KB of uncached BSS (one page instead of a page-allocator HCCA);
    the Sony EC/SNC backends bring `_end` to 0x9a6e0, and the PS/2 controller
    init fix (drain, deterministic config, probe flush) to 0x9b6e0.  The UHCI
    bulk queues pushed the image past the 4 KB BSS alignment (`.data` crossed
    0x76000, moving the whole BSS up a page); the FAT listing cache
    (`fat_cache`, 2 KB) now lives in a page-allocated block, which brought
    `_end` to 0x9bea0 (the bulk queues' QHs), 0.35 KB below the `0x9C000`
    wall.  The 8 x 4 KB process fallback stack pool (`process.c`) and the
    installer's 12 KB bounce buffer (`install.c`) then moved to
    `mm_alloc_pages()`, which brought `_end` to 0x90ec0.  The netkexec
    receive-poll/yield and repeated-final-ack change (~320 bytes of code) was
    the "few hundred bytes" case: `.data` crossed 0x77000, so the 4 KB-aligned
    BSS moved up one page and `_end` is 0x91ec0 (~41 KB of headroom);
    `.data` then ended at 0x77098.  The automatic link policy (`netmgr.c`,
    `netdev` presence/preference helpers, the `netmgr` command) added ~2 KB
    of code and the `.data` end crossed 0x78000, moving the page-aligned BSS
    up once more: `_end` is 0x92f00 (~37 KB of headroom), `.data` ends at
    0x78320, 3296 B below the next 4 KB boundary.  A few hundred more bytes
    of code will cross it again (+4096) -- harmless now, but `make size`
    prints the distance.  The device-name lookup (`devids.c`, `idsdb.c`)
    adds ~8 KB of code and crossed that boundary again: `.data` ends around
    0x7b360, BSS starts at 0x7c000 and `_end` is around 0x95f20 (~24.8 KB of
    headroom).  `make size` always reports the live numbers.  The shared
    listener/connection tables moving out of BSS brought `_end` to 0x948a0
    (~30.5 KB below the `0x9C000` wall).
    The WM and `sys_wm.o` build with `-Os` because their extra settings code
    otherwise pushed the `.data` end across a page boundary and moved the
    4 KB-aligned BSS by a whole page; the visible-frame geometry puts
    `wm.o` at `-Oz` to stay on the near side of that boundary.  `bootcon.o`
    builds with `-Os` for the same reason (its unified log reader at `-O2`
    crossed that boundary), and `xhci.o` builds with `-Oz` because its hub/TT
    and recovery code otherwise pushed `.data` across 0x6C000 and moved the
    page-aligned BSS up 4 KB.
    The blit backend framework (`blit.c`), the Cirrus BitBLT and VIA 2D drivers
    and the `gfxbench` GPU surface test add about 8 KB of text; `cirrus.o`,
    `via.o`, `blit.o`, `gpu.o`, `gfxbench.o`, `display.o`, `gfx.o`, `fbtext.o`,
    `net.o`, `cursor.o`, `mtrr.o`, `bootcon.o`, `syscall.o`, `sys_wm.o`, `ati.o`,
    `paging.o`, `radeon.o` and, after the LFN support, `vfs.o`, `ext.o` and
    the cold driver set build `-Oz` to keep the image at `_end 0x9be40`
    (448 B below the `0x9C000` wall; `.data` ends at `0x874ac`, 2900 B below
    the next 4 KB BSS page move).  The ring-3 USB client service and scanner
    stack later moved the EHCI controller array and USB mass-storage state to
    page-allocated memory and set `kernel.o`, `elf.o` and `kmalloc.o` to
    `-Oz`; `make size` now reports `_end` 0x9af20 (4320 B below the wall),
    `.data` ending at 0x87d30, and `kernel.bin` 524080 B = 1024 sectors
    (0 left in P1).  VRAM
    surfaces are page-aligned so the WM's user mapping starts at the same
    byte as the engine's base; the software cursor draws into the WM draw
    surface in direct mode and its `vga_fb_present_rect()` copies that rect
    to the display through the engine.  `wm_show_display()` copies the whole
    back buffer to the display at boot release, `via_wait_idle()` waits for
    both the VIA queue-empty flag and the busy bits, and `move_window_pixels`
    clips the old/new window rectangles to the screen, subtracts the floating
    overlay rectangles from the copy source, and engine-copies the remaining
    visible intersection, so dragging a window past a screen edge or under the
    dock only repaints the exposed strips and the occluded parts.  The split
    copy pieces are ordered so a destination never overwrites an unprocessed
    piece's source when the movement overlaps.
    The SB16 backend pushed the image into the wall; the RNDIS device state
    (8.7 KB of USB bounce buffers, `rndis.c`) moved from BSS to three
    page-allocated lowmem pages in `rndis_register()`.  The 3C900 driver
    (`3c900.c`) adds its page-allocated rings and code with no BSS growth;
    the gameport/joystick driver then moved the ASIX USB NIC's two DMA
    buffers (3.5 KB, `asix.c`) and the netkexec receive/reply frames (3 KB,
    `netkexec.c`) to one page-allocated page each; the two scan buffers in
    `vfs_mount_all()`/`vfs_mount_usb()` now share one static buffer.  After
    the FAT long-name work `make size` reports `_end` 0x9be40 (448 B below
    the 0x9C000 wall), `.data` ending at 0x874ac (2900 B below the next 4 KB
    BSS page), `kernel.bin` 521900 B = 1020 sectors (4 left in P1).
    The remaining limit is kernel code/buffers only.

22. Browser limits: JavaScript runs inline and external classic scripts on
    QuickJS (ES2025) with the DOM surface described above (creation/mutation/selectors/
    attributes/classList/dataset/style/innerHTML/timers/events).  Event
    listeners support capture/bubble, `preventDefault`, `stopPropagation`,
    `Event` and `document.createEvent`, the `{capture, once}` options
    object, `handleEvent` objects, duplicate-registration suppression,
    inline `on*=` attributes and `el.onclick = fn`/`window.onload = fn`
    handler properties (2048 listeners per page); `Event` and its
    subclasses are subclassable constructors and `EventTarget` is
    constructible; still missing: `passive`/`signal` options on element
    listeners.  POST uses
    `application/x-www-form-urlencoded`; a redirected POST follows as GET,
    and `enctype=multipart/form-data` plus file inputs are unsupported.
    ES modules, `fetch`/`XMLHttpRequest` and Web Storage work (see the
    browser bullet) with these limits: fetch()/XHR block the page while they
    run (no streaming bodies, no upload progress), `FormData` is sent
    urlencoded (no multipart/files), request headers are forwarded (with
    `Origin`/`Referer` added) but response headers other than
    `Content-Type` are not exposed, bodies are text (Latin-1/UTF-8, no
    binary `arrayBuffer`), CORS is not enforced, Mutation/ResizeObservers
    never fire, and IntersectionObserver checks real layout boxes against
    the viewport/root clipped by overflow ancestors (re-checked on scroll
    and DOM mutations; thresholds and px rootMargin supported).
    There are no real Web Workers (a shim acknowledges event-queue
    messages) and no full WebCrypto AES (a Tidal-scoped reversible
    compatibility subset answers its credential store; `subtle.digest`
    is real).  Module loading is
    sequential apart from the modulepreload pass.  `crypto` entropy is the
    weak Math.random/clock mix (fine for PKCE nonces, like the TLS DRBG).
    On QEMU's NE2000 the four parallel module downloads can overrun its
    small RX ring and stall TLS handshakes into a 10 s timeout; use e1000
    (the shared receive-window budget in `tcp.c` limits, but does not
    rule out, such overruns).
    `Intl` is a small en-US subset: the locale argument is ignored (a
    `de` formatter prints English), every date is formatted in UTC
    whatever `timeZone` says, `DisplayNames` knows ~45 languages and ~18
    regions (others fall back to the code), and number rounding goes
    through binary `toFixed` (ICU rounds the decimal value, so a few
    halfway cases differ).
    `DOMParser` and `document.implementation.createHTMLDocument` return an
    inert detached document (its nodes live in the page arena; markup goes
    through the innerHTML fragment parser, split at `<head>`/`<body>`),
    which is enough for jQuery's probe, parseHTML and DOMPurify but not a
    separate XML parser.  The page document's `getElementsByTagName`/
    `querySelector(All)`/`getElementsByClassName`/`getElementById` called on
    an inert document (`.call(parsed, "body")`) answer for that document:
    DOMPurify used to get the page's real `<body>` and empty it.
    IndexedDB cannot store anything (every open fails).
    `document.cookie` sees HttpOnly cookies too (the jar does not record
    the flag), ignores `Domain`/`Expires` beyond the jar's rules, and local
    pages have none.  There are no `<iframe>` documents, so consent managers
    that render in an iframe (golem.de's Sourcepoint) wait forever.  The
    128 MB heap can still run out on a page heavier than tagesschau.de or
    theverge.com (both needed more than the old 64 MB: `InternalError: out
    of memory`).
    Also missing: `document.implementation.createDocument`, canvas/2D/WebGL contexts
    (`<canvas>.getContext()` returns `null` for every type, like a browser
    with them disabled, so MapLibre on maps.nebulon.de reports "Failed to
    initialize WebGL" instead of a TypeError), user-state
    pseudo-classes (`:hover`, `:focus`, ...), `:nth-child(... of S)` and
    pseudo-elements other than `::before`/`::after`; generated content is
    text, or an empty icon box with a background colour and a `data:`
    background image (no borders/padding, counters, `content: url()` or
    remote background images on pseudo-elements; text pseudo-elements
    inside flex/grid containers are not emitted).
    `getComputedStyle` returns the engine's
    known properties (display, box metrics, colours, fonts, borders,
    background and transform state), and `style`/`dataset` cover inline state rather
    than computed style.  Libraries that need those APIs (jQuery plugins
    beyond Bootstrap's tooltip, Angular apps that use `$http`) still log
    errors even though the static page renders.  CSS also lacks multiple
    background layers, `background-attachment`, 3D/perspective transforms
    and transformed text/descendants (`scale`/`rotate` paint the element box
    and inline images; layout geometry is unchanged), gradients (a gradient
    background falls back to its last solid colour), or other CSS `color-mix` forms.
    `color-mix()` is limited to `in srgb` with `transparent` for background
    alpha; `box-shadow` has basic support: comma-separated outer layers are folded
    into one soft drop shadow (summed alpha, weighted offset, largest blur
    and spread; `inset` layers ignored) composited behind the box and
    skipped inside it; very large (over 400k px) shadow areas are skipped
    to keep cards cheap.  `accent-color` is inherited and parsed for
    range/checkbox controls.  `overflow: hidden` boxes with `border-radius` (px or
    percentage) clip their descendants to the rounded shape: the box's
    pixels are snapshotted before the children paint and restored outside
    the corner arcs afterwards (`ngui_round_coverage`), so images, code
    blocks and text all stay inside; the clip handles up to 8 nested rounded
    boxes.
    Transitions animate only `opacity` (painted only on absolute/fixed
    boxes; in-flow translucency paints opaque) and `translate()`; colours,
    sizes, `scale`/`rotate`, `@keyframes` animations, per-property
    durations/delays in one `transition` list and `transitioncancel`/
    `transitionstart` are not supported, and every animation frame is a
    full page re-render (~25 ms on the host, several times that on the
    ION, so slides are choppy there).
    A non-uniform `background-size` uses the width scale for both axes.
    CSS custom properties (`var()`: one document-wide table, expanded when
    a sheet is parsed; a custom property changed at runtime through
    `style.setProperty`/`cssText` on `:root`/`html`/`body` re-expands every
    rule that referenced it, while a change on a component element only
    updates the inline style attribute; definitions on `:root`/`html`/`body`/`*`/`:host`
    win, a component-level definition applies only while no other rule
    gives the name a different value, otherwise `var()` uses its fallback
    -- Font Awesome's competing `--fa-width` values made every icon 100%
    wide; rules touching such names are re-expanded per element against
    that element's own matched rules, but values are not inherited from
    ancestors' rules), percentage heights (against the containing block's definite
    height, `lay.cb_h`, with the viewport for `html`/`body`; exact when the
    containing height is definite and auto when it is indefinite -- the
    older minimum-height workaround is gone now that overflow boxes clip
    and scroll; visible overflow still extends the document's scrollable
    height through `layout_overflow_y`, and a viewport-sized clipping body
    disables page scrolling), `overflow-y: auto`/`scroll` inner scroll
    containers (a definite height or flex stretch; children are clipped to
    the padding box with `ngui`'s 16-deep clip stack, `img_draw()` folds
    the active clip into its own rectangle, wheel/touchpad and
    PageUp/PageDown scroll the innermost container under the pointer with
    chaining to the page, a slim overlay bar shows while the pointer is
    over the pane, `element.scrollIntoView` scrolls the nearest scrollable
    ancestor, and the flex column layout grows/shrinks items with
    `flex-grow`/`flex-shrink` where only `min-height` or clipped items can
    shrink below their content), flex rows with wrap/grow/gap/justify/
    align, CSS grid with track lists, areas, named lines, spans and
    auto-placement (`grid-auto-flow: column` only as one implicit column
    per item in a single row; no `dense`, `grid-auto-rows`/`-columns`,
    subgrid, `justify-items`/`justify-self`, `order`, or
    `minmax()`/`calc()` track sizes beyond a px/% minimum; a grid item's
    paint order is row order), `aspect-ratio`, inline-block
    runs (plain inline boxes honour horizontal margins, including negative
    margins via signed run gaps, and mixed text/replaced runs align on a
    shared baseline with images/controls sitting on it), basic proportional
    table columns, table rowspan/colspan/percentage
    columns and inline SVG (filled/stroked geometry, `use`/`symbol`,
    transforms; gradients, patterns, clip paths, masks, filters, markers and
    `textPath` are not rendered, a gradient paints its average stop colour;
  content under a mask painted with a gradient/pattern is skipped, other
  masks are ignored)
    are supported.
    `position:fixed`/`absolute` boxes are deferred and painted above the
    flow; a positioned box with auto width and neither `left` nor `right`
    set is shrink-to-fit (CSS 2.1 10.3.7), a fixed box has no
    `offsetParent` in the JS getter, and the deferred pre-fill/clip uses the
    measured border box (Pankow's popover positioned and clipped correctly
    instead of covering the sidebar); `z-index` sorts that deferred list (a
    page with negative `z-index` boxes is rendered twice by `render_page()`:
    those boxes first, at the positions the first pass found, then the flow
    without the html/body background, `skip_root_bg`, then the other boxes);
    `position:relative` shifts
    painting without moving flow (and joins the deferred stack when it has a
    z-index), and `position:sticky` supports top and
    bottom offsets and clamps to the containing block.  `prefers-color-scheme`
    media queries are ignored so the page's base palette is used, and
    `forced-colors`/`prefers-contrast`/`hover`/`pointer` are answered for a
    normal-contrast mouse screen.  A flex row narrower than 160 px is still a
    row when its items fit, and `align-self` overrides the row's
    `align-items`; a clamped `max-width` makes `margin: auto` centre the
    box.  Block
    `width`/`max-width`/`min-width`, content-box `height` with `min`/`max`,
    `box-sizing: border-box`, `margin: 0 auto` and `calc(percent ± px)`
    work in widths, margins/padding, heights and min/max;
    percentage widths resolve against the containing block.  Float support
    covers Bootstrap grids and article floats: consecutive floated blocks are
    laid side by side with percentage/px widths, left floats pack from the
    row's left edge and right floats from its right edge, inline floats are
    blockified (Bootstrap floats the navbar brand and its text links), inline
    text and normal blocks following a float wrap beside it (a block with a
    background/border, a table or a flex/grid/overflow box starts below,
    and so does any block when less than 120 px is left beside the float),
    `clear` advances past the active float, and a float without a width
    uses a text-width estimate.  Floats that start in one block and should
    keep shortening the lines of a later, unrelated block are cleared at the
    end of their container.  `@media` width
    blocks are evaluated against the canvas width at page-parse time, so a
    window resize does not re-evaluate them until the next load.
    Percentage `left`/`right`/`top`/`bottom` offsets resolve against the
    containing block width/height instead of the viewport at parse time, so
    an indicator with `top:50%; right:-2em; transform:translateY(-50%)`
    centres beside its control.  `font-size`
    maps to real pixel sizes
    (8..48), `font-weight` selects the bold face, `font-style: italic`
    selects the italic face, `font-family: monospace` selects Liberation
    Mono, and nested `em`/`%` font sizes, `em`/`rem` widths, and
    margin/padding percentages/`em` resolve against the containing
    width/element font (root for `rem`).  Page text (HTML text, entities,
    `innerHTML`, script-set text and generated `content`) is UTF-8: the
    parser keeps code points above U+00FF as UTF-8 instead of folding them
    to Latin-1 or `?`, and layout measures and paints through
    `ngui_text_width_face_utf8()`/`ngui_text_px_face_utf8()`.  That is what
    makes icon fonts work: Font Awesome's `content: "\f007"` reaches the
    private-use glyph, and `BR_MAX_CONTENT` (4096) holds the ~2000 icon
    rules of its stylesheet instead of dropping everything past the first
    512.  Browser chrome (URL bar, status, dialogs) still draws its own
    Latin-1/ASCII strings with the byte API.  There is no shaping, bidi or
    full-Unicode fallback (a page codepoint without a glyph falls back to
    the emoji face, then `?`).  `@font-face` takes TrueType-outline TTF/OTF,
    WOFF 1.0 and WOFF 2.0 (no CFF outlines, `data:` sources or `local()`
    lookups); variable fonts render their default instance; a
    missing bold/italic variant uses the nearest loaded face of the family
    (no synthetic bold/oblique); a family is resolved when its rule is
    parsed, so an `@font-face` in a later sheet than the rule that names it,
    or a family named only in a `style` attribute or a per-element
    `var()` re-expansion, is not loaded; a page's faces are fetched in
    parallel (up to four at once) but must all arrive before layout, and `FontFace`/`document.fonts.add()` faces are not rendered.
    Pages that need multi-row grid templates, other `color-mix()` forms or
    full transforms can still lay out imperfectly.  Remote `<img>` decodes in the
    fetch helper at its CSS/attribute box (the helper request carries
    `D <max_w> <max_h>` and publishes an RGB565+alpha bitmap), so the UI
    only reads it; local images and backgrounds use a per-image
    `img_estimate()`-sized arena in-process (`<img>` passes its box through
    `img_options.max_w/h`, backgrounds decode at their box), and the browser
    keeps a lazily built display-size bitmap (`br_image.disp`) for 1:1
    repaints (256 source images within a 4 M-pixel budget plus a 6 M-pixel
    display-cache budget, 1 MB files / 8 MP decodes).  The in-process
    paths still size the arena for the full image, so a very large local or
    background photo can fail the 24 MB cap before the reduced decode runs;
    the scaled bitmaps live until navigation.  Image repaints are coalesced
    (100 ms) and jobs decode in 40 ms batches; `/share/IMGSTAT` records
    net/io/dec/scale/paint/reflow.  Lazy
    image loading intersects each box with the viewport (160 px vertical
    margin) and every overflow-hidden/scroll ancestor, so an image inside
    an inner scroll container loads when the pane shows it; page and inner
    scroll movements and DOM mutations trigger a rescan.  Adding an image
    can reflow the content above it, and images below the viewport stay as
    `[image]` until scrolled into range.  The browser keeps up to four
    `curl __serve` workers, each with its own TCP/TLS keep-alive connection
    and private `/share/bf*N` files; images are prefetched in parallel and
    decoded as jobs complete.  Stylesheet and external-script bodies are
    downloaded in parallel but parsed/executed in document order, and one
    image starts before the script phase.  Idle helpers stay warm across
    navigations (a cross-origin job drops the old connection); losing focus
    or ten idle seconds stops them, so their sockets do not block raw
    commands.  The helper requests gzip; a page
    that is only small when compressed can exceed the 2 MB page/832 KB CSS
    caps.  Video/audio elements are placeholders (`play()` resolves without
    playing, `pause`/`load` do nothing, `paused` is true).  Bare `&` characters are
    consumed by the entity decoder instead of looping forever.  A page
    without any CSS gets the dark default canvas unless its computed text
    colour is dark or mid-grey (luminance below ~150 of 255), in which case
    the canvas is white; a page with CSS always starts from black on white.
    Unstyled form controls keep the dark ngui look on a light page.  `@layer` ranks nested layers flat by first
    appearance (a parent layer's own rules lose to its sublayers, the spec
    says the reverse).
    History API state is JSON-serialized (2 KB per entry) and the session
    history holds 16 entries; same-document traversal restores it through
    `popstate`, while a traversal to another document reloads that URL.
    Clipboard storage is a browser-process-local 64 KB buffer (not shared
    with other apps or windows), and `execCommand` selection covers
    `<input>`/`<textarea>` values (no contenteditable selection).
    Downloads are capped at the helper's 4 MB, run one at a time, cannot be
    cancelled or retried from the panel, use 8.3 names on both `/data` and
    `/share`, skip `data:`/`mailto:`/`javascript:` targets, and the panel
    shows only the newest twelve of 24 entries.  The history file is
    last-writer-wins between browser windows.
    Media playback is one stream at a time through the kernel PCM device, so
    a terminal `play` gets "busy" while the browser plays and the browser
    reports the same when `play` owns it.  A track is fetched whole before it
    starts (no progressive streaming or range requests), the cap is 12 MB,
    MP3 seeking lands on a frame boundary, and Ogg/Opus/AAC/FLAC have no
    decoder (`<video>` never plays its audio track either).  Autoplay is
    allowed without a user gesture.  On a very slow CPU a heavy page render
    can starve the pump and leave an audible gap.
    TLS is phase A (no certificate verification); `https` is shown as
    unverified.  The disk app
    is loaded from FAT at spawn time (in 16 KB chunks, so the desktop keeps
    running), so a cold floppy start still takes a few
    seconds; the layout state is deliberately static.

23. UEFI boot is x86-64 firmware only (no `BOOTIA32.EFI` yet) and the loader
    is unsigned, so Secure Boot must be off.  With Secure Boot on, Insyde
    firmware (the Framework and ThinkPad T14 among others) may not even list
    the stick in the boot menu, so that symptom alone does not mean the
    image is bad.  Disable it in the firmware setup (Framework `F2 >
    Security > Secure Boot`, ThinkPad `F1 > Security > Secure Boot`) before
    booting; there is no signed loader or shim yet.  The loader needs a GOP
    mode with BGRX or RGBX 32bpp and a framebuffer below 4 GB.  A mode that
    fits 1920x1080 is preferred (the shadow is 8.29 MB and a full-screen
    RGB565 canvas fits the 4 MB window slot); a high-DPI panel that only
    offers its native mode is used at that mode and the kernel paints the
    top-left 1920x1080 of it at the native stride, leaving the rest of the
    panel black.  No usable mode still boots headless (serial only); the
    loader's stage log at LBA 17472 and its three progress squares make
    that visible on a serial-less laptop.
    xHCI drives up to two controllers (the PCH and the Yoga's Alpine Ridge
    USB-C/Thunderbolt function); USB2 hubs behind either work through the
    route string, but USB3 hub downstream ports are not decoded.  EHCI
    only drives high-speed root ports (no transaction translator for
    low/full-speed devices behind a high-speed hub).
    OVMF delivers the ISA IRQs through the 8259 path; the kernel nevertheless
    masks the IOAPIC's normal redirection entries after ACPI init, so
    firmware-left vectors cannot collide with the PIC or LAPIC timer.
    UEFI runtime services are not used: `reboot` writes the ACPI 2.0
    `RESET_REG`/`RESET_VALUE` when `RESET_REG_SUP` is set, then falls back
    to the Intel PCH 0xCF9, the keyboard controller and a triple fault;
    `poweroff` uses ACPI S5 (the FADT PM1a/PM1b control blocks and the DSDT
    `\_S5` sleep type, enabling ACPI through the SMI command when `SCI_EN`
    is clear) on both BIOS and UEFI boots, with the Bochs/QEMU ports as an
    emulator fallback.  The image is 17 MB: the
    9 MB kernel + rootfs disk and the 8 MB ESP.  Maxwell GPUs such as the
    GTX 960 use the firmware VBE/GOP framebuffer only; there is no native
    NVIDIA driver, and `nv50_probe()` is gated to the ION/nv50 chipsets.

24. ThinkPad EC sensor and battery access (`tpec.c`) runs in legacy/SMM mode
    because there is no ACPI interpreter: an SMI that touches the EC between
    our port accesses can produce an occasional bad sample (the battery
    reader validates its values and the next 1 Hz poll corrects the bar), and
    the 0x81 page-selector write can race the firmware's own battery poll.
    EC hotkey events are drained/discarded instead of handled.  The PCH thermal sensor
    (`8086:3B32`, the `intel_ips` MMIO block) is not read because it needs
    the ME/BIOS to have enabled thermal reporting; the EC and DTS readings
    cover the package temperature.

25. Ring-3 libc heap limits: one process owns the single 128 MB `SYS_MEM_*`
    arena, there is no `free()`-to-page unmap (only `heap_reset()`), no
    threads/locking and no double-free recovery beyond the block magic; a
    pointer into the middle of a block or a stale pointer is silently
    ignored by `free()`.  The allocator is first-fit with immediate
    coalescing, so a pathological small/large lifetime mix can still
    fragment; the terminal, browser, viewer, websrv and curl use it for a
    handful of large buffers.  Commands allocate through `libc.a`; the raw
    `SYS_MEM_*` calls are backend-only.  Near-128 MB requests fail because the
    block headers are charged to the same cap.  The `libc.a` members are only
    pulled into commands that reference them; the legacy pack still needs
    every added byte checked against `CMDS_GZ_MAX`.

26. Fonts: `ufont` remains a fixed-point TrueType implementation with no
    shaping/bidi/kerning, CFF or variable-font support.  The browser's page
    text is UTF-8 (`ngui_text_*_face_utf8`), so icon fonts work; the
    terminal, editor, chat, browser chrome and other byte paths stay
    Latin-1.  WOFF2 support is the single-font path only (no collections,
    no CFF) and its hmtx transform path is untested against a real encoder
    (Google's `woff2_compress` stores hmtx untransformed); an unusual WOFF2
    that this port refuses falls back to the face's next `src` entry (the
    usual TTF).  The emoji face is a curated monochrome Noto Emoji
    subset and only covers single-codepoint glyphs that fit the 256-point /
    16-contour rasterizer: ZWJ sequences, flags, skin-tone sequences and
    color glyphs fall back to a tofu/`?`.  Small sizes (below ~12 px) are
    softer than the bitmap font.  The arena (512 KB, 3 MB in the browser) is
    shared by the built-in faces (including emoji), the page's `@font-face`
    files and glyph masks; a web font whose file does not fit is skipped and
    its text uses the built-in faces, and a very text-heavy page can exhaust
    it and fall back to re-rasterizing
    evicted glyphs.  The browser must detach/re-attach its font arena around
    `heap_reset()`; terminal cells and the old `edit` command stay on the
    8×16 bitmap font, while ngui text fields use the proportional face and
    `ngui_text_area` uses the mono face.

27. Ring-3 stdio/time/math limits: the fd layer supports 16 handles per
    process (`SYS_OPEN`/`READ`/`WRITE`/`SEEK`/`CLOSE`/`FSTAT`/`FTRUNCATE`/
    `PREAD`/`PWRITE`), `SYS_O_CREAT`/`EXCL`/`TRUNC`/`APPEND`, partial writes,
    and writes/truncates on FAT, ext4-lite and `/share` (`ramfs` is read-only).
    `FILE` is unbuffered (each `fwrite` is a syscall) and `stdin` is EOF;
    directory handles stay read-only metadata (file I/O on them is
    `SYS_EISDIR`), there is no `dup`/`fork` inheritance, no `fsync` (writes
    are synchronous), no POSIX unlink-while-open (unlink/rename invalidates
    open handles on that mount with `SYS_ESTALE`), and positions/sizes are
    32-bit (the signed `SYS_SEEK` offset limits seeks to 2 GiB).  File
    offsets are not 64-bit; larger files need a separate ABI change.  `time` keeps the UTC clock in 64-bit `time_t` (RTC range
    1970-2069) and applies the kernel's POSIX TZ zone in
    `localtime`/`mktime`; there is no IANA zoneinfo/tzdata database, only a
    fixed offset plus one recurring DST rule (no historical transitions, no
    leap seconds, no zones whose rules changed over time), and the browser's
    `Intl` formatter stays UTC.  `math` is an x87
    double-rounding implementation, not a full fdlibm; `long double`, `%a`
    and some exact edge cases are not supported.  Float printf supports
    `%f/%e/%g` with a 900-digit precision cap.  These are sufficient for
    QuickJS but are not a complete POSIX libc.

28. The Elan (Chromebook) and Synaptics 06CB:7F8F (Yoga 720-13IKB) touchpads
    are polled at 40 Hz because their report GPIO has no driver (GPNC bank
    index 18, level-low on setzer for the Elan; the Yoga's PCH GPIO and
    `i2c-hid` interrupt are not used either).  The pointer follows one
    contact; two-finger scrolling uses the centroid of the first two
    contacts.  There is no inertia, no horizontal scroll, no drag-lock or
    pressure/size handling, no distinct three-finger gesture (3+ fingers
    count as a two-finger right tap), and the 1/2 device-unit delta scale
    is fixed (no pointer-acceleration curve).  Tap gestures are
    software-synthesized (two-finger and bottom-right-corner right click,
    one-finger left click) and need the contact to last at least two 25 ms
    samples; the corner zone also remaps a physical clickpad press to the
    right button and the tap/scroll thresholds are in
    `touchpad_gesture.c`.  The Synaptics Y frame is inverted by default;
    `touchpad invert on|off` selects the direction.  The device stalls if
    the input register is read back-to-back, so a GPIO interrupt (or a larger
    minimum gap) is the prerequisite for a higher report rate.

29. Airmont/Braswell power management: the governor caps at the maximum
    non-turbo pstate (N3060: 20 = 1600 MHz) and never requests turbo pstate
    31 (2480 MHz), so `cpufreq max` means max non-turbo.  C6N is enabled but
    the kernel does not program package C-states/S0ix, does not read package
    RAPL energy, and does not write the package C-state/auto-demotion MSRs
    (coreboot/FSP configures them).  The Airmont probe deliberately avoids
    package/power-SKU MSRs because an unsupported `rdmsr` before the IDT
    triple-faults; the first read-only build hung at `power_init` that way.
    C3/C6 residency is not reported on Airmont, and the explicit `idle c6`
    override still uses the Nehalem `0x20` hint; use `idle auto` for the
    validated Airmont C6N (`0x58`) path.

30. Chrome EC limits: only the ACPI v2 memmap interface is used; the MEC
    host-command/EMI interface, EC SCI events, charger current/voltage,
    charging limit and EC firmware version are not implemented.  The
    battery/AC values are polled (WM at 1 Hz), so a plug event can take up
    to a second to appear.  Battery strings fall back to the 8-byte memmap
    and can be truncated; fan entries may read 0 on fanless models instead
    of 0xffff.  The lid/power-button switches are read by `sensors` but do
    not trigger a power-off or display blank; suspend/S0ix is not
    implemented.

31. eMMC/SDHCI: the Chromebook eMMC is driven polled at 1-bit/25 MHz, with
    no DMA, IRQ, CMD6 bus-width/high-speed/DDR switch or hotplug; only the
    eMMC function (8086:2294) is handled, not the SDIO/SD functions or the
    SD card reader.  The write path uses CMD24 PIO and the format command's
    cache flush uses CMD6 FLUSH_CACHE when EXT_CSD CACHE_SIZE is non-zero.
    The eMMC contains the stock ChromeOS image, so `format mmc0` is
    destructive; the board boots from USB.

32. Installer limits: `install` clones P1..P3 from the live image (~17 MB
    for `usb-efi.img`, ~8.5 MB for `usb.img`); the rest of the target becomes
    the `/data` partition and is not part of the clone.  The source must be
    visible as a `blkdev`: USB mass storage is BOT/SCSI on UHCI, EHCI and
    xHCI bulk, including direct USB3 root-port devices (no OHCI bulk path, no
    USB3 hubs, no UAS or 4Kn), so an unsupported stick or controller leaves
    no source.  A UHCI source runs at full speed, so a clone is slow.  The
    installer needs ~17 MB of free RAM for the source image
    (less for `usb.img`); a source-read failure leaves the target untouched,
    while a target-write failure can leave it incomplete (the MBR is written
    last).  IDE, SATA and eMMC sources work without USB, but a target smaller
    than the image (plus a 1 MiB data partition) is refused.
    `install self` requires the full pack's `/ramfs/install/kernel.bin` and a
    gzip boot image; it refuses a raw runtime pack (use `net-install`).  A
    blank/foreign target is accepted by both `install self` and `net-install`:
    they build the BIOS-only layout (MBR, P1 boot sector, kernel, P2 rootfs,
    new /data) from the pack's `install/mbr.bin` and `install/boot.bin`.  That
    is not a clone: there is no UEFI ESP (use the `<source>` form from a USB
    image for one), and the templates must be in the *running* pack, so an
    older pack without them cannot create a layout.  `net-install` needs a
    host that can reach the board, and `auto` only ever picks installed disks.

33. USB tethering is RNDIS only (`rndis.c`): Android phones and QEMU
    `usb-net` work, but CDC-ECM/CDC-NCM (many iPhones and some Android
    builds), IPv6, multiple phones and the RNDIS interrupt status endpoint
    are not implemented.  The notification endpoint is ignored because
    responses are polled on the control channel; a phone that insists on
    `RESPONSE_AVAILABLE` needs an interrupt-slot allocator.  A hotplugged
    phone becomes the active NIC but does not run DHCP automatically; use
    `netdev rndis` and then `dhcp`.  Bulk transfers exist on UHCI, EHCI and
    xHCI (an OHCI-only machine still cannot run it);
    each bulk-IN transfer is capped at 2 KB and messages are reassembled in
    a 4 KB stream (a partial message larger than that is dropped).
    `net_stop()` only clears software state: it cannot cancel an already
    armed bulk-IN transfer, so kexec relies on the next USB controller reset.
    QEMU's `usb-net` is full-speed, so `make run-rndis` exercises full-speed
    bulk on xHCI rather than the phone's high-speed path.

34. Chat client limits (`ucmd_chat.c`): REST polling instead of the
    WebSocket, so new messages appear within ~2 s, there are no typing
    indicators, and other clients see the NebOS user as offline (presence is
    WebSocket-driven).  Native login covers Cloudron username/password +
    TOTP; passkeys and external SSO need the pasted `connect.sid` cookie.
    The login depends on Cloudron's `cloudron-config` login API
    (`chat_login.c` isolates it).  TLS is not verified (the login screen
    says so), and the saved cookie in `/data/CHAT.CFG` (or
    `/share/chat.cfg` without a `/data` mount) is a bearer credential
    (persistent on `/data`, RAM-only on `/share`; concurrent chat windows
    share the file).  No threads, reactions, polls, search, edits or deletes
    beyond what a reload shows; image attachments and link-preview
    thumbnails render up to the 4 MB fetch / 4 MP decode caps, a card whose
    thumbnail format is unsupported (WebP/AVIF/SVG) keeps its title and
    description, file attachments are still text-only,
    messages over 4 KB are truncated, history holds 240 messages, times are
    UTC and text is Latin-1.  REST calls still block the UI for their
    duration; message images decode in the `curl __serve` helper (480x320
    bounds) and chat only copies the bitmap, while avatars decode on the
    chat thread at 32x32.

35. WiFi limits (`iwl_trans.c`, `iwl_mvm.c`, `iwl_dvm.c`, `wifi.c`): Intel
    7265 rev D/3165 (`iwlwifi-7265D-29`), 8265 (`iwlwifi-8265-36`: boots and scans
    on the Yoga, connect not yet hardware-validated) and 6200/6300 (`iwlwifi-6000-4`)
    only; a non-D 7265 is logged and will likely fail, and other 6000-family
    parts (6005/6030/6050/6150, which use different firmware files) are not
    probed.  The 6200/6300 DVM path was written against Linux iwldvm without
    hardware in the loop at first; on the X201 (a 6300, `8086:4238`) the
    firmware boots and the 2.4 GHz scan works, while the 5 GHz scan and
    connect are still being brought up.  It has no sensitivity, chain-noise
    or temperature calibration and a fixed 15 dBm TX power.  Open networks and WPA2-PSK with CCMP pairwise *and*
    group only: no WPA3/SAE, PMF/802.11w, 802.1X, TKIP, WEP or hidden-SSID
    connects.  Legacy rates only (12 Mb/s data, no LQ/rate scaling, no
    HT/VHT, no aggregation, non-QoS association), no power save, roaming,
    background scan or scan while associated, no regulatory database beyond
    the firmware's MCC `ZZ` default.  Polled RX (the WM idle loop and every
    stack call drain it).  The connect and firmware load hold the BKL for up
    to a few seconds.  Group rekeys need the background `wifi __keep` helper
    (it carries the PTK in its argument and memory); if it is killed the link
    drops at the next rekey.  The SNonce comes from the TLS DRBG (the VIA
    PadLock RNG on a Centaur CPU, else the weak software mix).
    RX CCMP is decrypted in software (`ccmp.c`) when the firmware reports
    `SEC_ENC_ERR`: on the tested 7265D-29 the firmware does not use keys that
    `ADD_STA_KEY` accepted, for either the PTK or the GTK, while TX (where the
    TK is embedded in `TX_CMD`) works.  The software path has no replay
    window yet and uses a byte-oriented AES-CCM per frame, so high RX
    throughput is CPU-bound.  The driver was written against the Linux iwlwifi
    sources without hardware in the loop; expect bring-up debugging on the
    Chromebook.  The kernel budget stays tight (see item 21 for the current
    `_end`); the settings syscalls are small, `wm.o` builds with `-Oz` and
    `sys_wm.o` with `-Os`.

36. Settings and control-center limits (`ucmd_settings.c`, `ucmd_netmenu.c`):
    the Settings window is the only editor; the top-bar popover holds a
    summary, brightness, six Settings tiles and a right-aligned Reboot /
    Shut down action row.  The WM opens or focuses one
    window titled `Settings`, and section requests are a small
    `/share/settings.req` file the app polls (250 ms) and consumes; spawning
    `settings` manually from a terminal can still create a second window, so
    two instances can race the same request file and the fixed
    `/share/netmenu.wifi` record.  Building the device list probes every
    driver, so opening the Network page on a machine with an unconfigured USB
    NIC can take a moment (USB control transfers) and may initialize a device
    that was not the boot-time winner.  The page shows at most four non-WiFi
    device rows plus a "+N more devices" line, and WiFi scanning is refused
    while associated (use Disconnect first).  Brightness and the P-state rows
    are hidden when the machine has no panel PWM / frequency control.  The
    Date & Time page edits local time, lists the named zones and has a
    fixed-offset field; a zone change goes through `SYS_TZ_SET` and is saved
    to `/data/TZ.CFG`.  Its Sync NTP can block the app for a
    5 s NTP timeout.  Closing Settings does not cancel an already started
    `wifi` helper.  The staged `/share/netmenu.wifi` record contains the WPA2
    passphrase until the `wifi` helper reads and unlinks it.  The `wifi`
    helper is asynchronous: closing the window does not cancel a connection
    attempt.  Saved credentials live in plaintext `/data/WIFI.CFG` (8.3),
    hold up to 16 networks, and are retried at boot; `wifi saved` lists them,
    `wifi forget [ssid]` removes one and the Settings Saved view has a Forget
    button per network.  A network saved with a wrong passphrase is tried
    again at every boot until it is forgotten (Saved view or
    `wifi forget <ssid>`) and joined again with the correct passphrase.
    The Appearance page's file picker stops at 96 entries per directory,
    starts at `/data` (else `/share`, else the VFS root), lists the mount
    table for `/`, and decodes a chosen image in the app (4 MB file, 24 MB
    decode arena); the window blocks while that decode runs.  The desktop
    colour is only visible while no wallpaper image is installed, and
    removing the image unlinks both `/data/WALLPAPR.BIN` and
    `/share/wallpaper`.  Window preferences are saved in
    `/data/SETTINGS.CFG` (8.3) when the data volume is mounted, otherwise
    only the RAM copy `/share/settings.cfg` survives until reboot; the WM
    retries the file for ten seconds after `boot_ready`, matching the
    wallpaper retry window.  The prefs structure is not versioned beyond
    `WM_PREFS_VERSION`, so an old `/data` file is ignored rather than
    migrated.

37. `/data` limits: the data partition is a plain FAT volume with VFAT long
    names (existing config files keep their 8.3 names); there is no fsck,
    resize or format-preserving migration.  It starts at the fixed LBA 34816 (after the
    8 MB ESP), so a BIOS-only install leaves an unpartitioned ~8.5 MB gap and
    the volume is not resized if the disk is later cloned to a larger one.
    The first install formats the rest of the disk and is destructive; old
    ChromeOS/other partitions are overwritten.  An existing `NEBOSDATA`
    volume is identified by its label and fixed start LBA, so changing the
    label makes the installer treat it as foreign and reformat it.  The
    partition is mounted read/write by every user, like the rest of this
    single-user OS.  `install self` writes the gzip image the system booted
    from; a runtime raw pack replacement (`cmds-dev`/`net-cmds`/`kernel-dev`)
    is not retained for self-update, and `net-install` must be used instead.
    The initial install of this layout must still come from USB so the ESP
    gets the disk-reading `BOOTX64.EFI`; later updates do not touch the ESP.
    A power loss during `install self`/`net-install` can leave P1/P2 in an
    intermediate state: P2 is written first, then the kernel, then the boot
    sector; there is no A/B slot or journal.  A later full `install` repairs
    it, and P4 is never touched by these updates.

38. RTL8821AU USB WiFi limits (`rtl8821au.c`): only the 8821AU/8811AU (1x1)
    rtw88 IDs; no 8812AU/8814AU/8821CU.  Bulk transfers need EHCI or xHCI
    (UHCI/OHCI companions have no bulk path).  No IQ calibration, LC
    calibration, thermal power tracking, DIG, BT coexistence or
    by-rate/regulatory TX power tables: every rate uses the eFuse base
    index of the channel group.  20 MHz legacy rates only (no HT/VHT,
    aggregation or rate adaptation, no firmware H2C commands at all), no
    power save, and the same open/WPA2-PSK-CCMP limits as item 35;
    CCMP runs in software in both directions.  The xHCI driver has one
    bulk-IN and one bulk-OUT ring, so the stick cannot stream at the same
    time as an ASIX dongle, an RNDIS phone or a mass-storage transfer on the
    same xHCI.  Bring-up (eFuse + tables + firmware) is a few thousand
    control transfers with the BKL held and interrupts off, so the UI pauses
    for a few seconds on the first `wifi` command.  A plugged-in stick
    always wins over the built-in Intel card; there is no command to pick
    the Intel card while it is attached.

39. Mouse cursor limits: one fixed 24 px theme (no HiDPI size selection or
    user theme switch), no CSS `url()` cursors (the fallback keyword after
    the last comma is used) and no `none`/hidden cursor (it maps to the
    arrow).  Floppy boots have only the built-in 16x16 arrow, because the
    lite pack has no room for the ~18 KB gzip bundle.  Cirrus is
    two-colour, and its position cannot go negative, so near the top/left
    edge the hotspot is off by up to the image's hotspot offset.  The
    Intel/Radeon image upload (16 KB, plus `wbinvd` on Intel) also runs
    for every spinner frame; both paths were written from the Linux
    drivers and only Cirrus and the software cursor are tested in QEMU.
    The cursor shape follows the WM poll, so it can lag the pointer by
    one WM loop.  The 4 KB save buffer and the cursor code are included in
    `_end` (see item 21).

40. Wallpaper limits: one screen-aspect image pre-scaled to at most
    1440x810 (cropped to cover, no crop/position choice), no slideshow.  The
    image viewer and the Settings Appearance page can set or remove it; the
    Settings picker lists at most 96 entries per directory and decodes a file
    up to 4 MB.  The WM reads the whole file when
    `SYS_WM_WALLPAPER` bumps the sequence, so installing/switching a
    wallpaper blocks the WM for the FAT read; the storage is
    `/data/WALLPAPR.BIN` on installed boards and the RAM-only
    `/share/wallpaper` otherwise.  The WM keeps a 2.4 MB static copy plus a
    256 KB RGB565->BGRA table (16/24 bpp convert per pixel), all inside the
    4 MB user image window, and has no image decoder of its own.  A desktop
    colour (`wm_prefs.bg_rgb`) is available only while no image is installed.

41. Init/service limits: the service table is static (`service_defs.c`), with
    no enable/disable persistence, dependencies, targets, one-shot services,
    timers or failed-service auto-restart (the WM is the only always-restart
    unit).  `stop` and `kill` both terminate the process: there are no
    signals or graceful shutdown hooks; `kill` is the forced variant and
    init drains/closes the log tty when it observes the exit.
    Logs and state are RAM-only `/share` files (32 KB per service), so they
    vanish across reboot/kexec.  An init crash intentionally resets the
    whole ring-3 tree (WM, terminals, apps and detached helpers); kernel
    threads survive.  Detached spawns outlive their launcher but not init.
    The control protocol is a trusted single-user tty channel with no
    authentication.  `TTY_MAX` is 16, so a browser with four helpers plus
    several services can exhaust tty slots.  `websrv` is a shared TCP
    listener (port 8080) and coexists with the browser/`curl`, telnetd and
    other servers; a packet-level command still takes the raw receiver and
    closes every listener until it exits.  `disks` format/install
    kernel commands are parented: closing the Disks window aborts them, and
    a mid-write install can leave P1/P2 intermediate (the MBR is written
    last).  There is no old `SYS_SPAWN` ABI compatibility: kernel, pack,
    `root.img`, UEFI payload and Linux harness must be rebuilt together, and
    `make kernel-dev` with an old rootfs is unsupported (the new kernel also
    needs `/ramfs/bin/init` for a WM).  `bootscan` is not a service; it is a
    kernel thread plus the log viewer.  The display server remains in the
    kernel (window/canvas bookkeeping, input routing and shadow); a full
    userland display service would need a generic framebuffer/shared-memory
    and input API and is not part of this change.

42. Dock limits: the 14 slots are a fixed pinned list, with no drag-reorder,
    auto-hide, badges or dynamic recent apps.  Running state and
    click-to-focus match the canvas title (`term`, `Files`, `Browser`, ...)
    rather than an executable id, so an app whose title changes would lose
    its dot; multiple windows of one app count as one entry.  The dock is an
    overlay and is always visible, so a window that reaches the screen
    bottom loses its bottom resize band and the pixels under the dock until
    it is moved up.  Click/scroll suppression uses
    `SYS_WM_MOUSE_CAPTURE`, which is entered on the frame after the pointer
    arrives; a move-and-press inside the same 10 ms WM tick can still reach
    the window below.  The WM keeps the whole `NBAPP1` bundle (470 KB) plus
    the 2.4 MB wallpaper and 256 KB RGB565 table in its BSS, inside the 4 MB
    user image window.

43. Lenovo Yoga 720-13IKB (Kaby Lake i7-7500U, Sunrise Point-LP, UEFI):
    the UEFI image boots from USB to the WM and terminal.  The internal
    Synaptics 06CB:7F8F touchpad is supported on LPSS I2C0 (see the I2C
    touchpad bullet) and the external USB mouse/keyboard work.  Kaby Lake
    thermal (`0x8E` DTS), the PCH `BLC_PWM_CTL` backlight and HWP P-states
    (`intel_pstate` active, 400-3500 MHz) are supported.  The battery/AC uses
    the IdeaPad ACPI EC backend (`ideapad.c`, the DSDT `ECMM` window at
    `0xFF000800`; Linux `BAT1` reports 29.78/29.9 Wh, 8.657 V, 3.2 W, model
    PABAS0241231/SIMPLO, `ACAD` online).  The internal Samsung NVMe SSD (`144d:a808`) is
    not a block device (no NVMe driver) and the internal Intel 8265 WiFi
    (`8086:24fd`) uses the new 8000 backend (`iwlwifi-8265-36.ucode`;
    hardware validation pending).  The firmware's
    LPSS UART (`8086:9d27`, ACPI `UA00`) is a 16550 at its MMIO BAR (Linux
    `ttyS4`), not the legacy COM1; the legacy port floats at `0xFF`, which
    `serial_init()` now detects before the PIT starts polling it.

44. Textedit/ngui text-area/file-dialog limits: no undo/redo, clipboard,
    find/replace, line numbers, syntax highlighting or word-count; selection
    is mouse drag, double-click or Ctrl+A because the kernel key path exposes
    no Shift+arrow chord.  `ngui_file_dialog` lists at most 128 entries (then
    reports truncation), has no new-folder/rename/delete, no file-type
    filter, no toolbar path completion and no overwrite confirmation; the
    file-name field accepts a path.  Files are capped at 256 KB, text is
    Latin-1 and saves always write LF line endings.  The title-bar X kills
    the process without the discard prompt, and paths are limited to 255
    characters (`VFS_PATH_MAX` 256); longer input gets a "Path is too long"
    error.  The text area caches its visual-line segment table (keyed by the
    text pointer/length, width and font size plus a 32-bit content hash), so a
    frame walks only the visible rows; a changed document, a resize or a
    different font size rebuilds it, and a layout above 32768 visual rows
    (or a failed heap allocation) falls back to the old full-buffer scan.
    Hashing a 256 KB document once per draw is cheap compared with the old
    per-character divisions but is still linear, and there is no per-line
    dirty tracking yet.

45. Dialog-window limits: one top-level window plus at most three dialogs
    per process (`WM_PROC_WINDOWS`, one 4 MB back-buffer slot each) and 12
    windows on screen in total (`WM_MAX_WINDOWS`); a dialog closed while the
    WM is mid-frame keeps its slot until the next safe point.  A dialog is
    placed once, centred on its parent: it does not move with the parent,
    cannot be resized by the user (the app may `SYS_WIN_RESIZE_SELF`), and
    its title is fixed at creation.  Modal blocks only the parent chain:
    other windows of the same app (another dialog of a different parent)
    stay usable, and closing a blocked parent through the WM still kills the
    whole app.  Stacking/modal chains are followed four levels deep.  A
    dialog's `struct ngui` borrows the parent's font faces, so an app that
    calls `ngui_font_detach()` (the browser) must close its dialogs first.

46. ext2/3/4 limits: reading covers 1K/2K/4K blocks, 32/64-byte group
    descriptors, block maps, extents, plain/htree directories, sparse files
    and symlinks; `metadata_csum` is not verified and a dirty journal is not
    replayed (read-only).  Writing is only for a clean, journal-free,
    metadata-csum-free ext4-lite volume (the in-tree formatter, or
    `mke2fs -O ^has_journal,^metadata_csum,^dir_index`); `gdt_csum` group
    checksums are supported and maintained, and an `INODE_UNINIT` group is
    initialised on its first allocation.  A formatter-created
    `BLOCK_UNINIT` group has its bitmap rebuilt on first allocation; a Linux
    flex_bg `BLOCK_UNINIT` group is skipped by the block allocator until
    Linux has initialised its bitmap.  The in-tree formatter writes no
    sparse backup superblock/GDT copies (primary only), so a damaged primary
    superblock cannot be recovered from a backup.  Creating or renaming an
    entry in a hash-indexed directory returns `ENOSPC` (no dx hash/insert);
    unlinking and overwriting there work.  No JBD2 replay or journaled writes,
    no LUKS/LVM/RAID/meta_bg/MMP/encryption/casefold/inline data/64K blocks,
    and the 32-bit block layer caps volumes at 2 TiB.  GPT is parsed for
    mounting only (up to 16 entries); NebOS install/boot stay MBR.  A crash
    during a write needs `e2fsck` on Linux.  The driver's state pool and
    three 1K/4K block buffers are page-allocated; with the audio core `_end`
    is 0x99c60 with the
    `0x9C000` wall (see item 21).  The Disks app's GPT view is still the
    protective MBR entry (mounted ext/FAT volumes do appear in the mount
    list).

47. CD-ROM limits: `nebos.iso` is `floppy.img` in an El Torito 1.44 MB
    floppy-emulation entry, so the CD is a floppy boot in every respect - the
    lite pack only (no `bin/browser.app`, WiFi firmware, cursor bundle or
    `install/kernel.bin`), the browser from `root.img`, and a 1.29 MB payload
    with ~180 KB of headroom inside the emulated image.  The firmware must
    implement El Torito emulation (media type 2); a board that only supports
    no-emulation CD boot ignores the entry and falls through to the next
    device.  An ATAPI drive that cannot read CD-R fails before any NebOS code
    runs.  There is no ATAPI PACKET driver and no ISO9660 driver, so the rest
    of the disc is unreadable and a CD never appears in `storage`/`disks`
    (`ata.c` recognises the device and stops).  `make iso` needs
    `genisoimage`/`mkisofs` and silently builds nothing when neither is
    installed; the ISO is not part of any boot-path or ABI guarantee.

48. Sony VAIO PCG-7H1M (Centrino Duo T2300, i945PM, UEFI-less BIOS): the
    wired NIC works.  `0A:08.0` is the Intel 82562GT "PRO/100 VE"
    (`8086:1092`, BAR0 at 4 KB, I/O BAR1 unused) behind the i82801 PCI
    bridge, driven by `e100.c`; the bridge needs the firmware's memory/bus
    master decode, which the BIOS leaves enabled.  Validated in QEMU with
    `i82559c`/`i82562`: probe, EEPROM MAC, PHY autonegotiation, boot DHCP,
    `ping`, a 256 KB TCP download and `netreset`.  The card is 10/100 only
    and has no `set_speed` hook, so `net100` reports speed control
    unsupported.  The Intel PRO/Wireless 3945ABG at `06:00.0`
    (`8086:4222`) is **not supported**: it is the pre-iwlwifi iwl3945
    design (its own transport, TX/RX descriptor arrays and command set, and
    `iwlwifi-3945-2.ucode`), so none of `iwl_trans.c`/`iwl_mvm.c`/
    `iwl_dvm.c` applies; WiFi on this laptop needs a new driver family
    (+firmware in the pack).  The GeForce Go (`10DE:01D8`, G72M) uses the
    VBE LFB only (`nv50.c` probes the ION's display engine, not this one),
    but its own display PWM drives the panel backlight: `blc_nv_probe()` in
    `backlight.c` writes PMC `0x15F0` (level in bits 20:16 against the
    firmware's scale `0x15` in bits 4:0), so the Settings slider,
    `backlight [0-100|up|down]` and the WM OSD change the panel; the SNC
    `SBRT` path answers and even computes a duty word but the SMM never
    programs anything.  Fn+F5/F6 never reach the OS: the EC raises no
    `SCI_EVT` (GPE 23 stays asserted and every query returns 0x00), so they
    do not appear in `keytest` and `hotkey.c` has nothing to dispatch.  The
    firmware `_INI` SMI handshake (SMIF 0x3D on port 0x808) is deliberately
    skipped: it starts an SMI service that nearly wedges the machine (see
    the ACPI bullet).  Its touchpad is a relative PS/2 device (the Synaptics
    identify knock returns `00 00 <rate>`, not the `0x47` id; it answers
    like an ALPS GlidePoint), so two-finger gestures cannot be detected;
    Settings > Mouse & Touchpad gives it pointer speed and acceleration.
    The
    32-bit T2300 and the i945PM chipset need no new CPU/ACPI work; the boot
    console is the only log (no legacy COM1), so `bootlog save` and the
    `bootscan` Serial tab are the bring-up trail.  USB boot: the firmware
    lists the stick but only hands it over in one emulation mode, so the MBR's
    first line classifies the problem — `MBR hdd` means the normal path ran
    (a following `CHS ` means EDD was refused and the CHS fallback read it),
    `MBR fdd` means floppy/ZIP emulation, where the partition table is
    unreachable and `floppy.img` must be flashed.  In BIOS setup enable the
    external/USB drive boot entry and pick the stick in the *hard disk* boot
    list, not only in the device list.
    The internal disk (the original 100 GB Fujitsu MHV2100BH, `ide0`) works
    with the `ata_init_ports()` controller selection above: the firmware
    leaves the ICH7-M SATA controller in IDE mode (`00:1F.2` `27C4`, prog-if
    `0x8F`, channels at `0x18C8`/`0x18C0`), while the PATA function at
    `00:1F.1` (`27DF`, prog-if `0x8A`, BARs zero, no disk) comes first in PCI
    order.  `seriallog show` / the `bootscan` Scan tab carry the two
    `ata: ide N pci ...` lines and `ata: using controller 1`; `storage` then
    lists `ide0: FUJITSU MHV2100BH 93.1 GB`.  NebOS is now installed on it
    (`install` from the running image) and boots to the desktop from the
    internal disk: the BIOS boots it as an MBR disk (`mbr.S` -> the P1 boot
    sector -> kernel), with `/data` on P4.  The install takes the whole disk
    (NebOS is MBR-only), so whatever the original partitions held is
    replaced.  Nothing is formatted automatically, and on a serial-less
    machine the disk work (and the install) can be driven from the remote
    shell on `telnetd` (port 23).

49. Sony VAIO PCG-7D1M (the `PCG-7D1M` chassis of the VGN-FS315 series,
    Pentium M "Dothan" 1.73 GHz, family 6 model 0xD, i915PM/ICH6M, UEFI-less
    BIOS): boots to the desktop from USB, from a `nebos.iso` El Torito 1.44 MB
    floppy-emulation CD and from an internal disk installed from the running
    image.
    The host bridge and PCIe root port are `8086:2590`/`2591`, the LPC
    bridge is `8086:2641`, and the ICH6M provides four UHCI (`2658`..`265B`)
    and one EHCI (`265C`) controller, so PS/2 and USB input and USB storage
    work.  The wired NIC at `06:08.0` is the 82562 PRO/100 VE (LOM),
    `8086:1068` (the PCG-7H1M's sibling is `1092`), driven by the same
    `e100.c`; the GPU is the GeForce Go 6400 at `01:00.0` (`10DE:0168`,
    NV44M) and uses the VBE LFB only.  Two conveniences are absent because
    the kernel has no ACPI interpreter or driver for the path: the
    PRO/Wireless 2200BG at `06:04.0` (`8086:4220`) is the pre-iwlwifi
    `ipw2200` design, so it needs its own driver family plus
    `ipw2200` firmware and `wifi` finds no card.  The panel backlight does
    work through the DSDT's SNC mailbox (`snc.c`, see the backlight bullet):
    `backlight`, the Settings/quick-settings slider and the WM OSD all drive
    it, but the Fn+F5/F6 hotkeys are not mapped because both keys report the
    same scancode on this machine.  The battery and the
    temperature do work: the DSDT's `BAT0` and `THRM` thermal zone read the
    standard ACPI EC (ports 0x62/0x66) and `sony.c` decodes that map
    directly (see the board-sensors bullet), so `powerinfo` reports the
    pack (`Sony Corp.`, design 4400 mAh, ~70 % while charging, AC online)
    and the top bar shows the AC/battery icon and the thermal-zone
    temperature (`TS1R`, e.g. 52 °C idle) even though the Pentium M
    predates the Intel DTS (`IA32_THERM_STATUS`).  The CardBus bridge, FireWire
    and MS/SD reader (`104C:AC8E`/`802E`/`AC8F`) have no drivers, none of
    which is needed to boot.  EIST is present (`cpuid` ext `EST`; the
    `cpuinfo` TSC sample reads ~1587 MHz against the 1.73 GHz nameplate) and
    `power.c`'s Dothan path drives it: ratios 6..13 at a 133 MHz FSB, the
    boot VID kept for every target, and the race-to-idle governor dropping
    to 798 MHz when the CPU is idle, with `power`/`cpufreq` and the Settings
    Power page reporting it.  The legacy ACPI `P_LVL2`/`P_LVL3` path is
    wired as `idle c2`/`idle c3` and `idle auto` uses C3 (C3 falls back to
    C2 when `BM_STS` is set), all validated on this board.  Per-ratio voltage
    scaling is not implemented (it would need the DSDT `_PSS`), so a lower
    ratio runs at the boot voltage.  A kexec puts the ratio back to the
    maximum before jumping, because the reloaded kernel takes the top ratio
    from `IA32_PERF_STATUS` (a reload from the throttled idle state would
    otherwise give up with "at its minimum ratio").
    `poweroff` and the fixed power button now really cut the power: the S5
    write disarms `PM1_EN` and the GPE0 enables first, because the EC's SCI
    GPE (enabled for hotkeys) is asserted often enough that the machine woke
    straight back up, which looked like a reboot.  The DSDT's `_PTS` hands
    the sleep to the Sony SMM (`SMIF` = 0x50 in the `MNVS` block, then the
    `TRP0` trap at port 0x808); that service is **not** used: the `_INI`
    handshake (SMIF 0x3D) storms SMIs on this board as well, and the 0x50
    command is never acknowledged (SMIF stays 0x50), so clearing the wake
    sources is what makes S5 stick.

50. Intel 430HX Pentium 1 (Siemens/Intel Triton II board, the i586
    baseline): GenuineIntel family 5 model 2 stepping 12, ~188 MHz, CPUID
    leaf 1 only.  `lspci`: `00:00.0 8086:1250` (430HX 82439HX), `00:03.0
    110A:0005` (Siemens AG, class FF00, unclaimed), `00:07.1 8086:7010`
    (PIIX3 IDE), `00:07.2 8086:7020` (PIIX3 UHCI), `00:08.0 1013:00B8`
    (Cirrus GD5446, a second adapter), `00:12.0 1002:5960` + `00:12.1
    1002:5940` (Radeon 9200/RV280), `00:13.0 10EC:8029` (RTL8029AS).  No
    ACPI/MADT (UP, 8259/PIT), no APIC, no MTRR, no MMX/SSE/SSE2, no EIST and
    no DTS: `power`/`cpufreq` report no supported PM, `cpuinfo` has no
    temperature and `idle auto` uses HLT.  The Radeon 9200 drives the
    1280x1024x16 desktop and the hardware cursor; its LFB at `0xF0000000` is
    uncached because there are no MTRRs (`paging: LFB uncached`).  The
    Radeon 2D engine is selected (`blit backend radeon`) and the desktop
    runs in direct VRAM mode: fills/copies and window-canvas composition go
    through the engine, window fronts live in VRAM with 64-byte-padded row
    pitch, and the WM stage uncached CPU blends/icons through its
    row buffer (`usurf.slow_vram`).  The software fallback (`display blit
    sw`) still uses the RAM shadow flush at ~34 MB/s (~76 ms full frame).
    The Cirrus GD5446 is not the boot VGA.  The RTL8029AS is driven by `ne2000.c`.  The PIIX3
    UHCI runs USB HID and, since the bulk queues exist, a full-speed USB
    stick or USB NIC (`usb0`, ~a megabyte per second); the bus is USB 1.1,
    so a 2.0/3.x stick enumerates at 12 Mb/s.  The PIIX3's element-pointer
    bug is why `qh_advance()` exists: without it the probe (single-TD
    commands) succeeded while the first multi-packet READ(10) stalled the
    queue.  PS/2 is
    the only input; a warm reload could leave IRQ12 undelivered, which is why
    the kworker now polls AUX bytes even in IRQ12 mode (see the mouse bullet).

51. telnetd limits (`user/apps/telnetd/`): no authentication and cleartext
    on port 23, autostart on, with local-equivalent privileges (it may run
    `format`, `install`, `reboot`, `poke`); `service stop telnetd` is the
    off switch.  There is no pty (NebOS ttys are output-only), so a session
    is a line-oriented command shell: no stdin, termios, window size, job
    control or exit status, Ctrl-C only kills the running command's subtree,
    and full-screen/GUI commands plus the packet-level net commands are
    refused.  The editor is the shared shell core (`user/lib/shell/ushell.c`,
    the same one the terminal uses), so Tab completion, Up/Down history,
    Left/Right/Home/End/Delete and ^U work remotely, the PATH defaults to
    `/ramfs/bin:/share/bin`, and `ps`/`kill` are builtins like in `term`.
    Only eight keys typed while a command runs are queued for the next
    prompt; the rest are dropped (scroll keys do not exist here).
    `format`/`install` need `-y` (their prompt reads the local keyboard).
    One session at a time: a second client waits in the backlog
    with a closed window, and each running command holds one tty.  A session
    left idle for 15 minutes is closed; a client that vanishes without a FIN
    (or a stalled link that never delivers one) therefore holds the only
    session until that timeout.  A packet-level command (`ping`, `host`,
    `netrecv`, `dhcp`, `netreset`) takes the raw receiver and therefore
    closes the shell; telnetd re-listens only after that raw owner exits.
    `websrv` is no longer such a command (it is an autostarted shared
    listener), but telnetd still refuses to start a second one because the
    port is already bound.  DHCP refuses while a session is active
    (`sys_dhcp_run`), so `wifi connect` (which runs DHCP after the WPA2
    handshake) does not complete from a telnetd session.  Every tty byte is
    also mirrored to the netlog/netmon UDP stream, so a `cat` of a large file
    doubles the traffic on the management link.  The edited line is echoed in
    every mode, so an `nc`/`raw` client that never negotiates still sees what
    it types (the server rewrites the whole line; a client that keeps local
    echo is overdrawn by the redraw), and the caret is placed with cursor
    addressing using `IAC SB NAWS` when the client sends its width (80
    columns otherwise).  The protocol is raw lines
    with minimal telnet IAC handling: `IAC WILL ECHO` is offered at connect
    and accepted input is echoed by telnetd, so a stock `telnet` stays in
    line mode with its own tty echo *off* (its tty echo printed a literal
    `^M` for the CR of an empty line); a `DO ECHO` enables server echo,
    `DONT/WONT ECHO` keeps client echo, and `telnetd 23 raw` skips the offer
    so `nc`/scripts see no protocol bytes.  Incoming option sequences are
    consumed and answered (DO for a client WILL, WONT for other DOs), so IAC
    DO SUPPRESS-GO-AHEAD's 0x03 never reaches the line editor as Ctrl-C.
    There is no NAWS/window size or LINEMODE; CRLF input is accepted.  QEMU's
    user-mode network (slirp) is a poor test harness for this: it reuses the
    host source port as the guest source port and stalls/accepts hostfwd
    connections under churn, so rapid reconnects during a build or on a
    loaded host show spurious timeouts; a real LAN client does not.

52. Automatic link policy limits (`netmgr.c`): the policy is edge-driven.  A
    manual NIC choice or a manual WiFi join pauses it until the next Ethernet
    link change (or `netmgr auto on`/reboot), so a hand-picked WiFi network
    stays even while the cable is plugged; `netmgr auto off` is hands-off
    entirely, and a manual `wifi disconnect` only stops automatic WiFi joins
    (Ethernet stays preferred).  Cable
    detection is a driver `link_up()` read once a second, debounced two polls
    per edge: e1000e/r8168/e100 follow STATUS/PHY, but ASIX keeps its
    probe-time link (unplugging its cable is only noticed by
    `netinfo`/`netreset`), and ne2000 and RNDIS have no link hook and count as
    always up, so those never fail over.  Switching uses `netdev_select()`,
    which refuses while a TCP client or a raw NIC owner exists, so it is
    retried each second (the browser's idle helpers close their keep-alive
    sockets after ~10 s and the switch happens then); `sys_dhcp_run()` also
    refuses while a telnetd session is live, in which case the link keeps the
    static/default address until the next edge.  A wired link always wins
    even when DHCP gets no lease (the static `192.168.178.240`, or the ASIX
    dongle's `192.168.50.2`, stays); `netip`'s address is likewise replaced by
    DHCP on the next link edge.  There is still one active netdev and one IP
    configuration, so switching breaks in-flight TCP connections (the select
    refusal is what protects them) and there is no multi-NIC routing or route
    metric.  The WiFi fallback only runs when `/data/WIFI.CFG` exists, retries
    at 15/30/60 s and then every 120 s while nothing is connected, and each
    attempt loads and scans the card; `netmgr auto off` or a manual selection
    stops that.  The `netmgr: ethernet link ...`/`dhcp ...` lines go to COM1
    (netmon and the bootscan *Serial* tab), not to a window.
    `make test-net-link` boots QEMU with an e1000 and toggles `set_link`; QEMU's
    i8255x PHY does not follow `set_link`, so the e100 `link_up()` path is
    hardware-only.

53. VIA EPIA (VT8237 southbridge, the boot log with a C3 Nehemiah at
    `family 6 model 9`, 448 MB and a 1600x1200x16 VBE mode): boots to the WM
    from USB on the lite/full pack.  The wired NIC is the integrated VIA Rhine
    MAC with a VT6103 PHY, driven by `via_rhine.c` (VT6102/VT6105 class,
    `1106:3065`/`3106`/`3053`; MDIO link polling is part of `link_up()`).
    Storage: the VT8237's PATA function (`00:0F.1`, `1106:0571`, prog-if 0x8A)
    returns a constant IDENTIFY stream on its empty channels (empty model, no
    LBA bit, bogus capacity); the model-prefix/LBA/capacity checks reject it
    and the idle `0x20` status is treated as floating, so the four phantom
    `ide0..3` disks and their ~90 s of mount timeouts are gone.  The
    integrated SATA controller (`00:0F.0`, `1106:3149`, class `01:04`, the
    VT6420 in the BIOS' RAID mode) is driven through its standard BAR0..3 SFF
    task files in PIO after enabling the channels/native mode and the WD FIFO
    watermark (Linux `sata_via`'s setup), so a single SATA disk is usable;
    there is no RAID metadata parser and no VT6421 third port.  EHCI works:
    the VT8237 reports CAPLENGTH 0x10 (0x20 is common, not required), and the
    USB stick now enumerates as a high-speed device on the 8-port EHCI instead
    of full-speed on UHCI.  All four UHCI companions are driven too
    (page-allocated frame lists), so low/full-speed devices on any of the
    eight ports enumerate.  The VT1211 Super I/O is recognised: its internal
    diode (temp2, ~50 °C) feeds the top bar, the remote diode (temp1, ~111 °C,
    probably unconnected) and both fan tachs (0) stay visible in `sensors`.
    PadLock RNG is present and enabled (`padlock: RNG enabled`), and
    `tls_rng.c` uses `xstore` when available.  The C3 has no supported
    P-state driver (VIA LongHaul is not implemented) and no usable DTS, so
    `power`/`cpufreq` stay on their generic "not supported" paths.  The BIOS'
    1600x1200 mode is inside the 1920x1080 WM cap and the 8 MB shadow reserve.
    The USB header's Alcor AU6362 multicard reader (`058F:6362`) enumerates as
    four BOT LUNs (0 SD, 1 CF, 2 SM, 3 MS); the 2005 chip predates SDHC, and a
    3.6 GB SDHC card stalls its READ CAPACITY, so the scan stops at the SD LUN
    and the card is not mounted — use an SD 1.x card (2 GB or less).
    `lspci`/`storage` and the new `via_rhine:`/`ata: ... sata`/`blk: ideN:
    <model>` serial lines are the bring-up trail on a serial-only board.
    Audio works: the VT8237's AC'97 (`00:11.5`, `1106:3059` rev `0x60`, BAR0
    I/O `0xE000`) is driven by `ac97_via.c` with its VT1616/VT1617 codec
    (vendor `0x5649:0x4170`, VRA), so `sound tone`, `play` and the PCM
    device work; the EPIA plays a WAV and an MP3 in real time, and minimp3
    decodes at ~18x real time on the C3.  The register-level trap found on
    this board: the DXS 20-bit rate field cannot hold 48 kHz (`0x100000`) --
    that value collides with the stereo bit, so 48 kHz is `0xfffff` and
    anything else is the Linux `via82xx` formula.

54. Audio limits (`ac97_via.c`, `ac97_ich.c`, `sb16.c`, `pcm.c`, `play`):
    AC'97 (VIA VT8233/8235/8237 and the Intel 82801 family) and ISA Sound
    Blaster 16 (including the PnP-only CT4170 Vibra 16XV, whose 16-bit
    samples travel over a low 8-bit DMA channel because the board has no
    high DMA channel; a normal SB16 high channel 5-7 also works).
    Intel HD Audio (the Yoga 720, AT3IONT-I and 970A-DS3P onboard codecs),
    USB audio and the pre-iwlwifi laptops have no driver, so those machines
    are silent apart from the PC-speaker tone.  The Sound Blaster path is
    playback only: no recording, OPL/FM synthesis or MPU-401; its CT4170
    gameport is read by `gameport.c` for the analog SideWinder Standard
    (`joystick` diagnostics only, no input-event API yet), and
    it leaves its IRQ masked and polls the 8237/auto-init buffer every 2 ms
    (so a kworker stall longer than the 32 KiB bounce window can gap).  One stream at a time, 16-bit signed
    little-endian stereo, no capture/recording, no mixer beyond Master and
    PCM Out, no hardware volume persistence across reboot and no mixing of two
    processes (a second opener gets `SYS_AUDIO_EBUSY` while the first is
    alive).  The player is full-pack only: the floppy lite pack is at its
    1.44 MB wall, so a floppy/CD boot has `sound tone` but no `play`.
    `play` and `player` read the file whole through `u_read_file` in 16 KB
    chunks (so a slow disk does not freeze the system) into one heap buffer
    and decode from RAM, so playback is gapless.  The 64 MB cap is only a
    heap sanity check ("too large (N MB, limit 64 MB)" instead of "cannot
    open").  The open pass walks the MP3 frame headers to build the exact
    seek index.  They decode WAV PCM 8/16-bit and MP3
    (minimp3, no MPEG-1 Layer I/II-specific paths, no ID3 tags, no gapless
    replay), resample linearly only when the codec is fixed-rate, and `play`
    does not seek or pause while `player` does (pause re-seeks on resume).  Mount names in paths are case-sensitive (`/data`, not
    `/DATA`); FAT short and long names are shown by `ls`.  A ring underrun flushes
    the stream and restarts from offset 0 (a short audible gap); QEMU's
    `-audiodev wav` backend consumes in bursts but paces to real time.  The
    `underruns` counter counts a starved stop, and `pcm_stop`/`close` clears
    it so a clean end reads zero.  The browser's `<audio>` engine and the
    `player` window are more ring-3 consumers of the same one stream; on the
    Linux harness `SYS_AUDIO_*` is an SDL3 stream (`linux/audio.c`), which
    reports queued/played bytes like the kernel ring so the same pacing and
    position accounting runs there.  The codec reset in `ac97_codec_init`
    writes register 0 and busy-waits 20 ms with port-0x80 delays, so audio
    probe adds ~20 ms to the boot.  `third_party/minimp3` is CC0-1.0; keep it
    out of the GPL-incompatible alternatives (Helix/RPSL).

55. Scanner and generic USB client limits (`kernel/sys_usb.c`, `usb.c`,
    `user/lib/scan/`, `user/apps/scan/`, `user/apps/scanner/`): SYS_USB
    exposes only control and bulk transfers (2048 bytes per call, one
    page-allocated bounce buffer), no interrupt or isochronous endpoints;
    interfaces owned by kernel drivers (HID, USB mass storage and the whole
    device for ASIX/RNDIS/RTL8821AU) are refused.  A bulk IN blocks in the
    syscall (polls HCD with 1 ms sleeps) until data or timeout, holding the
    controller claim for that transfer; HID polling is allowed through it,
    other bulk devices wait/fail during the transfer.  A timed-out transfer
    resets the endpoint.  The interface table has 32 entries and is rebuilt
    by a full scan; hotplug adds records but a disconnected device's record
    remains until the next full scan (opening it then fails at the first
    transfer).  The scanner stack supports flatbed HP LEDM interfaces
    (`ff/cc/00`; the 03f0:a711/ENVY 110 series was hardware-validated on the
    VIA board with a 200 dpi 1700x2338 JPEG scan), JPEG output only
    (the device returns JPEG), one scan at a time, no ADF, no interrupt
    status endpoint, no network eSCL and no other vendor backend yet.
    `scan`/`scanner` are only in the full pack; a killed scan can leave a
    `.part` file and relies on the reaper releasing the session (no cancel
    HTTP request from the reaper).  Both frontends buffer the complete scan in
    RAM (64 MB cap) and write the final file in 8 KB pieces with a yield
    between them; writing 2 KB chunks directly to FAT previously rewrote the
    directory entry/FAT metadata and stalled the system and audio.  A scan
    that exceeds 64 MB fails instead of streaming.  `scan_test` covers the
    HTTP/chunk/XML parsers on the host, not the LEDM state machine or real
    USB hardware.
