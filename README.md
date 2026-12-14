# iTensor

## Credits and sources

iTensor stands on the work of these projects. Thank you to all of their authors.

**Code in this repository (each keeps its own licence):**

| Project | Authors | Where here | Licence |
|---|---|---|---|
| [HakiOS xnu kernel](https://github.com/oosexgang/hakios-xnu-kernel) (commit `f758a16`) | oosexgang and HakiOS contributors | `kernel` branch | APSL-2.0 / MIT |
| [XNU](https://github.com/apple-oss-distributions/xnu) `xnu-12377.121.6` and Apple's open-source HFS+ | Apple | inside `kernel` | APSL-2.0 |
| HFS+ for HakiOS, from [Jesvi-iOS](https://github.com/jesvi-eulah/Jesvi-iOS) | jesvi-eulah | `kernel/overlay/bsd/hfs` | APSL-2.0 |
| [MaliMetal](https://github.com/Ken-u/MaliMetal) (`ed4d549`) | Ken-u | `malimetal` branch | BSD-2-Clause-Patent |
| [Mali kernel driver](https://github.com/Ken-u/Mali) | Ken-u | `mali-kmod` branch | see its LICENSE |
| [metal2vulkan](https://github.com/steelbrain/metal2vulkan) (`720ef1ce9`) | steelbrain | `metal2vulkan` branch | GPL / LGPL |
| [Mesa](https://mesa3d.org) 26.3.2 (panfrost / panvk) | the Mesa developers | `mesa` branch | MIT and others |
| [U-Boot](https://source.denx.de/u-boot/u-boot) v2027.01-rc4 | DENX and U-Boot contributors | `u-boot` branch | GPL-2.0+ |
| Scion / HakiOS patches | Scion-Project ([xnu fork](https://github.com/Scion-Project/xnu)) | `third_party/scion-patches` | APSL-2.0 / MIT |

**Used to build, unmodified (not copied here):** [LLVM](https://github.com/llvm/llvm-project) 20.1.8,
[libdrm](https://gitlab.freedesktop.org/mesa/drm) 2.4.123, [SPIRV-Headers](https://github.com/KhronosGroup/SPIRV-Headers) `7944ae8`,
[SPIRV-Tools](https://github.com/KhronosGroup/SPIRV-Tools) `9c5bc9d`, [SPIRV-LLVM-Translator](https://github.com/KhronosGroup/SPIRV-LLVM-Translator) `c7035b5`,
[glslang](https://github.com/KhronosGroup/glslang) 16.4.0, [AOSP mesa3d](https://android.googlesource.com/platform/external/mesa3d) `224e91e`,
[ldid](https://github.com/ProcursusTeam/ldid), [Sileo](https://github.com/Sileo/Sileo) and the Procursus bootstrap on the phone.

**Facts learned from (register maps, command sequences, bring-up order; no code copied):**
Google's GPL Pixel kernel sources ([soc/gs](https://android.googlesource.com/kernel/google-modules/soc/gs), the caimito
[display](https://android.googlesource.com/kernel/google-modules/display) and panel drivers, [bms](https://android.googlesource.com/kernel/google-modules/bms)),
the [Linux kernel](https://github.com/torvalds/linux) (rtc-s5m, Samsung S2MPG, Exynos HSI2C, TCPCI), and these other ports, which are credited
but **not included because they carry no licence** (their code can only be published by their authors):
the Pixel 8a (akita) port by [Martinvlba](https://github.com/Martinvlba) (only the files this port used are linked, in [third_party/AKITA.md](third_party/AKITA.md)),
[UniXNU / AdrenoMetal](https://github.com/UniXNU/AdrenoMetal), the Galaxy A21s (Exynos 850) iOS 27 port, and the Scion docs.
The OnePlus Nord 2 port ([frxncyyy/ios-denniz](https://github.com/frxncyyy/ios-denniz)) is credited in the kernel's NOTICE.md.

iOS itself is Apple's and is not in this repository: each person fetches and unpacks their own copy locally (`tools/build/`).

iOS 27 (HakiOS kernel) running on the **Google Pixel 9 Pro** (`caiman`, Tensor G4 / zumapro, Mali-G715 MC7).
This repository holds only our own source and the open-source code it builds on: no IPSW, no iOS root, no Apple binaries.
The iOS parts are fetched and packed locally by each person from their own copy.

## Branches

| Branch | What | Based on |
|---|---|---|
| `kernel` | The HakiOS xnu kernel tree with the Pixel 9 Pro drivers (`drivers/board/zuma_*.c`, `drivers/iokit/ZumaMali.cpp`, the loader, HFS+ data volume) | [oosexgang/hakios-xnu-kernel](https://github.com/oosexgang/hakios-xnu-kernel) |
| `malimetal` | The Metal plugin and DRM layer for the Mali GPU (Mesa panvk underneath) | [Ken-u/MaliMetal](https://github.com/Ken-u/MaliMetal) |
| `metal2vulkan` | The Metal-to-Vulkan translation runtime MaliMetal uses, with our fixes for iOS 27 apps (GPL/LGPL, full history) | [steelbrain/metal2vulkan](https://github.com/steelbrain/metal2vulkan) |
| `mesa` | Mesa 26.3.2 with our panvk / panfrost changes for the Darwin Mali driver | [Mesa](https://mesa3d.org) |
| `u-boot` | U-Boot for the Pixel 9 Pro (defconfig, zumapro UFS driver, caiman device tree) | [U-Boot](https://source.denx.de/u-boot/u-boot) |
| `mali-kmod` | Ken-u's Mali kernel driver, as used | [Ken-u/Mali](https://github.com/Ken-u/Mali) |

Build, flash and test scripts are in [`tools/`](tools/).

## What works (December 2026)

- Boots from flash to the home screen, iOS 27 with Liquid Glass; data volume on HFS+ in flash (persistent)
- Touch, power button, GPU acceleration (Metal over Vulkan on the Mali-G715), Photos edit, Notes drawing
- Panel at 120 Hz; CPU and memory clocks follow the load
- Battery percentage; charging (input limit follows the USB-C source's 0.5 / 1.5 / 3 A advertisement; no USB PD yet)
- Clock kept across power-off (the S2MPG14 PMIC's RTC)
- Power off and restart from iOS; Spotlight search
- Wi-Fi (BCM4390 over PCIe): scans, joins WPA2 networks, DHCP, browsing and SSH; no false "Failed to join" pop-up.
  Not yet: auto-join after a reboot; long heavy uploads can drop the link
- Bluetooth: the controller comes up and bluetoothd stays running
- Thermal guard: throttling steps at 75 / 82 / 88 °C on the chip, the battery (47-49 °C) as an emergency brake,
  power-off at 100 °C or a 52 °C battery; full speed in normal use
- Battery life: background work runs on the efficiency cores (about 450 mA with the screen on, was about 1 A)
- USB network to the PC (10.77.0.0/24, the phone hands out the address); comes back after unplugging the cable
- Not yet: audio, sensors, cameras, modem, setting a passcode; 7 of 8 cores (core 0 runs the loader's UFS service)

## Licences and credits

Each branch keeps its upstream's licences: the kernel tree APSL-2.0 and MIT (see its `NOTICE.md` and `LICENSES/`),
MaliMetal BSD-2-Clause-Patent, metal2vulkan its GPL/LGPL licences, `tools/` MIT. Register facts for the Pixel's chips come from Google's GPL kernel sources and are named
in the code's comments; no code was copied from them.

Progress is tracked on the iOSOnAnd tracker: https://hackios.appaiproxy.com/device/pixel-9-pro
