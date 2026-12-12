# Files used from the Pixel 8a (akita) port

The HakiOS port by [Martinvlba](https://github.com/Martinvlba) to the Pixel 8a (akita,
Tensor G3 "zuma"), is where the Pixel 9 Pro (Tensor G4 "zumapro") port started: both phones have the Mali-G715 MC7 and close chips.
These are the files this port used, linked at the commit used (`5fc8af0`). Only these files were used, so only these are linked; they have no licence, so they are
linked here and not copied.

| File | What this port took from it |
|---|---|
| [drivers/power/hakios.akita_acpm.c](https://github.com/Martinvlba/hakios-devices-akita/blob/5fc8af0fd0aaab44b26de0506ce554febebebfbc/drivers/power/hakios.akita_acpm.c) | The ACPM (power firmware) IPC client: mailbox, SRAM and channel layout; the PMIC requests (touch supplies, RTC, charger rails) go through it (`zuma_touch.c`) |
| [drivers/power/hakios.akita_dvfs.c](https://github.com/Martinvlba/hakios-devices-akita/blob/5fc8af0fd0aaab44b26de0506ce554febebebfbc/drivers/power/hakios.akita_dvfs.c) | CPU and memory clocks through ACPM DVFS: the CPU governor in `zuma_usb_net.c` |
| [drivers/input/hakios.akita_touch.c](https://github.com/Martinvlba/hakios-devices-akita/blob/5fc8af0fd0aaab44b26de0506ce554febebebfbc/drivers/input/hakios.akita_touch.c) | The touch bus bring-up (USI2 clocks, gates, sysreg, SPI) used by `zuma_touch.c` |
| [drivers/display/hakios.akita_display.c](https://github.com/Martinvlba/hakios-devices-akita/blob/5fc8af0fd0aaab44b26de0506ce554febebebfbc/drivers/display/hakios.akita_display.c) | The DECON / framebuffer approach on Tensor |
| [soc/zuma.addrs](https://github.com/Martinvlba/hakios-devices-akita/blob/5fc8af0fd0aaab44b26de0506ce554febebebfbc/soc/zuma.addrs) | Tensor G3 register addresses, checked against zumapro's |
| [drivers/power/conf](https://github.com/Martinvlba/hakios-devices-akita/blob/5fc8af0fd0aaab44b26de0506ce554febebebfbc/drivers/power/conf), [drivers/input/conf](https://github.com/Martinvlba/hakios-devices-akita/blob/5fc8af0fd0aaab44b26de0506ce554febebebfbc/drivers/input/conf), [drivers/gpu/conf](https://github.com/Martinvlba/hakios-devices-akita/blob/5fc8af0fd0aaab44b26de0506ce554febebebfbc/drivers/gpu/conf) | How the drivers are configured and built |
| [device.conf](https://github.com/Martinvlba/hakios-devices-akita/blob/5fc8af0fd0aaab44b26de0506ce554febebebfbc/device.conf), [soc.args](https://github.com/Martinvlba/hakios-devices-akita/blob/5fc8af0fd0aaab44b26de0506ce554febebebfbc/soc.args) | The device description and boot arguments |
| [README.md](https://github.com/Martinvlba/hakios-devices-akita/blob/5fc8af0fd0aaab44b26de0506ce554febebebfbc/README.md), [STATUS.md](https://github.com/Martinvlba/hakios-devices-akita/blob/5fc8af0fd0aaab44b26de0506ce554febebebfbc/STATUS.md), [boot-info/first-boot-2026-11-01-eight-cores.txt](https://github.com/Martinvlba/hakios-devices-akita/blob/5fc8af0fd0aaab44b26de0506ce554febebebfbc/boot-info/first-boot-2026-11-01-eight-cores.txt) | Status and the eight-core boot log, used as the reference for what works on Tensor |

Thank you, Martinvlba.
