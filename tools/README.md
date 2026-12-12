# tools

The scripts used to build, flash and test iTensor on the Pixel 9 Pro, as they were run (WSL Ubuntu plus Windows PowerShell).
Paths inside them are the author's machine (`~/hk/...`, a scratch folder); adjust them for yours. MIT licence.

- `build/`: `mali16.sh` builds the kernel and the boot image (`boot_b-gpu-metal-*.img`) with the boot-args in use
  (`panel_hz=120 fb_hz=120`, battery, HFS+ data volume, ...); `mmios.sh plugin` builds the MaliMetal plugin;
  `getipsw.sh`, `unpack27.sh`, `build27.sh` fetch and unpack iOS 27.2 (iPhone12,1) **locally**: nothing from Apple is in this repository.
- `phone/`: `cycle.ps1 IMG` reboots the phone to fastboot, flashes `boot_b` and waits for SSH; `ph.sh` runs a command on the phone
  over USB networking; `shot.sh` saves a framebuffer capture; `swipetest.sh` measures home-screen swipe frame rates.
- `analysis/`: dyld shared cache helpers (symbols, local symbols, disassembly with selector names, memory peeks).
- `fn_test/`: an on-phone test program (Metal, ASTC, CoreAnimation, Objective-C runtime probes).

The SSH key the scripts use (`id_phone`) is not included: make your own.
