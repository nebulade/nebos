# NebOS

A from-scratch, freestanding 32-bit x86 hobby operating system written in C and
x86 assembly.  It targets i586 (first-gen Pentium) and runs under QEMU or on
real hardware, with its own kernel, window manager, ring-3 userland, TCP/IP
stack, TLS, browser, image and font libraries.

The architecture is documented in `AGENTS.md` and on the static documentation
site in `docs/` (open `docs/index.html` directly, or serve it with
`python3 -m http.server -d docs`).

## Build & run

```sh
make all        # floppy.img usb.img final.bin nebos.iso root.img
make run        # boot floppy.img + root.img in QEMU
make run-usb    # boot usb.img as an IDE disk
```

See `AGENTS.md` for the full target list, toolchain requirements (`gcc` 32-bit
multilib, `mtools`, `qemu`) and the network/serial hot-reload workflows.

## Licence

NebOS is free software: you can redistribute it and/or modify it under the
terms of the **GNU General Public License, version 3 or (at your option) any
later version**.  See [`LICENSE`](LICENSE) for the full text.

    NebOS
    Copyright (C) 2026 Johannes Zellner

    This program is distributed in the hope that it will be useful,
    but WITHOUT ANY WARRANTY; without even the implied warranty of
    MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
    GNU General Public License for more details.

### Third-party components

Bundled third-party code and artwork keep their own upstream licences; the
licence text and provenance are next to each copy:

| Path | Component | Licence |
|------|-----------|---------|
| `third_party/quickjs/` | QuickJS JavaScript engine | MIT |
| `third_party/minimp3/` | minimp3 MP3 decoder | CC0-1.0 |
| `third_party/brotli/` | Brotli decompressor (WOFF2 web fonts) | MIT |
| `third_party/rtw88/` | Realtek rtw88 register tables | BSD-3-Clause (dual GPL-2.0 OR BSD-3-Clause) |
| `assets/icons/apps/` | GNOME application icons | per file (see `COPYING.*`, `README`) |
| `assets/icons/adwaita/` | GNOME Adwaita symbolic icons | LGPL-3.0 or CC-BY-SA-3.0 |
| `assets/cursors/adwaita/` | GNOME Adwaita cursors | LGPL-3.0 or CC-BY-SA-3.0 |
| `fonts/` | Arimo / Liberation Mono / Noto Emoji subsets | Apache-2.0 (Arimo), SIL OFL-1.1 (see `fonts/README`) |
| `sounds/` | Desktop startup chime (converted) | SFXMint UI sound, terms to be recorded (see `sounds/README`) |
