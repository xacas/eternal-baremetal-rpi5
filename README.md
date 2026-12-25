# eternal-baremetal-rpi5

Bare-metal port of the [Eternal Software Initiative](https://www.eternal-software.org) Subleq+ Virtual Machine (`eternal/vm/vm.c`) for **Raspberry Pi 5 (BCM2712, AArch64)** built on [Circle](https://github.com/rsta2/circle).

Boots and natively renders `capsules/vmlinux.bootimage` (Linux 6.19 + BusyBox + DOOM on the Subleq+ One-Instruction-Set Computer) directly on bare-metal Raspberry Pi 5 hardware with HDMI output, USB HID keyboard support, and UART console/input.

## Demo Video

[![Eternal (Subleq+ VM) Bare-Metal on Raspberry Pi 5 - YouTube Demo](https://img.youtube.com/vi/mgmuaGplyPE/maxresdefault.jpg)](https://youtu.be/mgmuaGplyPE)

Watch on YouTube: https://youtu.be/mgmuaGplyPE

## Repository Layout

```text
eternal-baremetal-rpi5/
├── Makefile                 # Out-of-tree build into build/
├── src/
│   ├── main.cpp             # Bare-metal kernel entry point
│   ├── kernel.h / .cpp      # RPi 5 hardware integration (HDMI, USB/UART input, SD/XZ loader)
│   ├── vm.h / .cpp          # Subleq+ OISC virtual machine core (ported from eternal/vm/vm.c)
│   └── usbfactory.cpp       # Minimal USB factory (USB Hub + HID Boot Keyboard)
├── third_party/
│   └── xz/                  # Embedded 0BSD XZ (LZMA2) decompressor & bare-metal wrapper
├── tools/
│   └── upload_capsule.py    # First-time 2 Mbps UART capsule uploader & bench runner
└── build/                   # Generated objects & kernel_2712.{img,hex,elf,map,lst} (gitignored)
```

## Architecture & Features

- **1.5 GiB Subleq+ Address Space (`3 << 27` 32-bit signed words)**: Allocated from Circle's cached High Heap (`>= 1 GiB` DDR4 SDRAM on Raspberry Pi 5 8GB) with Cortex-A76 boosted to 2.4 GHz via `CCPUThrottle`.
- **Native HDMI Framebuffer Rendering**: Blits the VM's `800×512` `XRGB8888` framebuffer (`0x5FE70000`) to `CBcmFrameBuffer` at 30 FPS with automatic 2× integer scaling (`1600×1024` centered on `1920×1080`), dirty-scanline tracking, and aligned 64-bit `Device-nGnRE` writes supporting both `16 bpp` (`RGB565`) and `32 bpp` (`ARGB8888`).
- **Hardware Timekeeping**: Maps the ARMv8 54 MHz physical counter (`CNTPCT_EL0` / `CNTFRQ_EL0`) to Subleq clock slots `64..66` (`CLOCK_S_LO`, `CLOCK_S_HI`, `CLOCK_NS`) with nanosecond resolution.
- **Dual Input (USB HID Keyboard + UART Injection)**:
  - USB keyboards connected to Raspberry Pi 5 deliver raw USB HID usage scancodes (`+code` key down, `-code` key up) directly matching `SDL_Scancode`.
  - Incoming UART characters (and ANSI arrow escapes) on the RPi 5 debug UART are also translated into HID scancode events, while VM `PUTCHAR` (`B == -1`) outputs to UART (`115200` baud).
- **Flexible Capsule Loading (`SD:/vmlinux.bootimage` or `SD:/vmlinux.bootimage.xz`)**:
  - Loads either uncompressed `vmlinux.bootimage` (116 MB) or XZ-compressed `vmlinux.bootimage.xz` (18.3 MB, decompressed in ~2.4 s via embedded 0BSD `xz_dec`) from the FAT32 microSD card.
  - If neither file is on the SD card yet, automatically enters high-speed UART upload mode (`2,000,000` baud with CRC32-verified chunks) via `tools/upload_capsule.py` and caches `SD:/vmlinux.bootimage.xz` onto the SD card for fast subsequent cold boots.

## Building

Ensure Circle and its `SDCard` / `fatfs` addons are built for Raspberry Pi 5 (`AARCH = 64`, `RASPPI = 5` in `../circle/Config.mk`):

```bash
make -C ../circle/addon/SDCard -j$(nproc)
make -C ../circle/addon/fatfs -j$(nproc)
make -j$(nproc)
```

All build outputs (`build/kernel_2712.img`, `build/kernel_2712.hex`, and intermediate `.o` / `.d` files) are placed under `build/`.

## Running on Raspberry Pi 5 Hardware

### 1. First-Time Run (Provisions `vmlinux.bootimage.xz` onto SD Card if Needed)

```bash
python3 tools/upload_capsule.py --observe-sec 30.0
```

### 2. Subsequent Cold Boots via Circle's RPi 5 Bench Runner

Once `vmlinux.bootimage.xz` (or `vmlinux.bootimage`) is on the Raspberry Pi 5's FAT32 microSD card:

```bash
make -j$(nproc)
cd ../circle
python3 tools/rpi5_bench/rpi5_bench.py run ../eternal-baremetal-rpi5/build/kernel_2712.hex --no-build --observe-sec 18.0
```

### 3. Standalone SD Card Boot (No Host PC Needed)

Copy `build/kernel_2712.img` (as `kernel_2712.img`) and `vmlinux.bootimage.xz` (or `vmlinux.bootimage`) to the root of a FAT32 microSD card alongside Raspberry Pi 5 firmware files (`bcm2712-rpi-5-b.dtb`, `overlays/bcm2712d0.dtbo`, `config.txt` with `arm_64bit=1` and `kernel_address=0x80000`).

## License

MIT License (see [LICENSE](LICENSE)). Embedded XZ decompressor (`third_party/xz/`) is licensed under `0BSD` (Public Domain equivalent).
