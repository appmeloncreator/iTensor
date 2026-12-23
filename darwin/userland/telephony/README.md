# caiman telephony (iOS side)

User-space half of the Pixel 9 Pro's calls, texts and mobile data. The kernel half is `drivers/board/zuma_modem.c`
(`kern.hakios.modem_*` sysctls). Built with the darwin userland env (`$DYN`, then `pac_strip`); signed on the phone with `ldid`.

| file | installed as | what |
|---|---|---|
| `telephonyd.m` | `/var/jb/usr/libexec/caiman-telephonyd` (sign with `ent.xml`, `-Icom.apple.coretelephony`) | CallKit provider posing as CommCenter's: the Phone app dials and answers natively; caller ID from `modem_call_number`. Port of Jesvi-iOS `tools/cellular/telephonyd` (MIT). |
| `callroute.m` | `libhakios-callroute.dylib` in callservicesd, InCallService | earpiece/speaker route and the proximity screen-off during calls |
| `smsbridge.m` | `libhakios-sms.dylib` in imagent | SMS both ways in Messages (GSM 7 / UCS-2, concatenated); MMS receive/send code (parked: Verizon's MMS server does not answer yet) |
| `mmsgate.m` | `libhakios-mmsgate.dylib` in MobileSMS, imagent, MessagesViewService | answers iOS's "MMS enabled" checks (no carrier bundle here) |
| `datad.c` | `/var/jb/usr/libexec/hakios-datad` (sign with `datad-ent.xml`) | mobile data: a utun fed from `modem_data_rx/tx`; all traffic over cellular while Wi-Fi is down (configd service + two /1 routes) |
| `mmsd.c` | `/var/jb/usr/libexec/hakios-mmsd` | HTTP to the MMSC over the cellular utun, for the SMS bridge |
| `hakios-phone.sh` | `/var/jb/hakios-phone.sh` (from prep.sh) | boot: libraries in, telephonyd, radio on, VoLTE (IMS PDN), the internet bearer, datad, mmsd, imagent kept enabled |

Nothing here logs numbers, message text, addresses or the IMEI/IMSI. The internet bearer's request
(`/var/jb/hakios-data-pdn.hex`) is omamobile's 983-byte SETUP_DATA_CALL layout with the carrier's APN.
