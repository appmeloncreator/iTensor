# iTensor

iOS 27 (HakiOS kernel) running on the **Google Pixel 9 Pro** (`caiman`, Tensor G4 / zumapro, Mali-G715 MC7).
This repository holds only our own source and the open-source code it builds on: no IPSW, no iOS root, no Apple binaries.
The iOS parts are fetched and packed locally by each person from their own copy.

## Branches

| Branch | What | Based on |
|---|---|---|
| `kernel` | The HakiOS xnu kernel tree with the Pixel 9 Pro drivers (`drivers/board/zuma_*.c`, `drivers/iokit/ZumaMali.cpp`, the loader, HFS+ data volume) | [oosexgang/hakios-xnu-kernel](https://github.com/oosexgang/hakios-xnu-kernel) |
| `malimetal` | The Metal plugin and DRM layer for the Mali GPU (Mesa panvk underneath) | [Ken-u/MaliMetal](https://github.com/Ken-u/MaliMetal) |
| `metal2vulkan` | The Metal-to-Vulkan translation runtime MaliMetal uses, with our fixes for iOS 27 apps (GPL/LGPL, full history) | [steelbrain/metal2vulkan](https://github.com/steelbrain/metal2vulkan) |

Build, flash and test scripts are in [`tools/`](tools/).

## What works (December 2026)

- Boots from flash to the home screen, iOS 27 with Liquid Glass; data volume on HFS+ in flash (persistent)
- Touch, power button, GPU acceleration (Metal over Vulkan on the Mali-G715), Photos edit, Notes drawing
- Panel at 120 Hz; CPU and memory clocks follow the load
- Battery percentage; charging (input limit follows the USB-C source's 0.5 / 1.5 / 3 A advertisement; no USB PD yet)
- Clock kept across power-off (the S2MPG14 PMIC's RTC)
- Power off and restart from iOS; Spotlight search
- Not yet: Wi-Fi, audio, Bluetooth, sensors, cameras, modem; 7 of 8 cores (core 0 runs the loader's UFS service)

## Licences and credits

Each branch keeps its upstream's licences: the kernel tree APSL-2.0 and MIT (see its `NOTICE.md` and `LICENSES/`),
MaliMetal BSD-2-Clause-Patent, metal2vulkan its GPL/LGPL licences, `tools/` MIT. Register facts for the Pixel's chips come from Google's GPL kernel sources and are named
in the code's comments; no code was copied from them.

Progress is tracked on the iOSOnAnd tracker: https://hackios.appaiproxy.com/device/pixel-9-pro
