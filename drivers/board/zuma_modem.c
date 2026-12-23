/*
 * THE PIXEL 9 PRO (caiman, zumapro; Exynos 5400, "s5400"): devices-akita's hakios.akita_modem.c, the Pixel 8a's driver,
 * with this phone's differences. They come from its device tree (the caimito overlay's cpif node), Google's kernel for
 * it (google-modules/radio/samsung/s5400, GPL: read for the hardware's facts, none of its code is here) and its cbd:
 *  - the pins (gpp8, gpp12, gpp16, gpp21, gpa5) and their interrupts; PARTIAL_RST_N is new;
 *  - BOOT is taken in two stages, 0xb400 bytes (boot stage 0x3fff) and 0x16800 (0xffff), a doorbell each;
 *  - the doorbell is the start of BAR0, the ROM's "I wait" is boot stage bit 6;
 *  - more pieces to download: the table, PSP, MAIN, APM, VSS, DBGCORE, RF_CFG (a file of its own, chosen by this
 *    phone's hardware revision from hardware_config.json), NV_NORM, NV_PROT, REPLAY;
 *  - the handover block is made here, from the device tree Google's loader gave U-Boot (kept by it at ABL_COPY_PHYS).
 * Started by root, kern.hakios.modem_run=N (steps 1 to N), or by the boot-arg zmodem=N; by default nothing is touched.
 * Nothing that identifies a card or this phone (ICCID, IMSI, IMEI, NV data) is ever printed; nothing is written to the
 * phone's partitions. What follows is the 8a's description.
 *
 * The Pixel 8a's cellular modem: a Samsung Exynos 5300 ("s5300") beside the Tensor G3, reached over zuma's PCIe
 * channel 0 (zuma_pcie0.c) and a few megabytes of this phone's RAM that both sides read and write. Android
 * starts it with a kernel driver (cpif) and a daemon (cbd); here the kernel does both, polled, a step at a time.
 *
 * Nothing here is touched unless the boot-arg asks: modem=N performs steps 1 to N and stops, each saying what it is
 * about to touch before it does and what it found after; a step that does not find what it needs ends the sequence.
 *
 *   1  reads   the pins between the two (gph0, gph1 of the HSI1 pin controller; gpa0, gpa6, gpa7 of the alive one),
 *              the shared memory's control words and the page the modem's ROM reports its boot stage in, as the
 *              bootloader left them; the firmware's table of contents from the partition modem_a (ext4:
 *              hakios.zuma_modem_fs.c)
 *   2  writes  the shared memory's control words for a boot (the queues emptied, the boot magic), this phone's
 *              "handover block", the first-stage loader (BOOT of modem.bin) at the place the ROM fetches it from;
 *              the pins as Android's driver sets them and the modem powered off and on with them
 *   3  writes  PCIe channel 0 brought up at Gen1 (the ROM's speed), the modem found on it (144d:a5a5), its BAR0 and
 *              MSI capability set; the loader's address and size told, the doorbell rung; the boot stage waited for
 *              (0x3fff: the ROM took the loader and jumped to it)
 *   4  writes  the link taken down, the modem's wake pin waited for, the link up again at Gen3, the "link ack"
 *              doorbell
 *   5  writes  the firmware sent to the loader through the raw queue, stage by stage as cbd does: the table of
 *              contents, MAIN, VSS, APM from modem.bin; NV_NORM, NV_PROT, REPLAY from fw/ of the small image (this
 *              phone's calibration and identity: pulled from its Android into fw-modem-akita/, never in git)
 *   6  writes  the start handshake: INIT_START from the modem, PIF_INIT_DONE, PHONE_START, INIT_END: the modem is
 *              online
 *   7  reads   what the modem then says by itself, for three seconds: every frame's channel, length and first bytes
 *   8  writes  requests in the modem's command protocol (SIT, on channel 245 as Android's rild): radio power, the
 *              baseband's version, the SIM's state, the registration states, the operator, the signal; the answers
 *              and whatever else comes are said for modem_listen seconds (20). The device's identity is not asked for
 *
 * Where everything comes from: Google's driver for this phone (google-modules/soc/gs, drivers/soc/google/cpif:
 * modem_ctrl_s5100.c, link_device.c, link_device_memory*.c, s51xx_pcie.c; the layout of the shared memory, the pins'
 * order and delays, the frame header), the phone's device tree (node cpif: offsets, channel numbers, the reserved
 * memory), and a trace of Android's cbd starting the modem (11-19: its ioctls and every write to /dev/umts_boot0) --
 * cbd is closed, the download's commands below are what it was seen to send. That code is GPL and none of it is
 * here: the numbers are the hardware's and the firmware's facts.
 *
 * The download (step 5), each command a frame on channel 241 answered by a 4-byte frame (byte 1's high nibble 0xc):
 *   10 a1 00 00                                         start
 *   1b a1 LEN TOTAL OFFSET + the table of contents      (LEN = bytes that follow LEN, 16 bit; 0x410 bytes)
 *   1d a1 00 00                                         end of the table
 *   for stage s = 2..7 (MAIN VSS APM NV_NORM NV_PROT REPLAY, the table's order):
 *     s0 a1 00 00;  sb a1 LEN TOTAL OFFSET + up to 0xc000 bytes, until all are sent;
 *     (MAIN only) 21 a3 00 00 + the table's checksum word, answered 20 c3;  sd a1 00 00
 *   00 a4 00 00                                         run it
 *
 *   9  stays   the modem's file service answered (channel 41, Android's rfsd: the modem saves its NV data to the
 *              phone a few seconds after it starts) and everything it says said, until the phone restarts. The NV
 *              data it sends is kept in memory and counted, not written anywhere yet
 *
 * The file service, as rfsd was seen to speak it: messages { u16 command, u16 sequence, u32 length } + values, the
 * answer under the request's sequence number.
 *   the modem: 7 { id }                         open an NV file (3: protected, 1: normal)    we: 3 { 0, id }
 *   the modem: 6 { id, offset, size, 2 }        "take size bytes from me"                    we: 2 { id, offset, n } ...
 *   the modem: 2 { 0, id, n } + n bytes         ... each answered so, n <= 0x7dc, then       we: 3 { 0, id }
 *   the modem: 5 { id }                         close                                        we: 3 { 0, id }
 *   the modem: 3 { 0, id, 0 }                   its acknowledgement of our 3
 *   the modem: 4 { id, n } + a path             open a file of Android's by name (6 with direction 1 then reads it):
 *                                               not answered here -- the files are Android's vendor partition's
 *
 * More boot-args: modem_delay=SECONDS (25) after the kernel's start before step 1; modem_listen=SECONDS (20);
 * modem_link_sleep=0: step 9 keeps the link up (by default it follows the modem's wake pin: down when the modem lets
 * it go, up when either side has something); modem_ask_every=SECONDS: step 9 asks the radio's power that often (a test
 * of the wake from our side); modem_radio=1: step 8 also turns the radio on (SET_RADIO_POWER), as Android does with a SIM.
; modem_irq=0: step 9 by the clock
 * alone (200 looks a second) instead of woken by the modem's interrupts; modem_crash_after=SECONDS: a test of
 * step 9's restart -- the modem is asked to stop that long into step 9 (the dump-request pin).
 *
 * For Darwin: sysctl kern.hakios.cellular_radio, _sim, _baseband, _registered, _rat, _operator, _dbm, _bars, _up, kept
 * from the modem's answers and indications while step 8 or 9 runs.
 */
#include <kern/clock.h>
#include <kern/kalloc.h>
#include <kern/sched_prim.h>
#include <kern/startup.h>
#include <kern/thread.h>
#include <kern/thread_call.h>
#include <libkern/libkern.h>
#include <libkern/crc.h>
#include <miscfs/apfs/libdeflate/libdeflate.h>
#include <mach/mach_types.h>
#include <pexpert/pexpert.h>
#include <sys/fcntl.h>
#include <sys/proc.h>
#include <sys/kauth.h>
#include <sys/systm.h>
#include <sys/sysctl.h>
#include <sys/uio.h>
#include <sys/vnode.h>
#include <sys/vnode_internal.h>
#include <vm/vm_kern.h>
#if __has_include(<vm/vm_kern_xnu.h>)
#include <vm/vm_kern_xnu.h>   /* HakiOS: kmem_alloc and KMA_* moved here in xnu-12377 */
#endif
#include <vm/pmap.h>

extern vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
extern vm_map_address_t pmap_map(vm_map_address_t virt, vm_offset_t start, vm_offset_t end, vm_prot_t prot, unsigned int flags);
extern const uint8_t *hakios_image_file(const char *dir, const char *name, uint64_t *size, int *disk_out);
extern int hakios_ufs_read_partition(const char *name, uint64_t offset, uint8_t *dst, uint64_t len, uint64_t *bytes);
extern kern_return_t thread_terminate(thread_t thread);

/* osfmk/arm64/gic_v3_irq.c */
extern kern_return_t gic_v3_spi_attach(uint32_t intid, bool edge, void (*handler)(void *context, uint32_t intid), void *context);
extern void gic_v3_spi_mask(uint32_t intid);
extern void gic_v3_spi_unmask(uint32_t intid);

/* hakios.zuma_modem_fs.c */
struct zuma_modem_file;
typedef int (*zuma_modem_fs_read_t)(void *context, uint64_t offset, uint8_t *dst, uint64_t len);
extern int zuma_modem_fs_open(zuma_modem_fs_read_t read, void *context, const char *path, struct zuma_modem_file *file);
extern int zuma_modem_file_read(struct zuma_modem_file *file, uint64_t offset, uint8_t *dst, uint64_t len);
extern uint64_t zuma_modem_file_size(const struct zuma_modem_file *file);
extern size_t zuma_modem_file_bytes(void);

/* zuma_pcie0.c */
extern bool zuma_pcie0_up(unsigned gen);               /* the PHY, the root complex, PERST#, training; the windows */
extern void zuma_pcie0_down(void);
extern uint32_t zuma_pcie0_ep_read(uint32_t reg);       /* the endpoint's configuration space */
extern void zuma_pcie0_ep_write(uint32_t reg, uint32_t value);
extern volatile uint8_t *zuma_pcie0_window(uint32_t bus_offset, uint32_t size);  /* bus 0x14e00000 + offset, mapped */
extern uint32_t zuma_pcie0_msi_take(void);              /* the root complex's MSI status (group 0), read and cleared */

extern int proc_suser(struct proc *p);

/* ---- where things are ---- */

/* RAM both sides use (the device tree's cp_rmem, cp_rmem_1, cp_msi_rmem: no-map in U-Boot's tree, never Darwin's) */
#define IPC_PHYS                0xea400000ULL   /* control words and the queues, 8 MB */
#define IPC_SIZE                0x00800000u
#define MSI_PHYS                0xf6200000ULL   /* a page: the address the modem's MSIs are written to; the ROM's words */
#define PKTPROC_PHYS            0xe8000000ULL   /* the packet processor's 32 MB (the modem's 0x20000000) */
#define PKTPROC_DL_INFO         0x00000000u
#define PKTPROC_UL_INFO         0x01c00000u
#define PKTPROC_MAPPED          0x01c01000u     /* as far as the two info regions */

/* the ROM's words in the MSI page */
#define MSI_ERR_REPORT          0x08
#define MSI_BOOT_STAGE          0x10            /* bits the ROM sets as it goes; 0xff: waits for the doorbell */
#define MSI_IMG_ADDR_LO         0x14
#define MSI_IMG_ADDR_HI         0x18
#define MSI_IMG_SIZE            0x1c
#define MSI_OTP_VERSION         0x20
#define MSI_FLAG_CAFE           0x30
#define MSI_SUB_BOOT_STAGE      0x34
#define MSI_DB_LOOP_COUNT       0x38
#define MSI_DB_RECEIVED         0x3c
#define MSI_BOOT_SIZE           0x40
#define BOOT_STAGE_WAITS        0x40u           /* bit 6 here: the ROM waits for the doorbell */
#define BOOT_STAGE_BL1_DONE     0x3fffu         /* the first 0xb400 bytes of BOOT taken */
#define BOOT_STAGE_DONE         0xffffu         /* ... the rest too, and jumped to */
#define BOOT_BL1_SIZE           0xb400u
#define BOOT_LOADER_SIZE        0x16800u

/* the shared memory */
#define IPC_MAGIC               0x000
#define IPC_ACCESS              0x004
#define IPC_FMT_TX_HEAD         0x008
#define IPC_FMT_TX_TAIL         0x00c
#define IPC_FMT_RX_HEAD         0x010
#define IPC_FMT_RX_TAIL         0x014
#define IPC_RAW_TX_HEAD         0x018
#define IPC_RAW_TX_TAIL         0x01c
#define IPC_RAW_RX_HEAD         0x020
#define IPC_RAW_RX_TAIL         0x024
#define IPC_SRINFO_OFFSET       0x064
#define IPC_CAP_OFFSET          0x070
#define IPC_BOOT_INDICATOR      0x090
#define IPC_AP_CAP0             0x0a0
#define IPC_CP_CAP0             0x0a4
#define IPC_AP_CAP1             0x0a8
#define IPC_CP_CAP1             0x0ac
#define IPC_AP2CP_MSG           0x800
#define IPC_CP2AP_MSG           0x804
#define IPC_AP2CP_STATUS        0x808
#define IPC_CP2AP_STATUS        0x80c
#define IPC_HANDOVER            0x82c
#define IPC_HANDOVER_SIZE       161u
#define IPC_BOOT_LOG            0xc00           /* a length word, then text the modem's loader writes */
#define IPC_FMT_TX_BUF          0x1000
#define IPC_FMT_TX_SIZE         0x1000u
#define IPC_FMT_RX_BUF          0x2000
#define IPC_FMT_RX_SIZE         0x1000u
#define IPC_RAW_TX_BUF          0x3000
#define IPC_RAW_TX_SIZE         0x1fd000u
#define IPC_RAW_RX_BUF          0x200000
#define IPC_RAW_RX_SIZE         0x200000u
#define IPC_BOOT_IMG            0x10000         /* the first-stage loader, for the ROM (inside the raw TX buffer) */

#define MAGIC_IPC               0x000000aau
#define MAGIC_BOOT              0x0000bdbdu
#define STATUS_DUAL_SIM         0x00004000u     /* ap2cp status bits 15:14 = 1 */
#define AP_CAPABILITIES         0x00000003u     /* the uplink packet processor, extended channels: what Android says */

/* the interrupt words (ap2cp_msg, cp2ap_msg) */
#define MSG_INIT_START          0xc1u
#define MSG_INIT_END            0xc2u
#define MSG_PHONE_START         0xc8u
#define MSG_PIF_INIT_DONE       0xcdu
#define MSG_SEND_RAW            0x81u
#define MSG_SEND_FMT            0x82u
#define DOORBELL_OFFSET         0u              /* the start of the modem's BAR0 (pci_db_addr 0; the 8a: +0x60000) */
#define DOORBELL_MSG            0x00010000u
#define DOORBELL_LINK_ACK       0x0001000eu

/* a frame: 12 bytes, then the payload, then zeros to a multiple of 8 */
#define FRAME_SYNC              0xabcdu
#define FRAME_SINGLE            0xc000u
#define FRAME_HEADER            12u
#define CH_BOOT                 241u
#define CH_RFS                  41u             /* umts_rfs0: the modem's file service */
#define CH_RIL                  245u            /* umts_ipc0: the command protocol, SIM 1's stack */
#define CH_GNSS_BOOT            240u            /* gnss_boot: the GNSS receiver's code load, through the modem */
#define GNSS_FW_PHYS            (IPC_PHYS + 0x800000u)  /* cp_rmem's GNSS_FW region: Kepler's firmware, 4 MB */
#define GNSS_FW_SIZE            0x400000u

/*
 * The command protocol ("SIT"; the numbers are the names' in Android's vendor.radio.protocol.sit.base, the layout as
 * rild was seen to use it): a request is { u16 0, u16 id, u16 length, u16 token, u32 0 } + parameters; its answer
 * { u16 1, id, length, token, u16 0, u16 error } + values; an indication { u16 2, id, length, u16 0 } + values.
 */
#define SIT_GET_SIM_STATUS              0x0200u
#define SIT_SET_SIM_CARD_POWER          0x024cu
#define SIT_GET_SLOT_STATUS             0x024du
#define SIT_IND_SIM_SLOT_STATUS_CHANGED 0x024eu
#define SIT_SET_LOGICAL_TO_PHYSICAL_SLOT_MAPPING 0x0250u
#define SIT_VERIFY_SIM_PIN              0x0201u
#define SIT_IND_SIM_STATUS_CHANGED      0x0210u
#define SIT_GET_CS_REG_STATE            0x0700u
#define SIT_GET_CS_REG_STATE            0x0700u
#define SIT_GET_PS_REG_STATE            0x0701u
#define SIT_GET_PREFERRED_NTW_TYPE      0x070bu
#define SIT_GET_OPERATOR                0x0702u
#define SIT_SET_RADIO_POWER             0x0800u
#define SIT_SET_ALLOW_NETWORK            0x074fu
#define SIT_GET_NTW_MODE                0x0703u        /* (12-20) the network selection: automatic or manual */
#define SIT_SET_NTW_MODE_AUTO           0x0704u        /* (12-20) automatic, as Android sets it */
#define SIT_OEM_SET_CARRIER_CONFIG       0x4600u /* (unnamed in rild's table: the carrier configuration's place and manifest) */
#define SIT_OEM_IND_CARRIER_INFO         0x4602u /* (... the modem saying whose card it has) */
#define SIT_SET_DEBUG_TRACE                     0x090bu
#define SIT_SET_NULL_CIPHER_INTEGRITY_ENABLE    0x096du
#define SIT_SET_IND_CMD_FILTER                  0x0928u
#define SIT_SET_SCREEN_STATE                    0x0902u
#define SIT_SET_PREFERRED_DATA_MODEM    0x0740u
#define SIT_SET_VOICE_OPERATION         0x091au
#define SIT_SET_VONR_CAPABILITY         0x0954u
#define SIT_SET_INITIAL_ATTACH_APN      0x0603u
#define SIT_SET_MODEM_CONFIG            0x093fu
#define SIT_SET_SGC                     0x0404u
#define SIT_GET_RADIO_POWER             0x0801u
#define SIT_IND_RADIO_STATE_CHANGED     0x0802u
#define SIT_IND_RADIO_READY             0x0803u
#define SIT_GET_SIGNAL_STRENGTH         0x0900u
#define SIT_SET_DEVICE_INFO             0x0922u
/* (12-21, after Trijal Saha's samsung-sit for the Tensor G4, which registers this modem family: stock's start-up order) */
#define SIT_ALLOW_DATA                  0x0710u /* one byte, 1: the packet domain may be used -- before the radio and after */
#define SIT_OEM_SW_VERSION              0x4605u /* the two digits the IMEISV ends with, the CP firmware's version */
#define SIT_GET_IMEISV_Q                0x0402u
#define SIT_IND_REG_FAILED              0x074au
#define SIT_CARRIER_CONFIG_STATUS       0x4601u
#define SIT_SET_DATA_PROFILE            0x0613u /* the carrier's APN list, one request each, before the radio */
#define SIT_SET_AP_SYSTEM_TIME          0x0949u
#define SIT_IND_NTW_STATE_CHANGED       0x070eu
#define SIT_GET_BASEBAND_VERSION        0x0901u
#define SIT_IND_SIGNAL_STRENGTH         0x0906u

/* the endpoint */
#define EP_VENDOR_SAMSUNG       0x144du
extern uint32_t zuma_pcie0_mem_bus;        /* (12-21) zuma_pcie0.c's boot-arg zpcie_bus */
#define EP_BAR0_BUS             zuma_pcie0_mem_bus
#define EP_MSI_CAP              0x50

/* the pins (zumapro's banks: Google's pinctrl-gs.c, gpp17 comes before gpp16) */
#define PIN_PERIC0              0x10840000ULL
#define PIN_PERIC1              0x10c40000ULL
#define PIN_FAR                 0x154e0000ULL
enum { CTL_PERIC0, CTL_PERIC1, CTL_FAR, CTL_COUNT };
#define BANK_GPP8               0x100
#define BANK_GPP12              0x180
#define BANK_GPP16              0x220
#define BANK_GPP21              0x40
#define BANK_GPA5               0x00
#define PIN_CON                 0x00
#define PIN_DAT                 0x04
#define PIN_PUD                 0x08
/* the far-alive controller's pins as interrupts (gpa5: its only bank; one line of the GIC a pin) */
#define EINT_CON_GPA5           0x700           /* 4 bits a pin: 4 = both edges */
#define EINT_MASK_GPA5          0x900           /* a bit a pin: 1 = masked */
#define EINT_PEND_GPA5          0xa00           /* a bit a pin: written 1 to clear */
#define WAKE_BIT                1u
#define ACTIVE_BIT              2u
#define INTID_CP2AP_WAKEUP      93u             /* gpa5-1: SPI 61 */
#define INTID_CP2AP_ACTIVE      94u             /* gpa5-2: SPI 62 */
#define INTID_MSI0              448u            /* the root complex's MSI group 0: SPI 416 */

struct pin { uint8_t controller; uint16_t bank; uint8_t bit; const char *name; };
static const struct pin AP2CP_WAKEUP = { CTL_PERIC0, BANK_GPP16, 0, "AP2CP_WAKEUP" },
    AP2CP_DUMP_NOTI = { CTL_PERIC0, BANK_GPP16, 1, "AP2CP_DUMP_NOTI" }, AP2CP_AP_ACTIVE = { CTL_PERIC0, BANK_GPP16, 2, "AP2CP_AP_ACTIVE" },
    AP2CP_CP_WRST_N = { CTL_PERIC0, BANK_GPP16, 3, "AP2CP_CP_WRST_N" }, AP2CP_CP_PWR = { CTL_PERIC0, BANK_GPP12, 2, "AP2CP_CP_PWR" },
    AP2CP_NRESET = { CTL_PERIC0, BANK_GPP12, 3, "AP2CP_NRESET" }, AP2CP_PM_WRST_N = { CTL_PERIC0, BANK_GPP8, 3, "AP2CP_PM_WRST_N" },
    CP2AP_CP_WRST_N = { CTL_PERIC0, BANK_GPP8, 2, "CP2AP_CP_WRST_N" }, AP2CP_PARTIAL_RST_N = { CTL_PERIC1, BANK_GPP21, 6, "AP2CP_PARTIAL_RST_N" },
    CP2AP_PS_HOLD = { CTL_FAR, BANK_GPA5, 0, "CP2AP_PS_HOLD" }, CP2AP_WAKEUP = { CTL_FAR, BANK_GPA5, 1, "CP2AP_WAKEUP" },
    CP2AP_CP_ACTIVE = { CTL_FAR, BANK_GPA5, 2, "CP2AP_CP_ACTIVE" };

/* modem.bin's table of contents: 32-byte entries */
struct toc_entry { char name[12]; uint32_t file_offset, load_address, size, crc, index; };
#define TOC_BYTES               0x410u
#define TOC_ENTRIES             16u             /* (read; toc_count of them are used: 11 on this phone) */
#define DOWNLOAD_CHUNK          0xc000u

static unsigned toc_count;
static unsigned int steps, step, listen_s = 20, link_sleep = 1, ask_every_s, radio_on, restarts, crash_after_s, use_irq = 1;
static unsigned pktproc_on;
static volatile uint8_t *ipc, *msi, *pktproc, *pin_base[CTL_COUNT], *doorbell;
static struct zuma_modem_file *firmware;
static struct toc_entry toc[TOC_ENTRIES];
static uint8_t toc_raw[TOC_BYTES];
static uint16_t frame_count;
static uint8_t channel_count[256];
static uint32_t ep_saved_msi[4], ep_pm_cap;

/* ---- small things ---- */

static inline uint32_t
rd(volatile uint8_t *base, uint32_t off)
{
	return *(volatile uint32_t *)(base + off);
}

static inline void
wr(volatile uint8_t *base, uint32_t off, uint32_t value)
{
	*(volatile uint32_t *)(base + off) = value;
	__asm__ volatile ("dsb sy" ::: "memory");
}

static void
sleep_ms(uint32_t ms)
{
	assert_wait_timeout((event_t)&steps, THREAD_UNINT, ms, NSEC_PER_MSEC);
	thread_block(THREAD_CONTINUE_NULL);
}

static uint64_t
now_ms(void)
{
	uint64_t ns;

	absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
	return ns / NSEC_PER_MSEC;
}

static bool
announce(unsigned int n, const char *what)
{
	if (n > steps) {
		return false;
	}
	step = n;
	printf("modem: %u: %s\n", n, what);
	return true;
}

/* RAM that is not Darwin's, mapped with kernel addresses of its own (not ml_io_map: its whole area is 8 MB) */
static volatile uint8_t *
map_ram(uint64_t phys, uint32_t size)
{
	vm_offset_t v = 0;

	size = (uint32_t)round_page(size);      /* (16 KB pages: the MSI page's mapping reaches 12 KB past it, never touched) */
	if (kmem_alloc(kernel_map, &v, size, KMA_VAONLY | KMA_PERMANENT, VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
		return NULL;
	}
	pmap_map(v, (vm_offset_t)phys, (vm_offset_t)(phys + size), VM_PROT_READ | VM_PROT_WRITE, VM_WIMG_WCOMB);
	return (volatile uint8_t *)v;
}

/* bytes into and out of the shared memory: plain stores and loads, no memcpy (uncached memory the modem reads) */
static void
shared_put(volatile uint8_t *dst, const uint8_t *src, uint32_t len)
{
	while (len != 0 && ((uintptr_t)dst & 7) != 0) {
		*dst++ = *src++;
		len--;
	}
	for (; len >= 8; len -= 8, dst += 8, src += 8) {
		uint64_t v;

		memcpy(&v, src, 8);
		*(volatile uint64_t *)dst = v;
	}
	while (len != 0) {
		*dst++ = *src++;
		len--;
	}
	__asm__ volatile ("dsb sy" ::: "memory");
}

static void
shared_get(uint8_t *dst, volatile const uint8_t *src, uint32_t len)
{
	while (len != 0) {
		*dst++ = *src++;
		len--;
	}
}

static void
shared_zero(volatile uint8_t *dst, uint32_t len)
{
	while (len != 0) {
		*dst++ = 0;
		len--;
	}
	__asm__ volatile ("dsb sy" ::: "memory");
}

/* ---- pins ---- */

static volatile uint8_t *
pin_bank(const struct pin *p)
{
	return pin_base[p->controller] + p->bank;
}

static int
pin_get(const struct pin *p)
{
	return (rd(pin_bank(p), PIN_DAT) >> p->bit) & 1;
}

static void
pin_input(const struct pin *p, int pud)
{
	volatile uint8_t *b = pin_bank(p);

	wr(b, PIN_PUD, (rd(b, PIN_PUD) & ~(0xfu << (4 * p->bit))) | ((uint32_t)pud << (4 * p->bit)));
	wr(b, PIN_CON, rd(b, PIN_CON) & ~(0xfu << (4 * p->bit)));
}

/* an output at that level; the wait only if the level changed (as Android's driver: mif_gpio_set_value) */
static void
pin_out(const struct pin *p, int level, uint32_t wait_ms)
{
	volatile uint8_t *b = pin_bank(p);
	bool was_output = ((rd(b, PIN_CON) >> (4 * p->bit)) & 0xf) == 1;
	int before = pin_get(p);

	wr(b, PIN_DAT, (rd(b, PIN_DAT) & ~(1u << p->bit)) | ((uint32_t)level << p->bit));
	if (!was_output) {
		wr(b, PIN_PUD, rd(b, PIN_PUD) & ~(0xfu << (4 * p->bit)));
		wr(b, PIN_CON, (rd(b, PIN_CON) & ~(0xfu << (4 * p->bit))) | (1u << (4 * p->bit)));
	}
	if ((before != level || !was_output) && wait_ms != 0) {
		sleep_ms(wait_ms);
	}
}

static void
pins_say(const char *when)
{
	static const struct { uint8_t controller; uint16_t bank; const char *name; } banks[] = {
		{ CTL_PERIC0, BANK_GPP8, "gpp8" }, { CTL_PERIC0, BANK_GPP12, "gpp12" }, { CTL_PERIC0, BANK_GPP16, "gpp16" },
		{ CTL_PERIC1, BANK_GPP21, "gpp21" }, { CTL_FAR, BANK_GPA5, "gpa5" },
	};

	for (unsigned i = 0; i < sizeof(banks) / sizeof(banks[0]); i++) {
		volatile uint8_t *b = pin_base[banks[i].controller] + banks[i].bank;

		printf("modem: %u: %s: %s CON 0x%08x DAT 0x%02x PUD 0x%08x\n", step, when, banks[i].name, rd(b, PIN_CON), rd(b, PIN_DAT),
		    rd(b, PIN_PUD));
	}
	printf("modem: %u: %s: to the modem: wake %d, dump %d, AP active %d, CP_WRST_N %d, power %d, NRESET %d, PM_WRST_N %d, PARTIAL_RST_N "
	    "%d; from it: CP_WRST_N %d, PS_HOLD %d, wake %d, active %d\n", step, when, pin_get(&AP2CP_WAKEUP), pin_get(&AP2CP_DUMP_NOTI),
	    pin_get(&AP2CP_AP_ACTIVE), pin_get(&AP2CP_CP_WRST_N), pin_get(&AP2CP_CP_PWR), pin_get(&AP2CP_NRESET), pin_get(&AP2CP_PM_WRST_N),
	    pin_get(&AP2CP_PARTIAL_RST_N), pin_get(&CP2AP_CP_WRST_N), pin_get(&CP2AP_PS_HOLD), pin_get(&CP2AP_WAKEUP),
	    pin_get(&CP2AP_CP_ACTIVE));
}

static void
shared_say(const char *when)
{
	printf("modem: %u: %s: magic 0x%x access %u; FMT tx %u/%u rx %u/%u; RAW tx %u/%u rx %u/%u; caps AP 0x%x CP 0x%x; msg AP 0x%x "
	    "CP 0x%x; status AP 0x%x CP 0x%x; boot indicator 0x%x\n", step, when, rd(ipc, IPC_MAGIC), rd(ipc, IPC_ACCESS),
	    rd(ipc, IPC_FMT_TX_HEAD), rd(ipc, IPC_FMT_TX_TAIL), rd(ipc, IPC_FMT_RX_HEAD), rd(ipc, IPC_FMT_RX_TAIL),
	    rd(ipc, IPC_RAW_TX_HEAD), rd(ipc, IPC_RAW_TX_TAIL), rd(ipc, IPC_RAW_RX_HEAD), rd(ipc, IPC_RAW_RX_TAIL),
	    rd(ipc, IPC_AP_CAP0), rd(ipc, IPC_CP_CAP0), rd(ipc, IPC_AP2CP_MSG), rd(ipc, IPC_CP2AP_MSG), rd(ipc, IPC_AP2CP_STATUS),
	    rd(ipc, IPC_CP2AP_STATUS), rd(ipc, IPC_BOOT_INDICATOR));
	printf("modem: %u: %s: the ROM's page: boot stage 0x%x, error 0x%x, image 0x%x%08x + 0x%x; word 0 0x%x, word 1 0x%x\n", step, when,
	    rd(msi, MSI_BOOT_STAGE), rd(msi, MSI_ERR_REPORT), rd(msi, MSI_IMG_ADDR_HI), rd(msi, MSI_IMG_ADDR_LO), rd(msi, MSI_IMG_SIZE),
	    rd(msi, 0), rd(msi, 4));
}

/* the text the modem's loader leaves in the shared memory (a length, then characters), a line at a time */
static void
boot_log_say(void)
{
	uint32_t length = rd(ipc, IPC_BOOT_LOG);
	char line[160];
	unsigned n = 0;

	if (length == 0 || length > 0x1fb) {
		printf("modem: %u: the modem's boot log: none (length 0x%x)\n", step, length);
		return;
	}
	for (uint32_t i = 0; i < length; i++) {
		char c = (char)ipc[IPC_BOOT_LOG + 4 + i];

		if (c == '\n' || c == '\r' || n == sizeof(line) - 1) {
			line[n] = 0;
			if (n != 0) {
				printf("modem: %u: boot log: %s\n", step, line);
			}
			n = 0;
		}
		if (c >= 0x20 && c < 0x7f) {
			line[n++] = c;
		}
	}
	line[n] = 0;
	if (n != 0) {
		printf("modem: %u: boot log: %s\n", step, line);
	}
}

/* ---- the firmware ---- */

#define FIRMWARE_DIR            "images/default/"
#define NV_DIR                  "/private/var/hakios/modem/"    /* (root's alone; filled on the phone from its own efs, which is only read) */

static char firmware_partition[16] = "modem_b";         /* (boot-arg zmodem_part) */
static uint8_t *rf_config;              /* (unpacked: the partition has it as .gz) */
static uint32_t rf_config_size;

static int
partition_read(__unused void *context, uint64_t offset, uint8_t *dst, uint64_t len)
{
	return hakios_ufs_read_partition(firmware_partition, offset, dst, len, NULL);
}

static struct zuma_modem_file *
partition_open(const char *path)
{
	struct zuma_modem_file *file = kalloc_data(zuma_modem_file_bytes(), Z_WAITOK | Z_ZERO);

	if (file != NULL && zuma_modem_fs_open(partition_read, NULL, path, file) != 0) {
		kfree_data(file, zuma_modem_file_bytes());
		file = NULL;
	}
	if (file == NULL) {
		printf("modem: %u: %s was not found in the partition %s: stopped\n", step, path, firmware_partition);
	}
	return file;
}

static bool
firmware_open(void)
{
	struct zuma_modem_file *file = firmware;

	if (file != NULL) {
		return true;
	}
	if ((file = partition_open(FIRMWARE_DIR "modem.bin")) == NULL) {
		return false;
	}
	if (zuma_modem_file_read(file, 0, toc_raw, TOC_BYTES) != 0 || memcmp(toc_raw, "TOC", 4) != 0) {
		printf("modem: %u: modem.bin does not begin with a table of contents: stopped\n", step);
		kfree_data(file, zuma_modem_file_bytes());
		return false;
	}
	memcpy(toc, toc_raw, sizeof(toc));
	printf("modem: %u: modem.bin: %llu bytes\n", step, zuma_modem_file_size(file));
	/* (as cbd counts: the pieces up to INFO, which describes the build and is not sent) */
	for (toc_count = 0; toc_count < TOC_ENTRIES; toc_count++) {
		struct toc_entry *e = &toc[toc_count];

		e->name[11] = 0;
		if (e->name[0] == 0 || strcmp(e->name, "INFO") == 0 || strcmp(e->name, "OFFSET") == 0) {
			break;
		}
		printf("modem: %u:   %2u %-8s file 0x%08x  to 0x%08x  0x%08x bytes  crc 0x%08x\n", step, toc_count, e->name, e->file_offset,
		    e->load_address, e->size, e->crc);
	}
	if (toc_count != 11 || strcmp(toc[1].name, "BOOT") != 0 || strcmp(toc[2].name, "PSP") != 0 || strcmp(toc[3].name, "MAIN") != 0 ||
	    toc[1].size != BOOT_BL1_SIZE + BOOT_LOADER_SIZE ||
	    (uint64_t)toc[3].file_offset + toc[3].size > zuma_modem_file_size(file)) {
		printf("modem: %u: not the table expected (BOOT of 0x%x bytes, PSP, MAIN, ...: 11 pieces): stopped\n", step,
		    BOOT_BL1_SIZE + BOOT_LOADER_SIZE);
		kfree_data(file, zuma_modem_file_bytes());
		return false;
	}
	firmware = file;
	return true;
}

/*
 * ---- what Google's bootloader said ----
 * Its device tree (and the boot configuration after the RAM disk) hold this phone's hardware revision and the modem's
 * identity numbers; they are gone when Darwin runs, so U-Boot leaves a copy in the modem's own reserved memory
 * (board/samsung/exynos-mobile/exynos-mobile.c): { magic, version, the tree's size, the configuration's size }, the
 * tree at +0x1000, the configuration at +0x1f0000. Taken into ordinary memory once, before the modem uses that place.
 */
#define ABL_COPY_PHYS           0xe9e00000ULL
#define ABL_COPY_SIZE           0x00200000u
#define ABL_COPY_MAGIC          0x42414b48u
#define ABL_TREE_AT             0x1000u
#define ABL_CONFIG_AT           0x1f0000u

static uint8_t *abl_tree, *abl_config;
static uint32_t abl_tree_size, abl_config_size;
static char identity[2][17];            /* the two IMEIs: for root's sysctl alone, never printed */

static uint32_t
be32(const uint8_t *p)
{
	return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}

static bool
abl_take(void)
{
	volatile uint8_t *copy;

	if (abl_tree != NULL) {
		return true;
	}
	if ((copy = map_ram(ABL_COPY_PHYS, ABL_COPY_SIZE)) == NULL) {
		return false;
	}
	abl_tree_size = rd(copy, 8);
	abl_config_size = rd(copy, 12);
	if (rd(copy, 0) != ABL_COPY_MAGIC || abl_tree_size < 40 || abl_tree_size > ABL_CONFIG_AT - ABL_TREE_AT ||
	    abl_config_size > ABL_COPY_SIZE - ABL_CONFIG_AT || (abl_tree = kalloc_data(abl_tree_size, Z_WAITOK)) == NULL) {
		printf("modem: %u: no copy of the bootloader's device tree (0x%08x, %u, %u): needs this image's own U-Boot: stopped\n", step,
		    rd(copy, 0), abl_tree_size, abl_config_size);
		return false;
	}
	shared_get(abl_tree, copy + ABL_TREE_AT, abl_tree_size);
	if (abl_config_size != 0 && (abl_config = kalloc_data(abl_config_size, Z_WAITOK)) != NULL) {
		shared_get(abl_config, copy + ABL_CONFIG_AT, abl_config_size);
	}
	printf("modem: %u: the bootloader's device tree: %u bytes; its boot configuration: %u bytes\n", step, abl_tree_size, abl_config_size);
	return true;
}

/* a property of the node PATH ("/chosen/plat"); NAME NULL: the node's properties listed by name and size alone */
static const uint8_t *
abl_property(const char *path, const char *name, uint32_t *length)
{
	uint32_t at = be32(abl_tree + 8), strings = be32(abl_tree + 12), end = at + be32(abl_tree + 36);
	char here[160] = "";
	size_t lengths[16];
	unsigned depth = 0;

	if (be32(abl_tree) != 0xd00dfeedu || (at & 3) != 0 || at >= abl_tree_size || end > abl_tree_size || end < at || strings >= abl_tree_size) {
		return NULL;
	}
	while (at + 4 <= end) {
		uint32_t token = be32(abl_tree + at);

		at += 4;
		if (token == 1) {               /* a node begins */
			size_t n = strnlen((const char *)abl_tree + at, end - at), was = strlen(here);

			if (n == end - at || depth == 16) {
				return NULL;
			}
			lengths[depth++] = was;
			if (n != 0) {
				strlcat(here, "/", sizeof(here));
				strlcat(here, (const char *)abl_tree + at, sizeof(here));
			}
			at = (at + (uint32_t)n + 4) & ~3u;
		} else if (token == 2) {        /* ... and ends */
			if (depth == 0) {
				return NULL;
			}
			here[lengths[--depth]] = 0;
		} else if (token == 3) {        /* a property */
			uint32_t n, s;

			if (end - at < 8) {
				return NULL;
			}
			n = be32(abl_tree + at);
			s = be32(abl_tree + at + 4);
			at += 8;
			if (n > end - at || s >= abl_tree_size - strings) {
				return NULL;
			}
			if (strcmp(here, path) == 0) {
				const char *its = (const char *)abl_tree + strings + s;
				size_t room = abl_tree_size - strings - s;

				if (strnlen(its, room) == room) {
					return NULL;
				}
				if (name == NULL) {
					printf("modem: %u:   %s/%s: %u bytes\n", step, path, its, n);
				} else if (strcmp(its, name) == 0) {
					*length = n;
					return abl_tree + at;
				}
			}
			at = (at + n + 3) & ~3u;
		} else if (token != 4) {
			return NULL;
		}
	}
	return NULL;
}

/* a number the bootloader left as text or as four bytes */
static uint32_t
abl_number(const char *path, const char *name)
{
	uint32_t n = 0, v = 0;
	const uint8_t *p = abl_property(path, name, &n);

	if (p == NULL || n == 0) {
		return 0;
	}
	if (p[0] < '0' || p[0] > '9') {
		return n == 4 ? be32(p) : 0;
	}
	for (uint32_t i = 0; i < n && p[i] >= '0' && p[i] <= '9'; i++) {
		v = v * 10 + (p[i] - '0');
	}
	return v;
}

/* the hardware revision ("cdt_hwid"): "0x", then 32 digits: these fields, so many digits each */
enum { REV_PLATFORM, REV_PRODUCT, REV_STAGE, REV_MAJOR, REV_MINOR, REV_VARIANT, REV_RF_SKU, REV_MODEM_HW, REV_RF_SUB, REV_RF_CFG, REV_FIELDS };
static uint32_t hardware[REV_FIELDS], rf_id, hw_info;
static bool hardware_known;

static bool
hardware_parse(const uint8_t *text, uint32_t size)
{
	static const uint8_t digits[REV_FIELDS] = { 4, 2, 2, 4, 2, 2, 2, 2, 4, 8 };
	static const char name[] = "androidboot.cdt_hwid";
	uint32_t at;

	for (at = 0; at + sizeof(name) <= size && memcmp(text + at, name, sizeof(name) - 1) != 0; at++) {
	}
	if (at + sizeof(name) > size) {
		return false;
	}
	for (at += sizeof(name) - 1; at < size && (text[at] == ' ' || text[at] == '=' || text[at] == '"'); at++) {
	}
	if (size - at < 34 || text[at] != '0' || (text[at + 1] | 0x20) != 'x') {
		return false;
	}
	at += 2;
	for (unsigned f = 0; f < REV_FIELDS; f++) {
		hardware[f] = 0;
		for (unsigned i = 0; i < digits[f]; i++, at++) {
			uint8_t c = text[at] | 0x20;

			if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) {
				return false;
			}
			hardware[f] = hardware[f] << 4 | (c <= '9' ? c - '0' : c - 'a' + 10u);
		}
	}
	return hardware[REV_PLATFORM] != 0 && hardware[REV_PRODUCT] != 0;
}

/* ... or (as this phone's bootloader has it) each field a number of its own in /chosen/plat */
static bool
hardware_fields(void)
{
	static const struct { uint8_t field; const char *name; } fields[] = {
		{ REV_PLATFORM, "platform" }, { REV_PRODUCT, "product" }, { REV_STAGE, "stage" }, { REV_MAJOR, "major" }, { REV_MINOR, "minor" },
		{ REV_VARIANT, "variant" }, { REV_RF_SKU, "modem_sku" }, { REV_MODEM_HW, "modem_hw" }, { REV_RF_SUB, "rf_sub" },
	};

	for (unsigned i = 0; i < sizeof(fields) / sizeof(fields[0]); i++) {
		uint32_t n = 0;

		if (abl_property("/chosen/plat", fields[i].name, &n) == NULL || n != 4) {
			return false;
		}
		hardware[fields[i].field] = abl_number("/chosen/plat", fields[i].name);
	}
	return hardware[REV_PLATFORM] != 0 && hardware[REV_PRODUCT] != 0;
}

/* hardware_config.json: the radio's configuration file of this revision (and its rfid and hwinfo, for the handover) */
static bool
rf_config_find(char *path, size_t room)
{
	static const char *const keys[] = { "platform", "product", "stage", "major", "minor", "rf_sub", "rf_sku", "rfid", "hwinfo", "modem_hw" };
	enum { K_PLATFORM, K_PRODUCT, K_STAGE, K_MAJOR, K_MINOR, K_RF_SUB, K_RF_SKU, K_RFID, K_HWINFO, K_MODEM_HW, K_COUNT };
	struct zuma_modem_file *file = partition_open(FIRMWARE_DIR "hardware_config.json");
	uint32_t value[K_COUNT] = { 0 }, size;
	const char *config = NULL;
	uint32_t config_length = 0;
	char *text;
	bool found = false;

	if (file == NULL) {
		return false;
	}
	size = (uint32_t)zuma_modem_file_size(file);
	text = size > 0 && size < 0x200000 ? kalloc_data(size, Z_WAITOK) : NULL;
	if (text == NULL || zuma_modem_file_read(file, 0, (uint8_t *)text, size) != 0) {
		goto out;
	}
	for (uint32_t at = 0; at < size && !found;) {
		uint32_t key, key_length, k;

		if (text[at++] != '"') {
			continue;
		}
		for (key = at; at < size && text[at] != '"'; at++) {
		}
		key_length = at - key;
		for (at++; at < size && (text[at] == ' ' || text[at] == ':'); at++) {
		}
		if (at >= size) {
			break;
		}
		if (key_length == 11 && strncmp(text + key, "config_file", 11) == 0 && text[at] == '"') {
			config = text + ++at;
			for (; at < size && text[at] != '"'; at++) {
			}
			config_length = (uint32_t)(text + at - config);
			at++;
			continue;
		}
		for (k = 0; k < K_COUNT && (strlen(keys[k]) != key_length || strncmp(text + key, keys[k], key_length) != 0); k++) {
		}
		if (k == K_COUNT) {
			continue;
		}
		value[k] = 0;
		for (; at < size && text[at] >= '0' && text[at] <= '9'; at++) {
			value[k] = value[k] * 10 + (uint32_t)(text[at] - '0');
		}
		if (k == K_MODEM_HW) {          /* (an entry's last) */
			found = config != NULL && value[K_PLATFORM] == hardware[REV_PLATFORM] && value[K_PRODUCT] == hardware[REV_PRODUCT] &&
			    value[K_STAGE] == hardware[REV_STAGE] && value[K_MAJOR] == hardware[REV_MAJOR] && value[K_MINOR] == hardware[REV_MINOR] &&
			    value[K_RF_SUB] == hardware[REV_RF_SUB] && value[K_RF_SKU] == hardware[REV_RF_SKU] &&
			    value[K_MODEM_HW] == hardware[REV_MODEM_HW];
		}
	}
	if (found) {
		/* (Android's path: its file name is all that counts here) */
		for (uint32_t i = config_length; i > 0; i--) {
			if (config[i - 1] == '/') {
				config += i;
				config_length -= i;
				break;
			}
		}
		snprintf(path, room, FIRMWARE_DIR "%.*s", (int)(config_length < 80 ? config_length : 80), config);
		rf_id = value[K_RFID];
		hw_info = value[K_HWINFO];
	}
out:
	if (text != NULL) {
		kfree_data(text, size);
	}
	kfree_data(file, zuma_modem_file_bytes());
	return found;
}

/* a whole small .gz file of the partition, unpacked by the APFS driver's libdeflate; its sum and length checked */
static uint8_t *
gzip_read(const char *path, uint32_t *size)
{
	struct zuma_modem_file *file = partition_open(path);
	struct libdeflate_decompressor *d = NULL;
	uint8_t *packed = NULL, *data = NULL;
	uint64_t n;
	uint32_t at = 10, length = 0, sum;
	size_t got = 0;
	const char *wrong = NULL;

	if (file == NULL) {
		return NULL;
	}
	n = zuma_modem_file_size(file);
	if (n < 18 || n > 0x1000000 || (packed = kalloc_data(n, Z_WAITOK)) == NULL || zuma_modem_file_read(file, 0, packed, n) != 0) {
		wrong = "not readable";
		goto out;
	}
	if (packed[0] != 0x1f || packed[1] != 0x8b || packed[2] != 8 || (packed[3] & 0xe0) != 0) {
		wrong = "no gzip file";
		goto out;
	}
	if (packed[3] & 4) {                    /* (an extra field, a name, a comment, the header's sum) */
		at += 2 + (packed[10] | (uint32_t)packed[11] << 8);
	}
	for (unsigned flag = 8; flag <= 16; flag <<= 1) {
		if (packed[3] & flag) {
			while (at < n && packed[at] != 0) {
				at++;
			}
			at++;
		}
	}
	at += (packed[3] & 2) ? 2 : 0;
	memcpy(&sum, packed + n - 8, 4);
	memcpy(&length, packed + n - 4, 4);
	if (at + 8 >= n || length == 0 || length > 0x1000000) {
		wrong = "a damaged header";
		goto out;
	}
	if ((data = kalloc_data(length, Z_WAITOK)) == NULL || (d = libdeflate_alloc_decompressor()) == NULL) {
		wrong = "no memory";
		goto out;
	}
	if (libdeflate_deflate_decompress(d, packed + at, (size_t)(n - 8 - at), data, length, &got) != LIBDEFLATE_SUCCESS || got != length ||
	    crc32(0, data, length) != sum) {
		wrong = "damaged";
	}
out:
	if (d != NULL) {
		libdeflate_free_decompressor(d);
	}
	if (wrong != NULL) {
		printf("modem: %u: %s: %s: stopped\n", step, path, wrong);
		if (data != NULL) {
			kfree_data(data, length);
			data = NULL;
		}
	}
	if (packed != NULL) {
		kfree_data(packed, n);
	}
	kfree_data(file, zuma_modem_file_bytes());
	*size = length;
	return data;
}

static bool
rf_config_open(void)
{
	char path[128];
	const struct toc_entry *e = NULL;

	if (rf_config != NULL) {
		return true;
	}
	for (unsigned i = 0; i < toc_count; i++) {
		if (strcmp(toc[i].name, "RF_CFG") == 0) {
			e = &toc[i];
		}
	}
	if (!rf_config_find(path, sizeof(path))) {
		printf("modem: %u: hardware_config.json has no entry for this revision: stopped (the radio's settings are not guessed)\n", step);
		return false;
	}
	strlcat(path, ".gz", sizeof(path));
	if ((rf_config = gzip_read(path, &rf_config_size)) == NULL) {
		return false;
	}
	printf("modem: %u: the radio's configuration: %s, %u bytes unpacked (the table wants 0x%x); rfid %u, hwinfo %u\n", step, path,
	    rf_config_size, e != NULL ? e->size : 0, rf_id, hw_info);
	if (e == NULL || rf_config_size < (uint64_t)e->file_offset + e->size) {
		printf("modem: %u: ... too short for the table: stopped\n", step);
		kfree_data(rf_config, rf_config_size);
		rf_config = NULL;
		return false;
	}
	return true;
}

/* the block the modem's loader reads: who and what this phone is, as cbd fills it (no flag of a test or a wipe set) */
static bool
handover_make(uint8_t block[IPC_HANDOVER_SIZE])
{
	uint32_t n = 0;
	const uint8_t *p;
	char path[128];

	if (!abl_take()) {
		return false;
	}
	if (!hardware_known) {
		p = abl_property("/chosen", "bootargs", &n);
		if (!(p != NULL && hardware_parse(p, n)) && !(abl_config != NULL && hardware_parse(abl_config, abl_config_size)) &&
		    !hardware_fields()) {
			printf("modem: %u: the bootloader did not say the hardware revision; what it left:\n", step);
			(void)abl_property("/chosen", NULL, &n);
			(void)abl_property("/chosen/plat", NULL, &n);
			(void)abl_property("/chosen/config", NULL, &n);
			return false;
		}
		hardware_known = true;
		printf("modem: %u: the hardware: platform %u, product %u, stage %u, revision %u.%u, variant %u, RF SKU %u, modem %u, RF sub %u\n",
		    step, hardware[REV_PLATFORM], hardware[REV_PRODUCT], hardware[REV_STAGE], hardware[REV_MAJOR], hardware[REV_MINOR],
		    hardware[REV_VARIANT], hardware[REV_RF_SKU], hardware[REV_MODEM_HW], hardware[REV_RF_SUB]);
	}
	if (!rf_config_find(path, sizeof(path))) {
		printf("modem: %u: hardware_config.json has no entry for this revision: stopped\n", step);
		return false;
	}
	/* (cbd: the file's value, the bootloader's where the file has none; this phone's bootloader says 0, not set) */
	if (abl_number("/chosen/plat", "rfid") != 0 && abl_number("/chosen/plat", "rfid") != rf_id) {
		printf("modem: %u: the bootloader's rfid is %u, hardware_config.json's %u: stopped (not the same radio)\n", step,
		    abl_number("/chosen/plat", "rfid"), rf_id);
		return false;
	}
	bzero(block, IPC_HANDOVER_SIZE);
	{
		const struct { uint8_t at; uint32_t value; } words[] = {
			{ 0, 1 }, { 4, hardware[REV_PLATFORM] }, { 8, hw_info }, { 12, hardware[REV_MAJOR] }, { 16, hardware[REV_MINOR] },
			{ 20, hardware[REV_RF_SKU] }, { 24, hardware[REV_MODEM_HW] }, { 36, abl_number("/chosen/config", "modem_flag") },
			{ 40, hardware[REV_RF_SUB] }, { 44, rf_id }, { 48, hardware[REV_PRODUCT] }, { 52, hardware[REV_STAGE] },
			{ 56, hardware[REV_VARIANT] },
		};

		for (unsigned i = 0; i < sizeof(words) / sizeof(words[0]); i++) {
			memcpy(block + words[i].at, &words[i].value, 4);
		}
	}
	for (unsigned i = 0; i < 2; i++) {
		p = abl_property("/chosen/config", i == 0 ? "imei1" : "imei2", &n);
		if (p == NULL || n == 0) {
			printf("modem: %u: the bootloader gave no identity number %u\n", step, i + 1);
			continue;
		}
		memcpy(block + 64 + 16 * i, p, n < 16 ? n : 16);
		memcpy(identity[i], p, n < 16 ? n : 16);
		printf("modem: %u: identity number %u: given by the bootloader (not shown)\n", step, i + 1);
	}
	return true;
}

/* one of the modem's own files, as they are in this phone's efs, from NV_DIR; the caller wipes and frees it */
static uint8_t *
nv_file(const char *name, uint64_t least, uint64_t *size)
{
	vfs_context_t context = vfs_context_kernel();
	vnode_t vnode = NULLVP;
	struct vnode_attr attributes;
	uint8_t *data = NULL;
	char path[96];
	int left = 0, error = ENOENT;

	snprintf(path, sizeof(path), NV_DIR "%s", name);
	if (rootvnode != NULLVP && (error = vnode_lookup(path, 0, &vnode, context)) == 0) {
		VATTR_INIT(&attributes);
		VATTR_WANTED(&attributes, va_data_size);
		error = vnode_getattr(vnode, &attributes, context);
		if (error == 0 && (attributes.va_data_size < least || attributes.va_data_size > 0x400000)) {
			error = EINVAL;
		}
		if (error == 0 && (data = kalloc_data(attributes.va_data_size, Z_WAITOK)) == NULL) {
			error = ENOMEM;
		}
		if (error == 0) {
			error = vn_rdwr(UIO_READ, vnode, (caddr_t)data, (int)attributes.va_data_size, 0, UIO_SYSSPACE, 0,
			    vfs_context_ucred(context), &left, vfs_context_proc(context));
			if (error != 0 || left != 0) {
				kfree_data(data, attributes.va_data_size);
				data = NULL;
				error = error != 0 ? error : EIO;
			}
		}
		vnode_put(vnode);
	}
	if (data == NULL) {
		printf("modem: %u: %s: not readable or too short (error %d, %llu bytes wanted): stopped\n", step, path, error, least);
		return NULL;
	}
	*size = attributes.va_data_size;
	return data;
}

/*
 * (12-21) the modem's own saves, kept: written to NV_DIR "nvsave_<id>.bin" -- new files of ours, beside the efs copies,
 * which stay as they are (efs itself is never written). Android's rfsd keeps these; we threw them away every boot.
 */
static int
nv_save_file(uint32_t id, const uint8_t *data, uint32_t len)
{
	vfs_context_t context = vfs_context_kernel();
	vnode_t vnode = NULLVP;
	char path[96];
	int left = 0, error;

	if (rootvnode == NULLVP) {
		return ENOENT;
	}
	snprintf(path, sizeof(path), NV_DIR "nvsave_%u.bin", id);
	error = vnode_open(path, O_CREAT | O_TRUNC | FWRITE | O_NOFOLLOW, 0600, 0, &vnode, context);
	if (error != 0) {
		return error;
	}
	error = vn_rdwr(UIO_WRITE, vnode, (caddr_t)(uintptr_t)data, (int)len, 0, UIO_SYSSPACE, IO_SYNC, vfs_context_ucred(context), &left,
	    vfs_context_proc(context));
	(void)vnode_close(vnode, FWRITE, context);
	return error != 0 ? error : left != 0 ? EIO : 0;
}

/* (looked for before the modem is touched, so that it is not left half started) */
static bool
nv_files_there(void)
{
	static const char *const names[] = { "nv_normal.bin", "nv_protected.bin", "replay_region.bin" };

	for (unsigned i = 0; i < 3; i++) {
		uint64_t size = 0;
		uint8_t *file = nv_file(names[i], 0x80000, &size);

		if (file == NULL) {
			return false;
		}
		bzero(file, (size_t)size);
		kfree_data(file, size);
	}
	printf("modem: %u: the modem's own three files are there\n", step);
	return true;
}

/* ---- the queues ---- */

struct queue { uint32_t head, tail, buffer, size; const char *name; };
static const struct queue RAW_TX = { IPC_RAW_TX_HEAD, IPC_RAW_TX_TAIL, IPC_RAW_TX_BUF, IPC_RAW_TX_SIZE, "RAW tx" },
    RAW_RX = { IPC_RAW_RX_HEAD, IPC_RAW_RX_TAIL, IPC_RAW_RX_BUF, IPC_RAW_RX_SIZE, "RAW rx" },
    FMT_TX = { IPC_FMT_TX_HEAD, IPC_FMT_TX_TAIL, IPC_FMT_TX_BUF, IPC_FMT_TX_SIZE, "FMT tx" },
    FMT_RX = { IPC_FMT_RX_HEAD, IPC_FMT_RX_TAIL, IPC_FMT_RX_BUF, IPC_FMT_RX_SIZE, "FMT rx" };

/* Bytes into a queue we fill (we move the head, the modem the tail); false if they do not fit within wait_ms. */
static bool
queue_put(const struct queue *q, const uint8_t *data, uint32_t len, uint32_t wait_ms)
{
	uint64_t until = now_ms() + wait_ms;

	for (;;) {
		uint32_t head = rd(ipc, q->head), tail = rd(ipc, q->tail);
		uint32_t room = head < tail ? tail - head - 1 : q->size + tail - head - 1;

		if (head >= q->size || tail >= q->size) {
			printf("modem: %u: %s: head %u, tail %u past its %u bytes\n", step, q->name, head, tail, q->size);
			return false;
		}
		if (room >= len) {
			uint32_t first = q->size - head < len ? q->size - head : len;

			shared_put(ipc + q->buffer + head, data, first);
			shared_put(ipc + q->buffer, data + first, len - first);
			wr(ipc, q->head, (head + len) % q->size);
			return true;
		}
		if (now_ms() > until) {
			printf("modem: %u: %s: no room for %u bytes in %u ms (head %u, tail %u)\n", step, q->name, len, wait_ms, head, tail);
			return false;
		}
		delay(100);
	}
}

static uint32_t
queue_used(const struct queue *q)
{
	uint32_t head = rd(ipc, q->head), tail = rd(ipc, q->tail);

	if (head >= q->size || tail >= q->size) {
		return 0;
	}
	return head >= tail ? head - tail : q->size - tail + head;
}

static void
queue_peek(const struct queue *q, uint32_t at, uint8_t *dst, uint32_t len)
{
	uint32_t tail = (rd(ipc, q->tail) + at) % q->size, first = q->size - tail < len ? q->size - tail : len;

	shared_get(dst, ipc + q->buffer + tail, first);
	shared_get(dst + first, ipc + q->buffer, len - first);
}

/*
 * One frame out of a queue the modem fills: its channel, its payload (up to room bytes kept) and the payload's whole
 * length. 0: nothing whole is there; -1: what is there is not a frame (the queue is then emptied).
 */
static int
frame_take(const struct queue *q, uint8_t *channel, uint8_t *payload, uint32_t room, uint32_t *length, uint16_t *config)
{
	uint8_t header[FRAME_HEADER];
	uint32_t used = queue_used(q), total, len;

	if (used < FRAME_HEADER) {
		return 0;
	}
	queue_peek(q, 0, header, sizeof(header));
	len = header[6] | header[7] << 8;
	total = (len + 7) & ~7u;
	if ((header[0] | header[1] << 8) != FRAME_SYNC || len < FRAME_HEADER) {
		printf("modem: %u: %s: not a frame at its tail (%02x %02x %02x %02x %02x %02x %02x %02x, %u bytes there): emptied\n", step,
		    q->name, header[0], header[1], header[2], header[3], header[4], header[5], header[6], header[7], used);
		wr(ipc, q->tail, rd(ipc, q->head));
		return -1;
	}
	if (used < total) {
		return 0;
	}
	*channel = header[8];
	*length = len - FRAME_HEADER;
	if (config != NULL) {
		*config = (uint16_t)(header[4] | header[5] << 8);
	}
	queue_peek(q, FRAME_HEADER, payload, *length < room ? *length : room);
	wr(ipc, q->tail, (rd(ipc, q->tail) + total) % q->size);
	return 1;
}

/* A frame into a queue: the header, the payload (two pieces: a command's head and its data), the padding. */
static bool
frame_put(const struct queue *q, uint8_t channel, const uint8_t *head, uint32_t head_len, const uint8_t *data, uint32_t data_len)
{
	static uint8_t *frame;
	uint32_t len = FRAME_HEADER + head_len + data_len, total = (len + 7) & ~7u;

	if (frame == NULL && (frame = kalloc_data(FRAME_HEADER + 16 + DOWNLOAD_CHUNK + 8, Z_WAITOK | Z_ZERO)) == NULL) {
		return false;
	}
	if (len > 0xffff || head_len > 16 || data_len > DOWNLOAD_CHUNK) {
		return false;
	}
	frame_count++;
	channel_count[channel]++;
	frame[0] = FRAME_SYNC & 0xff;
	frame[1] = FRAME_SYNC >> 8;
	frame[2] = (uint8_t)frame_count;
	frame[3] = (uint8_t)(frame_count >> 8);
	frame[4] = FRAME_SINGLE & 0xff;
	frame[5] = FRAME_SINGLE >> 8;
	frame[6] = (uint8_t)len;
	frame[7] = (uint8_t)(len >> 8);
	frame[8] = channel;
	frame[9] = channel_count[channel];
	frame[10] = frame[11] = 0;
	memcpy(frame + FRAME_HEADER, head, head_len);
	if (data_len != 0) {
		memcpy(frame + FRAME_HEADER + head_len, data, data_len);
	}
	memset(frame + len, 0, total - len);
	return queue_put(q, frame, total, 3000);
}

static bool link_up, doorbell_owed;
static unsigned link_sleeps, link_wakes;

static void
ring(uint32_t value)
{
	wr(doorbell, 0, value);
	(void)rd(doorbell, 0);
}

/*
 * A word for the modem and the doorbell that makes it look. With the link asleep (step 9) the doorbell is owed: our
 * wake pin goes up, the modem answers with its own, the link comes up and the doorbell is rung then (link_follow).
 */
static void
message(uint32_t word)
{
	wr(ipc, IPC_AP2CP_MSG, word);
	if (link_up) {
		ring(DOORBELL_MSG);
	} else {
		doorbell_owed = true;
		pin_out(&AP2CP_WAKEUP, 1, 0);
	}
}

/* ---- the download ---- */

/*
 * One command of the download and its answer: 4 bytes on the boot channel, byte 1's low nibble the same and its high
 * nibble 0xc. The loader is not told with a doorbell (Android's driver sends none here): it watches the queue.
 */
static bool
download_command(const uint8_t *head, uint32_t head_len, const uint8_t *data, uint32_t data_len, uint32_t wait_ms)
{
	uint64_t until = now_ms() + wait_ms;
	uint8_t channel = 0, answer[16];
	uint32_t length = 0;

	if (!frame_put(&RAW_TX, CH_BOOT, head, head_len, data, data_len)) {
		printf("modem: %u: command %02x %02x: not sent\n", step, head[0], head[1]);
		return false;
	}
	for (unsigned spins = 0;; spins++) {
		int r = frame_take(&RAW_RX, &channel, answer, sizeof(answer), &length, NULL);

		(void)zuma_pcie0_msi_take();
		if (r < 0) {
			return false;
		}
		if (r > 0) {
			if (channel == CH_BOOT && length >= 2 && (answer[1] & 0xf0) == 0xc0 && (answer[1] & 0x0f) == (head[1] & 0x0f) &&
			    (answer[0] & 0xf0) == (head[0] & 0xf0)) {
				return true;
			}
			printf("modem: %u: command %02x %02x %02x %02x: answered on channel %u with %u bytes: %02x %02x %02x %02x\n", step, head[0],
			    head[1], head[2], head[3], channel, length, answer[0], answer[1], answer[2], answer[3]);
			return false;
		}
		if (now_ms() > until) {
			printf("modem: %u: command %02x %02x %02x %02x (+%u bytes): no answer in %u ms (RAW tx %u/%u, rx %u/%u; msg 0x%x; boot "
			    "stage 0x%x)\n", step, head[0], head[1], head[2], head[3], data_len, wait_ms, rd(ipc, IPC_RAW_TX_HEAD),
			    rd(ipc, IPC_RAW_TX_TAIL), rd(ipc, IPC_RAW_RX_HEAD), rd(ipc, IPC_RAW_RX_TAIL), rd(ipc, IPC_CP2AP_MSG),
			    rd(msi, MSI_BOOT_STAGE));
			return false;
		}
		if (spins < 2000) {
			delay(20);
		} else {
			sleep_ms(1);
		}
	}
}

static bool
download_simple(uint8_t code, uint8_t kind, uint32_t wait_ms)
{
	const uint8_t head[4] = { code, kind, 0, 0 };

	return download_command(head, sizeof(head), NULL, 0, wait_ms);
}

/* a piece of a stage: sb a1, the bytes after this word, the stage's size, the piece's offset, the piece */
static bool
download_piece(unsigned stage, uint32_t total, uint32_t offset, const uint8_t *data, uint32_t len)
{
	uint8_t head[12] = { (uint8_t)(stage << 4 | 0xb), 0xa1, (uint8_t)(len + 8), (uint8_t)((len + 8) >> 8) };

	memcpy(head + 4, &total, 4);
	memcpy(head + 8, &offset, 4);
	return download_command(head, sizeof(head), data, len, 5000);
}

static bool
download(void)
{
	uint8_t *chunk = kalloc_data(DOWNLOAD_CHUNK, Z_WAITOK);
	uint64_t t0 = now_ms();
	bool ok = false;

	if (chunk == NULL) {
		return false;
	}
	if (!download_simple(0x10, 0xa1, 5000) || !download_piece(1, TOC_BYTES, 0, toc_raw, TOC_BYTES) || !download_simple(0x1d, 0xa1, 5000)) {
		goto out;
	}
	printf("modem: %u: the table of contents is with the loader (%llu ms)\n", step, now_ms() - t0);
	for (unsigned stage = 2; stage < toc_count; stage++) {
		const struct toc_entry *e = &toc[stage];
		const char *nv_name = strcmp(e->name, "NV_NORM") == 0 ? "nv_normal.bin" : strcmp(e->name, "NV_PROT") == 0 ? "nv_protected.bin" :
		    strcmp(e->name, "REPLAY") == 0 ? "replay_region.bin" : NULL;
		uint8_t *file = NULL;
		uint64_t file_size = 0, t1 = now_ms();

		if (nv_name != NULL && (file = nv_file(nv_name, e->size, &file_size)) == NULL) {
			goto out;
		}
		ok = false;
		if (!download_simple((uint8_t)(stage << 4), 0xa1, 5000)) {
			goto stage_out;
		}
		for (uint32_t offset = 0; offset < e->size;) {
			uint32_t len = e->size - offset < DOWNLOAD_CHUNK ? e->size - offset : DOWNLOAD_CHUNK;

			if (file != NULL) {
				memcpy(chunk, file + offset, len);
			} else if (strcmp(e->name, "RF_CFG") == 0) {
				memcpy(chunk, rf_config + e->file_offset + offset, len);
			} else if (zuma_modem_file_read(firmware, (uint64_t)e->file_offset + offset, chunk, len) != 0) {
				printf("modem: %u: %s: its file could not be read at 0x%x: stopped\n", step, e->name, e->file_offset + offset);
				goto stage_out;
			}
			if (!download_piece(stage, e->size, offset, chunk, len)) {
				printf("modem: %u: %s: stopped at 0x%x of 0x%x\n", step, e->name, offset, e->size);
				goto stage_out;
			}
			offset += len;
		}
		if (strcmp(e->name, "MAIN") == 0) {
			uint8_t head[8] = { (uint8_t)(stage << 4 | 1), 0xa3, 0, 0 };

			memcpy(head + 4, &e->crc, 4);
			if (!download_command(head, sizeof(head), NULL, 0, 10000)) {
				goto stage_out;
			}
		}
		ok = download_simple((uint8_t)(stage << 4 | 0xd), 0xa1, 10000);
stage_out:
		if (file != NULL) {
			bzero(file, (size_t)file_size);         /* (this phone's identity and calibration: not left about) */
			kfree_data(file, file_size);
		}
		if (!ok) {
			goto out;
		}
		printf("modem: %u: %-8s 0x%08x bytes sent in %llu ms\n", step, e->name, e->size, now_ms() - t1);
	}
	ok = download_simple(0x00, 0xa4, 5000);
	printf("modem: %u: the download %s (%llu ms)\n", step, ok ? "is done, the loader told to run it" : "was not finished", now_ms() - t0);
out:
	kfree_data(chunk, DOWNLOAD_CHUNK);
	return ok;
}

/* ---- the sequence ---- */

/* the queues emptied, the magic that says "ready": Android's init_legacy_link */
static bool
queues_reset(void)
{
	wr(ipc, IPC_MAGIC, 0);
	wr(ipc, IPC_ACCESS, 0);
	for (uint32_t o = IPC_FMT_TX_HEAD; o <= IPC_RAW_RX_TAIL; o += 4) {
		wr(ipc, o, 0);
	}
	wr(ipc, IPC_MAGIC, MAGIC_IPC);
	wr(ipc, IPC_ACCESS, 1);
	return rd(ipc, IPC_MAGIC) == MAGIC_IPC && rd(ipc, IPC_ACCESS) == 1;
}

/*
 * (12-22) the modem's BARs: sized at the first link (memory decoding off meanwhile) and said. The AoC maps CPU
 * 0x40000000 and 0x40400000 (512 KB each) for its "PCIe Modem Configuration": Linux's PCI core lays the BARs out
 * largest first, each aligned to its size, from the window's start. Boot-arg modem_bars=1 does the same (else BAR0
 * alone at the start, as before). The doorbell follows BAR0.
 */
extern uint32_t zuma_pcie0_mem_size;
static unsigned modem_bars = 1;        /* (12-22: default on: call audio works with it) */
static bool bars_sized;
static uint64_t ep_bar_size[6];
static uint32_t ep_bar_off[6];
static bool ep_bar_64[6], ep_bar_set[6];

static void
endpoint_bars_size(void)
{
	uint32_t cmd = zuma_pcie0_ep_read(0x04);

	bars_sized = true;
	PE_parse_boot_argn("modem_bars", &modem_bars, sizeof(modem_bars));
	zuma_pcie0_ep_write(0x04, cmd & ~0x3u);
	for (unsigned i = 0; i < 6; i++) {
		uint32_t r = 0x10 + 4 * i, old = zuma_pcie0_ep_read(r), v;

		zuma_pcie0_ep_write(r, 0xffffffffu);
		v = zuma_pcie0_ep_read(r);
		zuma_pcie0_ep_write(r, old);
		if (v == 0 || (v & 1) != 0) {
			printf("modem: BAR%u: 0x%08x (none or I/O)\n", i, v);
			continue;
		}
		if (((v >> 1) & 3) == 2 && i < 5) {
			uint32_t old_hi = zuma_pcie0_ep_read(r + 4), hi;

			zuma_pcie0_ep_write(r + 4, 0xffffffffu);
			hi = zuma_pcie0_ep_read(r + 4);
			zuma_pcie0_ep_write(r + 4, old_hi);
			ep_bar_size[i] = ~(((uint64_t)hi << 32) | (v & ~0xfu)) + 1;
			ep_bar_64[i] = true;
		} else {
			ep_bar_size[i] = (uint32_t)(~(v & ~0xfu) + 1);
		}
		printf("modem: BAR%u: 0x%08x: %llu KB%s%s\n", i, v, ep_bar_size[i] / 1024, ep_bar_64[i] ? ", 64-bit" : "",
		    (v & 8) ? ", prefetchable" : "");
		if (ep_bar_64[i]) {
			i++;
		}
	}
	zuma_pcie0_ep_write(0x04, cmd);
	if (modem_bars) {
		uint32_t off = 0;

		for (;;) {
			int best = -1;

			for (unsigned i = 0; i < 6; i++) {
				if (ep_bar_size[i] != 0 && !ep_bar_set[i] && (best < 0 || ep_bar_size[i] > ep_bar_size[best])) {
					best = (int)i;
				}
			}
			if (best < 0) {
				break;
			}
			ep_bar_set[best] = true;
			off = (uint32_t)((off + ep_bar_size[best] - 1) & ~(ep_bar_size[best] - 1));
			if (off + ep_bar_size[best] > zuma_pcie0_mem_size) {
				printf("modem: BAR%d (%llu KB) does not fit the window: left out\n", best, ep_bar_size[best] / 1024);
				ep_bar_size[best] = 0;
				continue;
			}
			ep_bar_off[best] = off;
			printf("modem: BAR%d at bus 0x%x (CPU 0x%x)\n", best, EP_BAR0_BUS + off, 0x40000000u + off);
			off += (uint32_t)ep_bar_size[best];
		}
	}
}

/* the modem's configuration space after a link came up: its BAR0 where the window is, memory and mastering, its MSIs */
static bool
endpoint_setup(bool first)
{
	uint32_t id = zuma_pcie0_ep_read(0x00);

	if ((id & 0xffff) != EP_VENDOR_SAMSUNG) {
		printf("modem: %u: the endpoint's identity reads 0x%08x, not Samsung's (0x144d): stopped\n", step, id);
		return false;
	}
	if (!first && ep_pm_cap != 0) {
		zuma_pcie0_ep_write(ep_pm_cap + 4, zuma_pcie0_ep_read(ep_pm_cap + 4) & ~0x3u);       /* D0 */
		sleep_ms(10);
	}
	if (first && !bars_sized) {
		endpoint_bars_size();
	}
	if (modem_bars && ep_bar_size[0] != 0) {
		for (unsigned i = 0; i < 6; i++) {
			if (ep_bar_size[i] != 0) {
				zuma_pcie0_ep_write(0x10 + 4 * i, EP_BAR0_BUS + ep_bar_off[i]);
				if (ep_bar_64[i]) {
					zuma_pcie0_ep_write(0x14 + 4 * i, 0);
				}
			}
		}
	} else {
		zuma_pcie0_ep_write(0x10, EP_BAR0_BUS);         /* (kept there at every start of the link, as Linux restores it) */
		zuma_pcie0_ep_write(0x14, 0);
	}
	zuma_pcie0_ep_write(0x04, (zuma_pcie0_ep_read(0x04) & 0xffff0000u) | 0x6);
	if (first) {
		/* the MSI capability: where its writes go (the reserved page: the root complex catches them), four vectors, on */
		uint32_t control = zuma_pcie0_ep_read(EP_MSI_CAP);
		bool wide = (control & (1u << 23)) != 0;

		zuma_pcie0_ep_write(EP_MSI_CAP + 4, (uint32_t)MSI_PHYS);
		if (wide) {
			zuma_pcie0_ep_write(EP_MSI_CAP + 8, 0);
		}
		zuma_pcie0_ep_write(EP_MSI_CAP + (wide ? 12 : 8), 4);       /* data 4: its four vectors are 4 to 7 of group 0, as Android's */
		zuma_pcie0_ep_write(EP_MSI_CAP, (control & ~(7u << 20)) | (2u << 20) | (1u << 16));
		for (unsigned i = 0; i < 4; i++) {
			ep_saved_msi[i] = zuma_pcie0_ep_read(EP_MSI_CAP + 4 * i);
		}
		printf("modem: %u: the endpoint %04x:%04x, class 0x%06x; BAR0 0x%08x; command 0x%04x; MSI capability %08x %08x %08x %08x\n",
		    step, id & 0xffff, id >> 16, zuma_pcie0_ep_read(0x08) >> 8, zuma_pcie0_ep_read(0x10), zuma_pcie0_ep_read(0x04) & 0xffff,
		    zuma_pcie0_ep_read(EP_MSI_CAP), zuma_pcie0_ep_read(EP_MSI_CAP + 4), zuma_pcie0_ep_read(EP_MSI_CAP + 8),
		    zuma_pcie0_ep_read(EP_MSI_CAP + 12));
	} else {
		for (unsigned i = 1; i < 4; i++) {
			zuma_pcie0_ep_write(EP_MSI_CAP + 4 * i, ep_saved_msi[i]);
		}
		zuma_pcie0_ep_write(EP_MSI_CAP, ep_saved_msi[0]);
		printf("modem: %u: the endpoint %04x:%04x again; BAR0 0x%08x; command 0x%04x; MSI %08x\n", step, id & 0xffff, id >> 16,
		    zuma_pcie0_ep_read(0x10), zuma_pcie0_ep_read(0x04) & 0xffff, zuma_pcie0_ep_read(EP_MSI_CAP));
	}
	if (first) {
		/* its power-management capability, for D3hot before the link sleeps */
		for (uint32_t at = zuma_pcie0_ep_read(0x34) & 0xfc, n = 0; at >= 0x40 && n < 16; n++) {
			uint32_t cap = zuma_pcie0_ep_read(at);

			if ((cap & 0xff) == 0x01) {
				ep_pm_cap = at;
				break;
			}
			at = (cap >> 8) & 0xfc;
		}
	}
	if (doorbell == NULL) {
		doorbell = zuma_pcie0_window((modem_bars ? ep_bar_off[0] : 0) + DOORBELL_OFFSET, 0x1000);
	}
	link_up = doorbell != NULL;
	return link_up;
}

/*
 * Interrupts for step 9, so that it need not look 200 times a second: the modem's MSIs (group 0 of the root complex,
 * a level that stays until the status is cleared: masked here, the thread clears it and lets it in again) and the two
 * pins the modem speaks with -- its wake pin and its "active" pin, both edges, through the alive pin controller's
 * interrupt registers. Each only wakes the thread. A line that fires without end (a wrong register here) is masked
 * for good and said, and the thread goes on by the clock as before.
 */
static volatile uint32_t irq_event, irq_msi_masked, irq_count[3], irq_storm;
static bool irq_on, irq_attached;

/*
 * (12-22) the bus monitor's (ITMON) error lines, from the SoC tree's exynos-itmon node: SPIs 0x26b 0x270 0x274 0x278
 * 0x254 0x26c 0x271 0x275 0x279 0x255 (level). Log only: no ITMON register is read; a line that fires is masked for
 * good and said by the thread (is the modem's write into the AoC's voice window refused?). Boot-arg modem_itmon=0: off.
 */
static const uint32_t itmon_spi[10] = { 0x26b, 0x270, 0x274, 0x278, 0x254, 0x26c, 0x271, 0x275, 0x279, 0x255 };
static volatile uint32_t itmon_hit[10];
static volatile uint64_t itmon_when[10];
static uint32_t itmon_said[10];
static unsigned itmon_on = 1;
static bool itmon_attached;

static void
itmon_interrupt(void *context, uint32_t intid)
{
	unsigned i = (unsigned)(uintptr_t)context;

	gic_v3_spi_mask(intid);
	if (i < 10) {
		itmon_hit[i]++;
		itmon_when[i] = mach_absolute_time();
	}
	irq_event = 1;
	thread_wakeup((event_t)&irq_event);
}

static void
modem_interrupt(void *context, uint32_t intid)
{
	unsigned which = (unsigned)(uintptr_t)context;

	if (which == 0) {
		gic_v3_spi_mask(intid);         /* (until the thread has cleared the status) */
		irq_msi_masked = 1;
	} else {
		wr(pin_base[CTL_FAR], EINT_PEND_GPA5, 1u << (which == 1 ? WAKE_BIT : ACTIVE_BIT));
	}
	if (++irq_count[which] > 20000 && !irq_storm && which != 0) {
		gic_v3_spi_mask(intid);
		irq_storm = 1 + which;
	}
	irq_event = 1;
	thread_wakeup((event_t)&irq_event);
}

static void
interrupts_on(void)
{
	volatile uint8_t *far = pin_base[CTL_FAR], *b5 = far + BANK_GPA5;
	const uint32_t both = 1u << WAKE_BIT | 1u << ACTIVE_BIT, four = 0xfu << (4 * WAKE_BIT) | 0xfu << (4 * ACTIVE_BIT);

	/* the two pins as interrupt inputs (their level still reads in DAT), both edges, nothing waiting, let in */
	wr(far, EINT_MASK_GPA5, rd(far, EINT_MASK_GPA5) | both);
	wr(b5, PIN_CON, rd(b5, PIN_CON) | four);
	wr(far, EINT_CON_GPA5, (rd(far, EINT_CON_GPA5) & ~four) | 4u << (4 * WAKE_BIT) | 4u << (4 * ACTIVE_BIT));
	wr(far, EINT_PEND_GPA5, both);
	if (!irq_attached && (gic_v3_spi_attach(INTID_MSI0, false, modem_interrupt, (void *)0) != KERN_SUCCESS ||
	    gic_v3_spi_attach(INTID_CP2AP_WAKEUP, false, modem_interrupt, (void *)1) != KERN_SUCCESS ||
	    gic_v3_spi_attach(INTID_CP2AP_ACTIVE, false, modem_interrupt, (void *)2) != KERN_SUCCESS)) {
		printf("modem: %u: the interrupts could not be attached: by the clock\n", step);
		return;
	}
	irq_attached = true;
	if (!itmon_attached) {
		PE_parse_boot_argn("modem_itmon", &itmon_on, sizeof(itmon_on));
		itmon_attached = true;
		for (unsigned i = 0; itmon_on && i < 10; i++) {
			if (gic_v3_spi_attach(itmon_spi[i] + 32, false, itmon_interrupt, (void *)(uintptr_t)i) != KERN_SUCCESS) {
				printf("modem: ITMON: SPI 0x%x could not be attached\n", itmon_spi[i]);
			}
		}
		if (itmon_on) {
			printf("modem: ITMON: watching the bus monitor's 10 error lines (log only)\n");
		}
	}
	wr(far, EINT_MASK_GPA5, rd(far, EINT_MASK_GPA5) & ~both);
	irq_on = true;
	printf("modem: %u: interrupts: the MSIs (%u), the modem's wake pin (%u) and active pin (%u); gpa5 CON 0x%08x\n",
	    step, INTID_MSI0, INTID_CP2AP_WAKEUP, INTID_CP2AP_ACTIVE, rd(b5, PIN_CON));
}

/* the thread's wait in step 9: until an interrupt, or ms at most (without interrupts: 5 ms as before) */
static void
stay_wait(uint32_t ms)
{
	if (!irq_on || irq_storm) {
		sleep_ms(5);
		return;
	}
	assert_wait_timeout((event_t)&irq_event, THREAD_UNINT, ms, NSEC_PER_MSEC);
	if (irq_event) {
		clear_wait(current_thread(), THREAD_AWAKENED);
	} else {
		thread_block(THREAD_CONTINUE_NULL);
	}
	irq_event = 0;
}

/*
 * The link's sleep, as Android's driver keeps it: the modem's wake pin low says the link may go; with nothing of
 * ours waiting in the queues it is taken down (the modem to D3hot, mastering off, PME_Turn_Off) and our wake pin
 * dropped. The modem's wake pin high -- by itself, or answering ours -- brings it up again at Gen3, the modem's
 * configuration put back, the "link ack" doorbell rung and then the one that was owed.
 */
static uint64_t talked_at;
/*
 * (12-19) WITH THE LINK AWAKE NOTHING COMES LATE (0 of 152 answers, where the sleeping link had 4 of 156 lie 2 to 4 s).
 * So it stays up while the radio is on with a card that is ready -- calls and messages --, and HOLD_MS after anything
 * asked or told on the RIL's channels (the quiet modem's own question left out), and sleeps otherwise: no card, or the
 * radio off. It costs some 115 mA (modem_hold=0: never held).
 */
#define HOLD_MS         20000
SYSCTL_DECL(_kern_hakios);
static int cellular_sim;                 /* (below: 5 is a card that is ready) */
static uint64_t ril_at;
static unsigned int link_hold;            /* (off: the modem's questions answered, nothing comes late with the link asleep: 0 of 189) */
SYSCTL_UINT(_kern_hakios, OID_AUTO, modem_hold, CTLFLAG_RW | CTLFLAG_LOCKED, &link_hold, 0, "1: the link stays up while a card is in use and 20 s after a word");

static bool
link_held(void)
{
	return link_hold != 0 && ((radio_on != 0 && cellular_sim == 5) || (ril_at != 0 && now_ms() - ril_at < HOLD_MS));
}
static unsigned int talk_ms = 0, poke_ms = 3000;
static volatile unsigned in_call;        /* (12-21) the link kept up for a call's audio (AoC: "Unknown codec type (0xffffffff)") */

static void
link_follow(void)
{
	static uint64_t idle_since;
	int cp_wake = pin_get(&CP2AP_WAKEUP);

	if (link_up) {
		bool idle = cp_wake == 0 && !in_call && !doorbell_owed && !link_held() && now_ms() - talked_at >= talk_ms && rd(ipc, IPC_FMT_TX_HEAD) == rd(ipc, IPC_FMT_TX_TAIL) &&
		    rd(ipc, IPC_RAW_TX_HEAD) == rd(ipc, IPC_RAW_TX_TAIL) && queue_used(&FMT_RX) == 0 && queue_used(&RAW_RX) == 0;

		if (!idle) {
			idle_since = 0;
		} else if (idle_since == 0 && talk_ms != 0) {
			idle_since = now_ms();
		} else if (talk_ms == 0 || now_ms() - idle_since >= 30) {
			idle_since = 0;
			link_up = false;
			zuma_pcie0_ep_write(0x04, zuma_pcie0_ep_read(0x04) & ~0x4u);
			if (ep_pm_cap != 0) {
				zuma_pcie0_ep_write(ep_pm_cap + 4, zuma_pcie0_ep_read(ep_pm_cap + 4) | 0x3);  /* D3hot */
			}
			pin_out(&AP2CP_WAKEUP, 0, 5);
			zuma_pcie0_down();
			link_sleeps++;
		}
	} else if (cp_wake != 0 || in_call) {     /* (12-21) a call: the AoC reads the modem's call info over the link */
		uint64_t t0 = now_ms();

		pin_out(&AP2CP_WAKEUP, 1, 5);
		if (!zuma_pcie0_up(3) || !endpoint_setup(false)) {
			printf("modem: %u: the link did not come back (active %d)\n", step, pin_get(&CP2AP_CP_ACTIVE));
			return;
		}
		ring(DOORBELL_LINK_ACK);
		if (doorbell_owed) {
			doorbell_owed = false;
			ring(DOORBELL_MSG);
		}
		link_wakes++;
		printf("modem: %u: the link is up again after %llu ms (sleep %u, wake %u)\n", step, now_ms() - t0, link_sleeps, link_wakes);
	}
}

/* a word from the modem (cp2ap_msg), waited for; what else it says meanwhile is said */
static bool
message_wait(uint32_t word, uint32_t wait_ms, const char *name)
{
	uint64_t t0 = now_ms();
	uint32_t last = rd(ipc, IPC_CP2AP_MSG), stage = rd(msi, MSI_BOOT_STAGE);

	for (;;) {
		uint32_t now = rd(ipc, IPC_CP2AP_MSG), s = rd(msi, MSI_BOOT_STAGE);

		(void)zuma_pcie0_msi_take();
		if (now == word) {
			printf("modem: %u: %s (0x%x) from the modem after %llu ms\n", step, name, word, now_ms() - t0);
			return true;
		}
		if (now != last || s != stage) {
			printf("modem: %u: waiting for %s: the modem's word 0x%x, boot stage 0x%x (%llu ms)\n", step, name, now, s, now_ms() - t0);
			last = now;
			stage = s;
		}
		if (now_ms() - t0 > wait_ms) {
			printf("modem: %u: %s (0x%x) did not come in %u ms: the modem's word 0x%x; active %d, wake %d; RAW rx %u/%u\n", step, name,
			    word, wait_ms, now, pin_get(&CP2AP_CP_ACTIVE), pin_get(&CP2AP_WAKEUP), rd(ipc, IPC_RAW_RX_HEAD), rd(ipc, IPC_RAW_RX_TAIL));
			return false;
		}
		sleep_ms(1);
	}
}

#define PKTPROC_CP_BASE         0x20000000u     /* the modem's address of PKTPROC_PHYS */
#define PKTPROC_PACKET          0x630u          /* max_packet_size of the info word, no padding */
static unsigned dl_buffers = 1;         /* (12-21) boot-arg modem_dl_buffers */
static uint32_t dl_done[4];
static unsigned dl_seen, dl_said;
static void data_packet(const uint8_t *p, uint32_t len);
static volatile uint32_t data_conf_ok_early, data_channel_early = 181;     /* (set with the bearer, read here) */

/* (12-21) the downlink packets the modem put in the buffers: from our done to its rear; each buffer given back (fore) */
static void
pktproc_poll(void)
{
	static const uint32_t dl[4][3] = { { 0x20001000, 0xd80, 0x20100000 }, { 0x2000e800, 0xd80, 0x207c0000 },
		{ 0x2001c000, 0xd80, 0x20e80000 }, { 0x20029800, 0xd80, 0x21540000 } };

	if (!dl_buffers || !pktproc_on || pktproc == NULL) {
		return;
	}
	for (unsigned q = 0; q < 4; q++) {
		volatile uint8_t *info = pktproc + PKTPROC_DL_INFO + 4 + 20 * q;
		uint32_t rear = rd(info, 16), n = dl[q][1];

		for (unsigned k = 0; rear < n && dl_done[q] != rear && k < 256; k++) {
			volatile uint8_t *e = pktproc + (dl[q][0] - PKTPROC_CP_BASE) + 16 * dl_done[q];
			uint32_t addr = rd(e, 0), len = rd(e, 8) & 0xffff, ch = (rd(e, 12) >> 16) & 0xff;

			dl_seen++;
			if (addr >= dl[q][2] && addr + 48 <= PKTPROC_CP_BASE + PKTPROC_MAPPED && (dl_said < 60 || dl_seen % 200 == 0)) {
				volatile uint8_t *data = pktproc + (addr - PKTPROC_CP_BASE);
				uint32_t w0 = rd(data, 0), w1 = rd(data, 4), w10 = rd(data, 40);
				unsigned version = (w0 & 0xff) >> 4, next = (w1 >> 16) & 0xff;

				/* (only kinds: never an address) */
				printf("modem: 9: downlink queue %u: packet %u, channel %u, %u bytes, IPv%u%s%u%s%u\n", q, dl_seen, ch, len,
				    version, version == 6 ? " next header " : "", version == 6 ? next : 0,
				    version == 6 && next == 58 ? " ICMPv6 type " : "", version == 6 && next == 58 ? (w10 & 0xff) : 0);
				dl_said++;
			}
			if (data_conf_ok_early && ch == data_channel_early && addr >= dl[q][2] && len > 0 && len <= PKTPROC_PACKET &&
			    addr + len <= PKTPROC_CP_BASE + PKTPROC_MAPPED) {
				static uint8_t one[PKTPROC_PACKET];

				for (uint32_t i = 0; i < len; i++) {
					one[i] = pktproc[(addr - PKTPROC_CP_BASE) + i];
				}
				data_packet(one, len);
			}
			wr(e, 0, dl[q][2] + PKTPROC_PACKET * dl_done[q]);
			wr(e, 4, (dl_done[q] == 0 ? 0x80u << 8 : 0) | (dl_done[q] == n - 1 ? 0x08u << 8 : 0));
			dl_done[q] = (dl_done[q] + 1) % n;
			wr(info, 12, (rd(info, 12) + 1) % n);
		}
	}
}

/* the packet processor's two headers as Android leaves them (the modem's addresses of the rings); no buffer is given */
static void
pktproc_headers(bool uplink)
{
	static const uint32_t dl[4][3] = { { 0x20001000, 0xd80, 0x20100000 }, { 0x2000e800, 0xd80, 0x207c0000 },
		{ 0x2001c000, 0xd80, 0x20e80000 }, { 0x20029800, 0xd80, 0x21540000 } };
	static const uint32_t ul[2][3] = { { 0x21c01000, 0x6e0, 0x21c90000 }, { 0x21c0ec00, 0x370, 0x21e48000 } };

	if (!pktproc_on) {
		/*
		 * (12-21) modem_pktproc=0: no packet processor, as omamobile's Pixel 7 Pro, whose IMS registered: the
		 * info left empty (version 0, no queues) and capability 0x2, so the modem sends its packets through the
		 * plain RAW queue, which is read. With 1 (Android's) the rings have no buffers of ours: nothing the
		 * network sends on a data connection can reach us (the IMS setup's IPv6 prefix: status 2250).
		 */
		for (unsigned o = 0; o < 4 + 20 * 4; o += 4) {
			wr(pktproc, (uplink ? PKTPROC_UL_INFO : PKTPROC_DL_INFO) + o, 0);
		}
		return;
	}
	if (!uplink) {
		wr(pktproc, PKTPROC_DL_INFO, 0x00063054);       /* 4 queues, socket-buffer descriptors, own interrupts, 0x630 a packet */
		for (unsigned q = 0; q < 4; q++) {
			volatile uint8_t *info = pktproc + PKTPROC_DL_INFO + 4 + 20 * q;

			wr(info, 0, dl[q][0]);
			wr(info, 4, dl[q][1]);
			wr(info, 8, dl[q][2]);
			wr(info, 12, 0);        /* fore: no buffer of ours yet */
			wr(info, 16, 0);        /* rear */
			/*
			 * (12-21) The downlink buffers, as Google's cpif without its buffer manager (link_rx_pktproc.c,
			 * pktproc_fill_data_addr_without_bm): descriptor i of 16 bytes points at the queue's buffer + 0x630 * i
			 * (no front padding), HEAD on the first, RINGEND on the last; fore = the last one, so all but one are
			 * the modem's. Until now no buffer was given: nothing the network sent on a data connection could
			 * reach us (the IMS setup's IPv6 router advertisement: status 2250).
			 */
			if (dl_buffers) {
				for (uint32_t d = 0; d < dl[q][1]; d++) {
					volatile uint8_t *e = pktproc + (dl[q][0] - PKTPROC_CP_BASE) + 16 * d;

					wr(e, 0, dl[q][2] + PKTPROC_PACKET * d);
					wr(e, 4, (d == 0 ? 0x80u << 8 : 0) | (d == dl[q][1] - 1 ? 0x08u << 8 : 0));
					wr(e, 8, 0);
					wr(e, 12, 0);
				}
				wr(info, 12, dl[q][1] - 1);
				dl_done[q] = 0;
			}
		}
	} else {
		for (unsigned q = 0; q < 2; q++) {
			volatile uint8_t *info = pktproc + PKTPROC_UL_INFO + 8 + 20 * q;

			wr(info, 0, ul[q][0]);
			wr(info, 4, ul[q][1]);
			wr(info, 8, ul[q][2]);
			wr(info, 12, 0);
			wr(info, 16, 0);
		}
	}
}

/*
 * What the modem said last, for Darwin's side: the names userland/src/inject_sb.c reads for the status bar (the same
 * as the other phone's modem driver gives: cellular_up, _registered, _bars, _dbm, _operator, _radio) and three more.
 * Layouts: the vendor's parsers read (vendor.radio.protocol.sit.stream), checked against a start without a SIM; the
 * registration, operator and signal ones have not been seen filled yet (no SIM was in the phone).
 */
/* (these and their sysctls are mpss.c's, the Qualcomm boards' modem: a phone has one modem) */
extern int cellular_up, cellular_registered, cellular_bars, cellular_dbm, cellular_radio;
extern char cellular_operator[40];
static int cellular_sim = -1, cellular_rat;
static char cellular_baseband[64];

SYSCTL_DECL(_kern_hakios);
SYSCTL_INT(_kern_hakios, OID_AUTO, cellular_sim, CTLFLAG_RD | CTLFLAG_LOCKED, &cellular_sim, 0,
    "the SIM: 0 absent, 1 present, 2 error, 5 present and ready; -1: not asked");
SYSCTL_INT(_kern_hakios, OID_AUTO, cellular_rat, CTLFLAG_RD | CTLFLAG_LOCKED, &cellular_rat, 0, "radio technology (14 LTE, 21 NR, 3 UMTS, 16 GSM)");
SYSCTL_STRING(_kern_hakios, OID_AUTO, cellular_baseband, CTLFLAG_RD | CTLFLAG_LOCKED, cellular_baseband, 0, "the baseband's version");

static bool sit_request(unsigned id, const uint8_t *parameters, uint32_t len);
static uint32_t ntw_auto = 1;
static uint32_t sa_mode;
static uint32_t modem_minimal;  /* (12-21) boot-arg modem_minimal=1: as the S20 port -- radio on, nothing else said */
static unsigned pktproc_on_init = 1;   /* (12-21) boot-arg and sysctl modem_pktproc: read at each modem start */
static unsigned radio_auto = 1;        /* (12-21) boot-arg modem_radio_auto */
static bool radio_auto_done;
static uint64_t sim_ready_ms;
static unsigned start_delay_s = 15;    /* (12-21) boot-arg modem_start_delay */
static unsigned usage_setting = 2;    /* (12-21) boot-arg modem_usage: 0 not sent, 1 voice, 2 data-centric */
static unsigned rat_mask = 0x000401f8;  /* (12-21) the 0x074f network-type bitmap; boot-arg/sysctl modem_rat_mask, 0x1f8 = no NR */
static unsigned nr_after_radio = 1;    /* (12-21) boot-arg modem_nr_after: SET_NR_MODE 0 the moment the radio is on */
static char cc_override[41];            /* (12-20) boot-arg modem_cc: our card's carrier manifest, by name */
static char carrier_id[12];             /* (12-20) boot-arg modem_carrier_id: Android's number for the card's carrier */                /* (12-20) boot-arg modem_sa=1: 5G standalone left on */
static void attach_apn_send(void);           /* (12-20) boot-arg modem_ntw_auto=0: the selection mode only asked */
static unsigned sit_test_id = 0xffff;   /* (12-20) the last kern.hakios.modem_sit request: its answer shown */
static bool slot_request(unsigned stack, unsigned id, const uint8_t *parameters, uint32_t len);

/*
 * The two SIM stacks (channels 245 and 246): one is followed -- the one with a card, or kern.hakios.modem_slot's --, the
 * other only asked for its card's state. Which of them the tray is, and which the eSIM, the modem does not say.
 */
static unsigned ril_stack, modem_slot;

/*
 * (12-19) THE MODEM'S WAKE PIN LOW IS ITS ORDER TO TAKE THE LINK DOWN, and Android's driver does so at once
 * (ap_wakeup_handler, s5100_poweroff_pcie). Kept up for a while instead (30 ms, 400 ms, 3 s were tried), the modem
 * now and then held back an answer or its own news until the link had gone and come again: with the link down it raised
 * its pin within 2 ms. What is left is the modem's: without service it lets some requests lie until its own timer's next
 * turn (every 5 s; 1.9 s seen); more doorbells, more "link acks" and more wakes of ours change nothing (all tried). (modem_talk_ms: that while, 0 but for a test.) And a quiet modem is asked its radio's power now
 * and then: 3 s after the last word, then 6, 12 ... 60 s.
 */
SYSCTL_UINT(_kern_hakios, OID_AUTO, modem_talk_ms, CTLFLAG_RW | CTLFLAG_LOCKED, &talk_ms, 0, "a test: the link stays up so long after the last frame, the modem's pin low already");
static int slot_card[2] = { -1, -1 };
SYSCTL_UINT(_kern_hakios, OID_AUTO, modem_slot, CTLFLAG_RW | CTLFLAG_LOCKED, &modem_slot, 0, "the SIM stack followed: 1 or 2; 0: the one with a card");
SYSCTL_INT(_kern_hakios, OID_AUTO, cellular_card1, CTLFLAG_RD | CTLFLAG_LOCKED, &slot_card[0], 0, "stack 1's card: 0 absent, 1 present, 2 error, 9 a chip with no profile");
SYSCTL_INT(_kern_hakios, OID_AUTO, cellular_card2, CTLFLAG_RD | CTLFLAG_LOCKED, &slot_card[1], 0, "stack 2's card");
static void carrier_answer(unsigned channel, const uint8_t *d, uint32_t n);

/*
 * (11-19) The SIM's PIN. A card whose application waits for its PIN (state 2) registers nowhere; Darwin has no telephony
 * here to ask for it, so SpringBoard (userland/src/inject_sb.c) asks and writes the digits to kern.hakios.cellular_pin;
 * this thread sends them (SIT_VERIFY_SIM_PIN: the length, 8 characters, the application's identifier as the card's status
 * gave it -- ~/akita/ref/modem-android/sit-layouts.md, from rild's library) and the buffer is wiped. THE DIGITS ARE NEVER
 * PRINTED, here or anywhere: a request is logged by its number alone, the answer holds only the tries left.
 * cellular_pin_state: 0 no PIN is wanted (or not known), 1 wanted, 2 sent and not answered yet, 3 accepted, 4 refused
 * (wrong: cellular_pin_tries says how many tries the card has left before it wants its PUK).
 */
static int cellular_pin_state, cellular_pin_tries = -1, cellular_cs_registered;
static char carrier_name[32], carrier_number[8];        /* (whose card it is, as the modem said: see carrier_answer) */
static unsigned int allow_networks = 0x000401f8;      /* (12-21: stock's bitmap; was 0x000403fe) */
static char attach_apn[64];
static bool allow_said;
static uint8_t sim_aid[16], sim_aid_len;
static char pin_waiting[9];
static volatile bool pin_to_send;
static unsigned sit_answer_error;       /* the error of the answer sit_understand() is looking at */

static int
pin_sysctl SYSCTL_HANDLER_ARGS
{
	char digits[16] = "";
	int error = sysctl_handle_string(oidp, digits, sizeof(digits), req);
	size_t n = strnlen(digits, sizeof(digits));

	(void)arg1;
	(void)arg2;
	if (error != 0 || req->newptr == USER_ADDR_NULL) {
		return error;
	}
	for (size_t i = 0; i < n; i++) {
		if (digits[i] < '0' || digits[i] > '9') {
			n = 0;
		}
	}
	if (n < 4 || n > 8) {
		bzero(digits, sizeof(digits));
		return EINVAL;
	}
	if ((cellular_pin_state != 1 && cellular_pin_state != 4) || pin_to_send) {
		bzero(digits, sizeof(digits));
		return EBUSY;                   /* (no PIN is wanted, or one is on its way) */
	}
	bzero(pin_waiting, sizeof(pin_waiting));
	memcpy(pin_waiting, digits, n);
	bzero(digits, sizeof(digits));
	cellular_pin_state = 2;
	pin_to_send = true;
	return 0;
}
SYSCTL_PROC(_kern_hakios, OID_AUTO, cellular_pin, CTLTYPE_STRING | CTLFLAG_WR | CTLFLAG_ANYBODY | CTLFLAG_LOCKED, NULL, 0, pin_sysctl, "A",
    "the SIM's PIN, to be sent to the card (write only; 4 to 8 digits)");
SYSCTL_INT(_kern_hakios, OID_AUTO, cellular_pin_state, CTLFLAG_RD | CTLFLAG_LOCKED, &cellular_pin_state, 0,
    "the SIM's PIN: 0 not wanted, 1 wanted, 2 sent, 3 accepted, 4 refused");
SYSCTL_INT(_kern_hakios, OID_AUTO, cellular_pin_tries, CTLFLAG_RD | CTLFLAG_LOCKED, &cellular_pin_tries, 0,
    "the tries the SIM's PIN has left (-1: not known)");

/* (the modem's thread: a PIN that was written goes out, and is wiped) */
static void
pin_send(void)
{
	uint8_t request[26];
	size_t n;

	if (!pin_to_send) {
		return;
	}
	n = strnlen(pin_waiting, 8);
	bzero(request, sizeof(request));
	request[0] = (uint8_t)n;
	memcpy(request + 1, pin_waiting, n);
	request[9] = sim_aid_len;
	memcpy(request + 10, sim_aid, sim_aid_len);
	bzero(pin_waiting, sizeof(pin_waiting));
	pin_to_send = false;
	if (!sit_request(SIT_VERIFY_SIM_PIN, request, sizeof(request))) {
		cellular_pin_state = 4;
	}
	bzero(request, sizeof(request));
	printf("modem: %u: the SIM's PIN sent to the card (%u digits; the card had %d tries left)\n", step, (unsigned)n, cellular_pin_tries);
}

static int32_t
s32_at(const uint8_t *d, uint32_t off)
{
	int32_t v;

	memcpy(&v, d + off, 4);
	return v;
}

/* a message of SIM 1's stack understood: d is what follows its header (12 bytes of an answer, 8 of an indication) */
static void
sit_understand(unsigned type, unsigned id, const uint8_t *d, uint32_t n)
{
	if (type == 2 && id == SIT_IND_SIM_STATUS_CHANGED) {
		(void)sit_request(SIT_GET_SIM_STATUS, NULL, 0);
	} else if (type == 2 && id == SIT_IND_NTW_STATE_CHANGED) {
		(void)sit_request(SIT_GET_CS_REG_STATE, NULL, 0);
		(void)sit_request(SIT_GET_PS_REG_STATE, NULL, 0);
		(void)sit_request(SIT_GET_OPERATOR, NULL, 0);
		(void)sit_request(SIT_GET_SIGNAL_STRENGTH, NULL, 0);
	} else if (type == 2 && id == SIT_CARRIER_CONFIG_STATUS && nr_after_radio) {
		/*
		 * (12-21) The Tracfone profile turns 5G standalone on (sa_mode 1, NR mode 3); Verizon then refuses the first
		 * attach with cause 27 (N1 mode not allowed) and the modem stops searching. Both off the moment it is applied.
		 */
		static const char sa_off[] = "{\"sa_mode\":0}";
		static const uint8_t nr_off[1] = { 0 };

		(void)sit_request(0x0754, (const uint8_t *)sa_off, sizeof(sa_off) - 1);
		(void)sit_request(0x0748u, nr_off, sizeof(nr_off));
		printf("modem: %u: profile status: 5G standalone and NR told off\n", step);
	} else if (type == 2 && (id == SIT_IND_RADIO_STATE_CHANGED || id == SIT_IND_RADIO_READY)) {
		(void)sit_request(SIT_GET_RADIO_POWER, NULL, 0);
	} else if (type == 1 && id == SIT_GET_RADIO_POWER && n >= 4) {
		if (cellular_radio != s32_at(d, 0)) {
			printf("modem: %u: the radio's state: %d (was %d)\n", step, s32_at(d, 0), cellular_radio);
			if (s32_at(d, 0) == 10 && nr_after_radio) {
				/*
				 * (12-21, omamobile cheetah MODEM-PLAN: "a race with sitd") SET_NR_MODE 0 right after the radio is
				 * ON, before registration: sent with the radio off the modem takes it, puts NR back itself at radio
				 * on and sits in packet state 20 (emergency only) for good -- our state. Boot-arg modem_nr_after=0: not sent.
				 */
				static const uint8_t lte_only[1] = { 0 };

				(void)sit_request(0x0748u, lte_only, sizeof(lte_only));
				printf("modem: %u: NR mode 0 told right after radio on\n", step);
			}
		}
		cellular_radio = s32_at(d, 0);
	} else if (type == 1 && id == SIT_GET_IMEISV_Q && n >= 4) {
		/* [length][digits]: the IMEISV, whose last two digits are the CP firmware's version. Only those two are used or
		 * printed; the rest is the IMEI. */
		unsigned len = d[0];

		if (len >= 3 && len + 1 <= n && d[len - 1] >= '0' && d[len - 1] <= '9' && d[len] >= '0' && d[len] <= '9') {
			const uint8_t sv[2] = { d[len - 1], d[len] };

			(void)sit_request(SIT_OEM_SW_VERSION, sv, sizeof(sv));
			printf("modem: %u: the software version told: %c%c\n", step, sv[0], sv[1]);
		}
	} else if (type == 1 && id == SIT_GET_BASEBAND_VERSION && n >= 2) {
		strlcpy(cellular_baseband, (const char *)d + 1, n - 1 < sizeof(cellular_baseband) ? n - 1 : sizeof(cellular_baseband));
	} else if (type == 1 && id == SIT_GET_SIM_STATUS && n >= 3) {
		/* the card's state, then 63 bytes an application: its type, its state (5: ready; 2: PIN wanted, 3: PUK) */
		int state = d[0] == 3 ? 1 : d[0];

		if (state == 1 && d[2] != 0 && n >= 3 + 63) {
			printf("modem: %u: the SIM: present, %u application%s; the first: type %u, state %u (5 ready, 2 PIN, 3 PUK), PIN1 state %u, "
			    "%u tries left\n", step, d[2], d[2] == 1 ? "" : "s", d[3], d[4], d[3 + 57], d[3 + 59]);
			sim_aid_len = d[3 + 3] <= 16 ? d[3 + 3] : 0;
			memcpy(sim_aid, d + 3 + 4, sim_aid_len);
			cellular_pin_tries = d[3 + 59];
			if (d[4] == 5) {
				state = 5;
				if (cellular_pin_state != 0) {
					cellular_pin_state = 3;
				}
				/*
				 * (11-19) The networks the modem may use, said once the card is ready, as Android says them right after
				 * the PIN (its trace with the tester's SIM: SET_ALLOW_NETWORK fe 03 04 00 -- a set of radio technologies,
				 * GSM to LTE and NR). Without it the modem measured GSM alone and was refused there, where Android
				 * is at home on LTE. Boot-arg modem_allow=0xNNNN: another set (0: not said).
				 */
				if (!allow_said && allow_networks != 0) {
					static const uint8_t zero4[4] = { 0, 0, 0, 0 }, voice[4] = { 3, 0, 0, 0 };
					uint8_t set[4] = { (uint8_t)allow_networks, (uint8_t)(allow_networks >> 8), (uint8_t)(allow_networks >> 16),
						           (uint8_t)(allow_networks >> 24) };

					/* (... with what Android says around it, in its order: the data modem, the voice operation, VoNR off,
					 * the networks, the APN the phone attaches to LTE with -- boot-arg modem_apn=NAME, the carrier's;
					 * none: not said --, and the radio's power once more: Android turns it on only now) */
					allow_said = true;
					{
						uint8_t data = (uint8_t)ril_stack;

						(void)sit_request(SIT_SET_PREFERRED_DATA_MODEM, &data, 1);
					}
					(void)sit_request(SIT_SET_VOICE_OPERATION, voice, sizeof(voice));
					(void)sit_request(SIT_SET_VONR_CAPABILITY, zero4, sizeof(zero4));
					(void)sit_request(SIT_SET_ALLOW_NETWORK, set, sizeof(set));
					/*
					 * (12-20) the network chosen automatically: with the activated card the modem heard Verizon's LTE at
					 * 4 bars yet stayed "not registered, not searching" with no reject cause -- not told to pick one
					 */
					(void)sit_request(SIT_GET_NTW_MODE, NULL, 0);
					if (ntw_auto) {
						(void)sit_request(SIT_SET_NTW_MODE_AUTO, NULL, 0);
					}
					/*
					 * (12-20) 5G standalone off: Verizon refused the activated Tracfone card there (5GMM #27, N1 mode not
					 * allowed) and the modem tried nothing else. Boot-arg modem_sa=1: left on.
					 */
					if (!sa_mode) {
						static const char sa_off[] = "{\"sa_mode\":0}";

						(void)sit_request(0x0754, (const uint8_t *)sa_off, sizeof(sa_off) - 1);
					}
					attach_apn_send();
				}
			} else if (d[4] == 2 && cellular_pin_state != 2 && cellular_pin_state != 4) {
				cellular_pin_state = 1;         /* (the PIN is wanted) */
			}
		} else if (state != cellular_sim) {
			printf("modem: %u: the SIM: card state %u (0 absent, 1 present, 2 error), %u applications\n", step, d[0], d[2]);
		}
		cellular_sim = state;
	} else if (type == 1 && id == SIT_VERIFY_SIM_PIN) {
		if (n >= 4 && s32_at(d, 0) >= 0) {
			cellular_pin_tries = s32_at(d, 0);
		}
		cellular_pin_state = sit_answer_error == 0 ? 3 : 4;
		printf("modem: %u: the SIM's PIN: %s (error %u); %d tries left\n", step, sit_answer_error == 0 ? "ACCEPTED" : "refused",
		    sit_answer_error, cellular_pin_tries);
		(void)sit_request(SIT_GET_SIM_STATUS, NULL, 0);
		(void)sit_request(SIT_GET_CS_REG_STATE, NULL, 0);
		(void)sit_request(SIT_GET_PS_REG_STATE, NULL, 0);
		(void)sit_request(SIT_GET_PREFERRED_NTW_TYPE, NULL, 0);        /* (only looked at: which networks the modem may use) */
	} else if (type == 1 && id == SIT_GET_CS_REG_STATE && n >= 4) {
		/* (11-19) the circuit-switched registration -- calls and SMS; where only GSM is heard there may be no packet one.
		 * Its answer is taken to begin as the packet one's does (state, reject cause, ?, technology): said, to be checked */
		static int said = -1;

		if (said != d[0]) {
			said = d[0];
			printf("modem: %u: circuit registration: state %u (1 home, 5 roaming, 2 searching, 3 denied), then %u %u %u\n", step,
			    d[0], d[1], d[2], d[3]);
		}
		cellular_cs_registered = d[0] == 1 || d[0] == 5 ? d[0] : 0;
		if (cellular_cs_registered && !cellular_registered) {
			cellular_up = 1;
		}
	} else if (type == 1 && id == SIT_GET_PS_REG_STATE && n >= 4) {
		bool registered = d[0] == 1 || d[0] == 5;

		if (cellular_registered != d[0] || cellular_rat != d[3]) {
			printf("modem: %u: packet registration: state %u (1 home, 5 roaming, 2 searching, 3 denied), reject cause %u, technology %u\n",
			    step, d[0], d[1], d[3]);
		}
		cellular_registered = registered ? d[0] : cellular_cs_registered;      /* (either registration is one) */
		cellular_rat = d[3];
		cellular_up = registered || cellular_cs_registered;
		/* (the bars are the signal's own: a network heard without a SIM has a strength too, and the next signal
		 * indication, a second later, says it again) */
	} else if (type == 1 && id == SIT_GET_OPERATOR && n >= 102) {
		/* the network's number (6 characters, '#' for none), a short name (32), a long one (64) */
		char name[72];
		const char *from = d[38] != 0 ? (const char *)d + 38 : d[6] != 0 ? (const char *)d + 6 : (const char *)d;
		size_t room = d[38] != 0 ? 64 : d[6] != 0 ? 32 : 6, k = 0;

		for (size_t i = 0; i < room && from[i] != 0 && from[i] != '#' && k < sizeof(name) - 1; i++) {
			name[k++] = from[i] >= 0x20 && from[i] < 0x7f ? from[i] : '?';
		}
		name[k] = 0;
		/* (a network that gives only its number, and it is the card's own -- its number begins the IMSI: the carrier's
		 * name as the modem said it with the card, "Telia" for "24801") */
		if (d[38] == 0 && d[6] == 0 && carrier_name[0] != 0 && k >= 5 && strncmp(name, carrier_number, k) == 0) {
			strlcpy(name, carrier_name, sizeof(name));
		}
		if (strcmp(name, cellular_operator) != 0) {
			printf("modem: %u: the network: \"%s\"\n", step, name);
		}
		strlcpy(cellular_operator, name, sizeof(cellular_operator));
	} else if ((id == SIT_GET_SIGNAL_STRENGTH && type == 1 || id == SIT_IND_SIGNAL_STRENGTH && type == 2) && n >= 102) {
		/* which technologies have a reading (a mask), then 32-bit values: LTE's RSRP at 66, NR's at 90 (both as -dBm),
		 * WCDMA's RSCP at 22, GSM's strength at 2 (0..31: -113 + 2n dBm) */
		unsigned mask = d[0] | d[1] << 8;
		int dbm = 0, v;

		if ((mask & 0x40) != 0 && (v = s32_at(d, 90)) > 0 && v < 200) {
			dbm = -v;
		} else if ((mask & 0x84) != 0 && (v = s32_at(d, 66)) > 0 && v < 200) {
			dbm = -v;
		} else if ((mask & 0x02) != 0 && (v = s32_at(d, 22)) != 0 && v != 0x7fffffff) {
			dbm = v > 0 ? -v : v;
		} else if ((mask & 0x01) != 0 && (v = s32_at(d, 2)) >= 0 && v <= 31) {
			dbm = -113 + 2 * v;
		}
		if (dbm != cellular_dbm) {
			printf("modem: %u: the signal: mask 0x%x: %d dBm (GSM %d, WCDMA RSCP %d, LTE RSRP %d RSRQ %d, NR RSRP %d)\n", step, mask, dbm,
			    s32_at(d, 2), s32_at(d, 22), s32_at(d, 66), s32_at(d, 70), s32_at(d, 90));
		}
		cellular_dbm = dbm;
		cellular_bars = dbm == 0 ? 0 : dbm >= -95 ? 4 : dbm >= -105 ? 3 : dbm >= -115 ? 2 : 1;
	}
}

static const char *
sit_name(unsigned id)
{
	static const struct { uint16_t id; const char *name; } names[] = {
		{ SIT_GET_SIM_STATUS, "GET_SIM_STATUS" }, { SIT_VERIFY_SIM_PIN, "VERIFY_SIM_PIN" },
		{ SIT_GET_CS_REG_STATE, "GET_CS_REG_STATE" }, { SIT_GET_PREFERRED_NTW_TYPE, "GET_PREFERRED_NTW_TYPE" }, { SIT_IND_SIM_STATUS_CHANGED, "IND_SIM_STATUS_CHANGED" },
		{ 0x0246, "IND_SIM_PB_READY" }, { 0x024d, "GET_SLOT_STATUS" }, { 0x024e, "IND_SIM_SLOT_STATUS_CHANGED" },
		{ SIT_GET_CS_REG_STATE, "GET_CS_REG_STATE" }, { SIT_GET_PS_REG_STATE, "GET_PS_REG_STATE" },
		{ SIT_GET_OPERATOR, "GET_OPERATOR" }, { SIT_SET_RADIO_POWER, "SET_RADIO_POWER" },
		{ SIT_SET_ALLOW_NETWORK, "SET_ALLOW_NETWORK" }, { SIT_SET_INITIAL_ATTACH_APN, "SET_INITIAL_ATTACH_APN" },
		{ SIT_SET_PREFERRED_DATA_MODEM, "SET_PREFERRED_DATA_MODEM" }, { SIT_SET_VOICE_OPERATION, "SET_VOICE_OPERATION" },
		{ SIT_SET_VONR_CAPABILITY, "SET_VONR_CAPABILITY" }, { SIT_SET_MODEM_CONFIG, "SET_MODEM_CONFIG" }, { SIT_SET_SGC, "SET_SGC" },
		{ SIT_GET_RADIO_POWER, "GET_RADIO_POWER" }, { SIT_IND_RADIO_STATE_CHANGED, "IND_RADIO_STATE_CHANGED" },
		{ SIT_IND_RADIO_READY, "IND_RADIO_READY" }, { SIT_GET_SIGNAL_STRENGTH, "GET_SIGNAL_STRENGTH" },
		{ SIT_GET_BASEBAND_VERSION, "GET_BASEBAND_VERSION" }, { SIT_IND_SIGNAL_STRENGTH, "IND_SIGNAL_STRENGTH" },
		{ SIT_SET_DEVICE_INFO, "SET_DEVICE_INFO" }, { SIT_SET_AP_SYSTEM_TIME, "SET_AP_SYSTEM_TIME" },
		{ SIT_IND_NTW_STATE_CHANGED, "IND_NTW_STATE_CHANGED" }, { 0x0248, "IND 0x0248" }, { 0x0306, "IND_STK_SESSION_END" },
	};

	for (unsigned i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
		if (names[i].id == id) {
			return names[i].name;
		}
	}
	return "";
}

/* a request of the command protocol on a SIM's stack; the modem told to look */
static bool
slot_request(unsigned stack, unsigned id, const uint8_t *parameters, uint32_t len)
{
	static uint16_t token = 0x100;
	uint8_t head[12] = { 0, 0, (uint8_t)id, (uint8_t)(id >> 8), (uint8_t)(12 + len), (uint8_t)((12 + len) >> 8) };

	token++;
	head[6] = (uint8_t)token;
	head[7] = (uint8_t)(token >> 8);
	talked_at = now_ms();
	if (id != SIT_GET_RADIO_POWER) {
		ril_at = talked_at;
	}
	if (!frame_put(&FMT_TX, (uint8_t)(CH_RIL + stack), head, sizeof(head), parameters, len)) {
		return false;
	}
	message(MSG_SEND_FMT);
	printf("modem: %u: asked 0x%04x %s (token 0x%x)%s\n", step, id, sit_name(id), token, stack == 0 ? "" : " on stack 2");
	return true;
}

static bool
sit_request(unsigned id, const uint8_t *parameters, uint32_t len)
{
	return slot_request(ril_stack, id, parameters, len);
}

/*
 * kern.hakios.modem_slot_map, root, while step 9 runs: 12: stack 1 has slot 1 and stack 2 slot 2; 21: the other way; 3:
 * only asked. kern.hakios.modem_card_power=STACK*10+P: 10 off, 11 on (Android's SET_SIM_CARD_POWER), 20 and 21.
 */
static unsigned slot_map, card_power;

static int
slot_map_sysctl SYSCTL_HANDLER_ARGS
{
	unsigned value = *(unsigned *)arg1;
	int error = sysctl_handle_int(oidp, &value, 0, req);

	if (error != 0 || req->newptr == USER_ADDR_NULL) {
		return error;
	}
	if (proc_suser(current_proc()) != 0) {
		return EPERM;
	}
	if (arg2 == 0 ? value != 12 && value != 21 && value != 3 : value != 10 && value != 11 && value != 20 && value != 21) {
		return EINVAL;
	}
	*(unsigned *)arg1 = value;
	return 0;
}
/*
 * (12-21) IMS registration on the IMS connection, as omamobile's ims.py (stock's RegistrationAdaptor): the hidden menu, the
 * OMA-DM menu, then AIMS_ADD_PDN_INFO (0x0d08) with the connection's own addresses, its P-CSCF and DNS from the setup
 * answer. kern.hakios.modem_ims_register=1, root. Nothing of the addresses is ever printed.
 */
static unsigned call_id = 1;
/*
 * (12-22) the call's state for iOS (HKPhone's CallKit provider): kern.hakios.modem_call_state reads "STATE SEQ ID",
 * STATE idle / incoming / dialing / alerting / active / held / ended, SEQ counting every change. Never the number.
 */
static volatile unsigned call_st, call_seq;
static const char *const call_st_names[7] = { "idle", "incoming", "dialing", "alerting", "active", "held", "ended" };

static char call_number[32];   /* (12-22) the caller's number for iOS's call screen: never printed, wiped at the end */

static void
call_state_set(unsigned st)
{
	if (st != call_st) {
		call_st = st;
		call_seq++;
	}
	if (st == 0 || st == 6) {
		bzero(call_number, sizeof(call_number));
	}
}

/* the ring's caller ("tel:+1...", "sip:+1...@...", or digits): its digits and + * # only */
static void
call_number_set(const uint8_t *p, uint32_t n)
{
	uint32_t k = 0, i = 0;

	bzero(call_number, sizeof(call_number));
	if (n >= 4 && (memcmp(p, "sip:", 4) == 0 || memcmp(p, "tel:", 4) == 0)) {
		i = 4;
	}
	for (; i < n && k + 1 < sizeof(call_number); i++) {
		uint8_t c = p[i];

		if (c == '@' || c == ';' || c == 0) {
			break;
		}
		if ((c >= '0' && c <= '9') || (c == '+' && k == 0) || c == '*' || c == '#') {
			call_number[k++] = (char)c;
		}
	}
}

static int
call_number_sysctl SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	if (proc_suser(current_proc()) != 0 && kauth_cred_getuid(kauth_cred_get()) != 501) {
		return EPERM;
	}
	return SYSCTL_OUT(req, call_number, strlen(call_number) + 1);
}
SYSCTL_PROC(_kern_hakios, OID_AUTO, modem_call_number, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_ANYBODY | CTLFLAG_LOCKED, NULL, 0,
    call_number_sysctl, "A", "the incoming call's number, for the call screen (root or mobile); empty when not known");

static int
call_state_sysctl SYSCTL_HANDLER_ARGS
{
#pragma unused(arg1, arg2)
	char text[40];

	snprintf(text, sizeof(text), "%s %u %u", call_st_names[call_st < 7 ? call_st : 0], call_seq, call_id);
	return sysctl_handle_string(oidp, text, sizeof(text), req);
}
SYSCTL_PROC(_kern_hakios, OID_AUTO, modem_call_state, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED, NULL, 0, call_state_sysctl, "A",
    "the call: idle/incoming/dialing/alerting/active/held/ended, change count, call id");
static unsigned call_audio = 1;         /* (12-21) boot-arg modem_call_audio */
extern void zuma_aoc_voice(int on);

/*
 * (12-21) kern.hakios.modem_call, root: "a" answers the ringing call (AIMS_ANSWER {1, 1, 0}: voice, audio both ways),
 * "h" hangs up (AIMS_HANGUP {call id, 1, 0}), "d" + number dials (AIMS_DIAL, 679 bytes: voice 1, default CLIR, the
 * number's length and digits). Only numbers the owner gives. The number is never printed.
 */
static int
call_sysctl SYSCTL_HANDLER_ARGS
{
#pragma unused(arg1, arg2)
	static char text[40];
	static uint8_t dial[679];
	int error;

	text[0] = 0;
	error = sysctl_handle_string(oidp, text, sizeof(text), req);
	if (error != 0 || req->newptr == USER_ADDR_NULL) {
		return error;
	}
	if (proc_suser(current_proc()) != 0 &&
	    !(kauth_cred_getuid(kauth_cred_get()) == 501 && (((text[0] == 'a' || text[0] == 'h') && text[1] == 0) || text[0] == 'd'))) {
		return EPERM;           /* (12-22: answer, hang up and dial also for mobile: HKPhone, iOS's CallKit side, dials what the owner taps) */
	}
	if (text[0] == 'a' && text[1] == 0) {
		const uint8_t answer[6] = { 1, 0, 1, 0, 0, 0 };

		printf("modem: 9: CALL: answering call id %u\n", call_id);
		sit_test_id = 0x0d02;
		return sit_request(0x0d02, answer, sizeof(answer)) ? 0 : EIO;
	}
	if (text[0] == 'h' && text[1] == 0) {
		const uint8_t hang[3] = { (uint8_t)call_id, 1, 0 };

		printf("modem: 9: CALL: hanging up call id %u\n", call_id);
		sit_test_id = 0x0d03;
		return sit_request(0x0d03, hang, sizeof(hang)) ? 0 : EIO;
	}
	if (text[0] == 'd') {
		size_t l = strlen(text + 1);

		if (l < 1 || l > 30) {
			return EINVAL;
		}
		for (size_t i = 1; i <= l; i++) {
			if (!((text[i] >= '0' && text[i] <= '9') || text[i] == '+' || text[i] == '*' || text[i] == '#')) {
				return EINVAL;
			}
		}
		bzero(dial, sizeof(dial));
		dial[0] = 1;                    /* voice */
		dial[2] = 0;                    /* CLIR: the network's default */
		dial[3] = (uint8_t)l;
		dial[4] = 0;                    /* (the length is u16 at 3) */
		memcpy(dial + 5, text + 1, l);
		printf("modem: 9: CALL: dialing (%zu digits)\n", l);
		sit_test_id = 0x0d00;
		return sit_request(0x0d00, dial, sizeof(dial)) ? 0 : EIO;
	}
	return EINVAL;
}
SYSCTL_PROC(_kern_hakios, OID_AUTO, modem_call, CTLTYPE_STRING | CTLFLAG_RW | CTLFLAG_ANYBODY | CTLFLAG_LOCKED, NULL, 0, call_sysctl, "A",
    "a: answer, h: hang up, d<number>: dial");

/*
 * (12-22) Mobile data, for MMS first: the internet bearer (CID 1, set up with 0x0600 by userland) carries its packets on
 * the plain RAW queue, channel 180 + CID (Google's SIPC_CH_EX_ID_PDP_0 181 = rmnet0; the IMS bearer's one stray packet
 * came on 182). For userland (a utun daemon), root only, nothing of a packet or an address ever printed:
 *   kern.hakios.modem_data_conf  binary: the bearer's IPv4 address, DNS 1, DNS 2 (12 bytes), empty without a bearer
 *   kern.hakios.modem_data_rx    binary: the oldest packet received (empty when none)
 *   kern.hakios.modem_data_tx    write one IPv4/IPv6 packet (20..1500 bytes) to send
 *   kern.hakios.modem_data_stats "rx tx dropped channel"
 */
#define DATA_Q          128
#define DATA_MAX        1600
static uint8_t data_q[DATA_Q][DATA_MAX];
static uint16_t data_qlen[DATA_Q];
static volatile uint32_t data_first, data_next;
static unsigned data_ch239;     /* (12-22) packets taken from channel 239 */
static uint8_t data_conf[12];
static volatile uint32_t data_conf_ok, data_channel = 181, data_rx, data_tx, data_drop;

/* from the modem's thread: the internet bearer's setup answer (body after the 12-byte head) */
static void
data_bearer(const uint8_t *body, uint32_t len)
{
	if (len < 132 || (body[0] | body[1] << 8) != 0 || body[2] == 2 || body[2] < 1 || body[2] > 15 || (body[3] != 1 && body[3] != 2)) {
		return;
	}
	memcpy(data_conf, body + 5, 4);
	memcpy(data_conf + 4, body + 0x1a, 4);
	memcpy(data_conf + 8, body + 0x2e, 4);
	data_channel = 180 + body[2];
	data_conf_ok = 1;
	data_channel_early = data_channel;
	data_conf_ok_early = 1;
	printf("modem: 9: DATA: the internet bearer is up (CID %u, PDP type %u, channel %u); its addresses kept, not shown\n", body[2], body[4],
	    data_channel);
}

/* from the modem's thread: one packet of the internet bearer */
static void
data_packet(const uint8_t *p, uint32_t len)
{
	if (len == 0 || len > DATA_MAX || data_next - data_first >= DATA_Q) {
		data_drop++;
		return;
	}
	memcpy(data_q[data_next % DATA_Q], p, len);
	data_qlen[data_next % DATA_Q] = (uint16_t)len;
	__sync_synchronize();
	data_next++;
	data_rx++;
}

static int
data_conf_sysctl SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	if (proc_suser(current_proc()) != 0) {
		return EPERM;
	}
	return SYSCTL_OUT(req, data_conf, data_conf_ok ? sizeof(data_conf) : 0);
}
SYSCTL_PROC(_kern_hakios, OID_AUTO, modem_data_conf, CTLTYPE_OPAQUE | CTLFLAG_RD | CTLFLAG_LOCKED, NULL, 0, data_conf_sysctl, "S",
    "root: the internet bearer's IPv4 address and DNS (binary)");

static int
data_rx_sysctl SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	uint32_t f = data_first;
	int error;

	if (proc_suser(current_proc()) != 0) {
		return EPERM;
	}
	if (data_next == f) {
		return SYSCTL_OUT(req, data_q[0], 0);
	}
	if (req->oldptr == USER_ADDR_NULL) {
		return SYSCTL_OUT(req, NULL, data_qlen[f % DATA_Q]);
	}
	error = SYSCTL_OUT(req, data_q[f % DATA_Q], data_qlen[f % DATA_Q]);
	if (error == 0) {
		data_first = f + 1;
	}
	return error;
}
SYSCTL_PROC(_kern_hakios, OID_AUTO, modem_data_rx, CTLTYPE_OPAQUE | CTLFLAG_RD | CTLFLAG_LOCKED, NULL, 0, data_rx_sysctl, "S",
    "root: the oldest packet of the internet bearer (binary, taken when read)");

static int
data_tx_sysctl SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	static uint8_t pkt[1500];
	size_t n;
	int error;

	if (proc_suser(current_proc()) != 0) {
		return EPERM;
	}
	if (req->newptr == USER_ADDR_NULL) {
		return 0;
	}
	n = req->newlen;
	if (n < 20 || n > sizeof(pkt)) {
		return EINVAL;
	}
	error = SYSCTL_IN(req, pkt, n);
	if (error != 0) {
		return error;
	}
	if ((pkt[0] >> 4) != 4 && (pkt[0] >> 4) != 6) {
		return EINVAL;
	}
	if (!data_conf_ok || !frame_put(&RAW_TX, (uint8_t)data_channel, NULL, 0, pkt, (uint32_t)n)) {
		bzero(pkt, n);
		return EIO;
	}
	bzero(pkt, n);
	message(MSG_SEND_RAW);
	data_tx++;
	return 0;
}
SYSCTL_PROC(_kern_hakios, OID_AUTO, modem_data_tx, CTLTYPE_OPAQUE | CTLFLAG_WR | CTLFLAG_LOCKED, NULL, 0, data_tx_sysctl, "S",
    "root: send one packet on the internet bearer (binary)");

static int
data_stats_sysctl SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	char t[200];

	char r[96];
	r[0] = 0;
	if (pktproc != NULL) {
		snprintf(r, sizeof(r), " | dl seen %u; ch239 %u; q fore/rear %u/%u %u/%u %u/%u %u/%u", dl_seen, data_ch239,
		    rd(pktproc + 4, 12), rd(pktproc + 4, 16), rd(pktproc + 24, 12), rd(pktproc + 24, 16),
		    rd(pktproc + 44, 12), rd(pktproc + 44, 16), rd(pktproc + 64, 12), rd(pktproc + 64, 16));
	}
	snprintf(t, sizeof(t), "%u %u %u %u%s", data_rx, data_tx, data_drop, data_channel, r);
	return SYSCTL_OUT(req, t, strlen(t) + 1);
}
SYSCTL_PROC(_kern_hakios, OID_AUTO, modem_data_stats, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED, NULL, 0, data_stats_sysctl, "A",
    "the internet bearer's packets: received, sent, dropped; its channel");

/*
 * (12-22) SMS over IMS (the modem's own IMS: AIMS), as omamobile's service.py (MIT) does it:
 *   IND_AIMS_NEW_SMS 0x0d1e (and IND_NEW_SMS 0x010c): reference at 8, length at 9, then the service centre's address
 *   (a length byte and the address) and the TPDU; acknowledged with AIMS_SEND_SMS_ACK 0x0d1d {u32 1, u8 reference,
 *   u32 0} once it is in our queue. Status reports (0x0d20, 0x010d) only acknowledged.
 *   AIMS_SEND_SMS 0x0d1b: 260 bytes, the service centre (13 bytes, GET_SMSC_ADDR 0x0108's answer as it is), the TPDU's
 *   length, the TPDU; its answer has the cause (u32) at 249 of the body.
 * For iOS (the Messages bridge in imagent), root or mobile only, NOTHING of a message ever printed:
 *   kern.hakios.modem_sms_in    "SEQ HEX" the oldest received message (service centre + TPDU), "" when none
 *   kern.hakios.modem_sms_pop   SEQ: that one taken (the bridge has it safe)
 *   kern.hakios.modem_sms_send  write a TPDU in hex; read "SEQ STATE CAUSE" (state 0 idle, 1 sending, 2 sent, 3 failed)
 */
#define SMS_Q           16
#define SMS_MAX         256
static uint8_t sms_q[SMS_Q][SMS_MAX];
static uint16_t sms_qlen[SMS_Q];
static volatile uint32_t sms_first, sms_next;          /* (one writer each: the modem's thread sms_next, the bridge sms_first) */
static uint8_t sms_smsc[13];
static volatile uint32_t sms_smsc_ok, sms_send_seq, sms_send_state, sms_send_cause, sms_send_pending;
static uint8_t sms_send_tpdu[200];
static uint32_t sms_send_len;

static bool
sms_caller_ok(void)
{
	return proc_suser(current_proc()) == 0 || kauth_cred_getuid(kauth_cred_get()) == 501;
}

static void
sms_send_now(void)
{
	static uint8_t pl[260];

	bzero(pl, sizeof(pl));
	memcpy(pl, sms_smsc, 13);
	pl[13] = (uint8_t)sms_send_len;
	memcpy(pl + 14, sms_send_tpdu, sms_send_len);
	sms_send_pending = 0;
	printf("modem: 9: SMS: sending one part (%u bytes)\n", sms_send_len);
	if (!sit_request(0x0d1b, pl, sizeof(pl))) {
		sms_send_state = 3;
		sms_send_cause = 0xffffffffu;
	}
}

/* from the modem's thread: an incoming message (type 2, 0x0d1e / 0x010c) or status report (0x0d20 / 0x010d) */
static void
sms_incoming(unsigned id, const uint8_t *payload, uint32_t length)
{
	uint8_t ack[9] = { 1, 0, 0, 0, 0, 0, 0, 0, 0 };
	unsigned n = length > 9 ? payload[9] : 0;

	if (length < 10 || n < 1 || 10 + n > length) {
		printf("modem: 9: SMS: an incoming message of a layout not known (%u bytes): not acknowledged\n", length);
		return;
	}
	if (id == 0x0d1e || id == 0x010c) {
		if (sms_next - sms_first >= SMS_Q || n > SMS_MAX) {
			printf("modem: 9: SMS: the queue is full: not acknowledged (the network sends it again)\n");
			return;
		}
		memcpy(sms_q[sms_next % SMS_Q], payload + 10, n);
		sms_qlen[sms_next % SMS_Q] = (uint16_t)n;
		__sync_synchronize();
		sms_next++;
	}
	ack[4] = payload[8];
	printf("modem: 9: SMS: %s received (%u bytes, %u waiting), acknowledged\n", (id == 0x0d1e || id == 0x010c) ? "a message" :
	    "a status report", n, sms_next - sms_first);
	(void)sit_request(id >= 0x0d00 ? 0x0d1d : 0x0102, ack, sizeof(ack));
}

/* from the modem's thread: the answers of 0x0108 and 0x0d1b (body after the 12-byte head) */
static void
sms_answer(unsigned id, unsigned error, const uint8_t *body, uint32_t len)
{
	if (id == 0x0108) {
		if (error == 0 && len >= 13 && body[0] >= 1 && body[0] <= 12) {
			memcpy(sms_smsc, body, 13);
			sms_smsc_ok = 1;
			printf("modem: 9: SMS: the service centre is known (not shown)\n");
			if (sms_send_pending) {
				sms_send_now();
			}
		} else if (sms_send_pending) {
			sms_send_pending = 0;
			sms_send_state = 3;
			sms_send_cause = 0xfffffffeu;
			printf("modem: 9: SMS: no service centre (error %u): not sent\n", error);
		}
	} else if (id == 0x0d1b) {
		uint32_t cause = len >= 253 ? (body[249] | body[250] << 8 | body[251] << 16 | (uint32_t)body[252] << 24) : 0xfffffffdu;

		sms_send_cause = error ? error : cause;
		sms_send_state = (error == 0 && cause == 0) ? 2 : 3;
		printf("modem: 9: SMS: %s (error %u, cause %u)\n", sms_send_state == 2 ? "SENT" : "NOT SENT", error, cause);
	}
}

static int
hexval(char c)
{
	return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
}

static int
sms_in_sysctl SYSCTL_HANDLER_ARGS
{
#pragma unused(arg1, arg2)
	static char text[16 + 2 * SMS_MAX];
	uint32_t f = sms_first;

	if (!sms_caller_ok()) {
		return EPERM;
	}
	text[0] = 0;
	if (sms_next != f) {
		unsigned n = sms_qlen[f % SMS_Q];
		int o = snprintf(text, sizeof(text), "%u ", f);

		for (unsigned i = 0; i < n && o + 2 < (int)sizeof(text); i++, o += 2) {
			snprintf(text + o, 3, "%02x", sms_q[f % SMS_Q][i]);
		}
	}
	return SYSCTL_OUT(req, text, strlen(text) + 1);
}
SYSCTL_PROC(_kern_hakios, OID_AUTO, modem_sms_in, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_ANYBODY | CTLFLAG_LOCKED, NULL, 0, sms_in_sysctl, "A",
    "the oldest received SMS: SEQ HEX (root or mobile)");

static int
sms_pop_sysctl SYSCTL_HANDLER_ARGS
{
#pragma unused(arg1, arg2)
	int value = -1;
	int error = sysctl_handle_int(oidp, &value, 0, req);

	if (error != 0 || req->newptr == USER_ADDR_NULL) {
		return error;
	}
	if (!sms_caller_ok()) {
		return EPERM;
	}
	if ((uint32_t)value != sms_first || sms_first == sms_next) {
		return ENOENT;
	}
	bzero(sms_q[sms_first % SMS_Q], SMS_MAX);
	sms_first++;
	return 0;
}
SYSCTL_PROC(_kern_hakios, OID_AUTO, modem_sms_pop, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_ANYBODY | CTLFLAG_LOCKED, NULL, 0, sms_pop_sysctl, "I",
    "SEQ: the received SMS taken (root or mobile)");

static int
sms_send_sysctl SYSCTL_HANDLER_ARGS
{
#pragma unused(arg1, arg2)
	static char text[2 * sizeof(sms_send_tpdu) + 4];
	int error;
	size_t l;

	if (!sms_caller_ok()) {
		return EPERM;
	}
	if (req->newptr == USER_ADDR_NULL) {
		snprintf(text, sizeof(text), "%u %u %u", sms_send_seq, sms_send_state, sms_send_cause);
		return SYSCTL_OUT(req, text, strlen(text) + 1);
	}
	text[0] = 0;
	error = sysctl_handle_string(oidp, text, sizeof(text), req);
	if (error != 0) {
		return error;
	}
	l = strlen(text);
	if (l < 4 || (l & 1) || l / 2 > 175) {
		return EINVAL;
	}
	if (sms_send_state == 1) {
		return EBUSY;
	}
	for (size_t i = 0; i < l / 2; i++) {
		int h = hexval(text[2 * i]), lo = hexval(text[2 * i + 1]);

		if (h < 0 || lo < 0) {
			return EINVAL;
		}
		sms_send_tpdu[i] = (uint8_t)(h << 4 | lo);
	}
	bzero(text, sizeof(text));
	sms_send_len = (uint32_t)(l / 2);
	sms_send_seq++;
	sms_send_state = 1;
	sms_send_cause = 0;
	if (sms_smsc_ok) {
		sms_send_now();
	} else {
		sms_send_pending = 1;
		if (!sit_request(0x0108, NULL, 0)) {
			sms_send_pending = 0;
			sms_send_state = 3;
			return EIO;
		}
	}
	return 0;
}
SYSCTL_PROC(_kern_hakios, OID_AUTO, modem_sms_send, CTLTYPE_STRING | CTLFLAG_RW | CTLFLAG_ANYBODY | CTLFLAG_LOCKED, NULL, 0, sms_send_sysctl, "A",
    "write a TPDU in hex to send it; read SEQ STATE CAUSE (root or mobile)");

static uint8_t ims_resp[300];
static uint32_t ims_resp_len;

static unsigned
pcscf_pick(const uint8_t *r, uint32_t len, unsigned size, uint8_t out[3][16])
{
	unsigned n = 0;
	uint32_t at[8];
	unsigned count = 0;

	if (size == 4) {
		if (r[0x42] == 1 || r[0x42] == 3) {
			at[count++] = 0x43; at[count++] = 0x47; at[count++] = 0x4b;
		}
		if (len >= 0xea && r[0x84] >= 2) {
			for (uint32_t o = 0x86; o < 0x9a; o += 4) {
				at[count++] = o;
			}
		}
	} else {
		if (r[0x42] == 2 || r[0x42] == 3) {
			at[count++] = 0x4f; at[count++] = 0x5f; at[count++] = 0x6f;
		}
		if (len >= 0xea && r[0x84] >= 2) {
			for (uint32_t o = 0x9a; o < 0xea && count < 8; o += 16) {
				at[count++] = o;
			}
		}
	}
	for (unsigned i = 0; i < count && n < 3; i++) {
		bool zero = true, again = false;

		for (unsigned b = 0; b < size; b++) {
			zero = zero && r[at[i] + b] == 0;
		}
		for (unsigned k = 0; k < n; k++) {
			again = again || memcmp(out[k], r + at[i], size) == 0;
		}
		if (!zero && !again) {
			memcpy(out[n++], r + at[i], size);
		}
	}
	return n;
}

static int
ims_register_sysctl SYSCTL_HANDLER_ARGS
{
#pragma unused(arg1, arg2)
	static uint8_t body[800], menu[256];
	unsigned value = 0, m = 3, b = 0, n4, n6, ip_type;
	int error = sysctl_handle_int(oidp, &value, 0, req);
	const uint8_t *r = ims_resp;
	uint8_t p4[3][16], p6[3][16];
	bool v4 = false, v6 = false;
	static const struct { uint16_t tag; const char *text; } words[] = { { 772, "Google" }, { 773, "Pixel 9 Pro" },
		{ 775, "iTensor" }, { 776, "iOS" }, { 519, "Google Pixel 9 Pro / iTensor" } };

	if (error != 0 || req->newptr == USER_ADDR_NULL) {
		return error;
	}
	if (proc_suser(current_proc()) != 0) {
		return EPERM;
	}
	if (value != 1 || ims_resp_len < 132) {
		return ENOENT;          /* (no IMS connection up yet) */
	}
	for (unsigned i = 0; i < 4; i++) {
		v4 = v4 || r[5 + i] != 0;
	}
	for (unsigned i = 0; i < 16; i++) {
		v6 = v6 || r[9 + i] != 0;
	}
	ip_type = ((r[4] == 1 || r[4] == 3) && v4 ? 1 : 0) | ((r[4] == 2 || r[4] == 3) && v6 ? 2 : 0);
	n4 = (ip_type & 1) ? pcscf_pick(r, ims_resp_len, 4, p4) : 0;
	n6 = (ip_type & 2) ? pcscf_pick(r, ims_resp_len, 16, p6) : 0;
	printf("modem: 9: IMS: IP type %u, P-CSCF %u IPv4 and %u IPv6\n", ip_type, n4, n6);
	if (ip_type == 0 || n4 + n6 == 0) {
		return EINVAL;          /* (stock never sends ADD_PDN without a P-CSCF: the modem fails it for good, status 5) */
	}
	/* the hidden menu: five integers 30, then the device's words, each "##"-ended */
	for (unsigned t = 0; t < 5; t++) {
		const uint16_t tags[5] = { 523, 527, 529, 531, 533 };

		menu[m++] = tags[t] & 0xff; menu[m++] = tags[t] >> 8;
		menu[m++] = 30; menu[m++] = 0; menu[m++] = 0; menu[m++] = 0;
	}
	for (unsigned w = 0; w < sizeof(words) / sizeof(words[0]); w++) {
		size_t l = strlen(words[w].text);

		menu[m++] = words[w].tag & 0xff; menu[m++] = words[w].tag >> 8;
		memcpy(menu + m, words[w].text, l); m += l;
		menu[m++] = '#'; menu[m++] = '#';
	}
	menu[0] = 0; menu[1] = (m - 3) & 0xff; menu[2] = (m - 3) >> 8;
	(void)sit_request(0x0d07, menu, m);
	{
		const uint8_t oma[9] = { 0, 6, 0, 777 & 0xff, 777 >> 8, 1, 0, 0, 0 };

		(void)sit_request(0x0d07, oma, sizeof(oma));
	}
	/* ADD_PDN_INFO */
	bzero(body, sizeof(body));
	body[b++] = 2;                  /* the PDN category: IMS */
	body[b++] = (uint8_t)ip_type;
	if (ip_type & 1) {
		memcpy(body + b, r + 5, 4);
	}
	b += 4;
	if (ip_type & 2) {
		memcpy(body + b, r + 9, 16);
	}
	b += 16;
	{
		const uint8_t f[8] = { 17, 0, 0, 1, 0, 0, 35, 0 };   /* HD internet, operator, normal, new PDN, no auto-config x2, offering 35 (u16) */

		memcpy(body + b, f, 8); b += 8;
	}
	body[b++] = 0;                  /* registration type */
	body[b++] = 0;                  /* init type */
	body[b++] = 1;                  /* cellular */
	b += 6;                         /* Wi-Fi MAC */
	body[b++] = (uint8_t)n4;
	for (unsigned i = 0; i < n4; i++) {
		memcpy(body + b, p4[i], 4); b += 4;
	}
	body[b++] = (uint8_t)n6;
	for (unsigned i = 0; i < n6; i++) {
		memcpy(body + b, p6[i], 16); b += 16;
	}
	for (unsigned k = 0; k < 2; k++) {
		const uint32_t a4 = k ? 0x2e : 0x1a, a6 = k ? 0x32 : 0x1e;

		if (ip_type & 1) {
			memcpy(body + b, r + a4, 4);
		}
		b += 4;
		if (ip_type & 2) {
			memcpy(body + b, r + a6, 16);
		}
		b += 16;
	}
	b += 80;                        /* Wi-Fi location, emergency timer, network, RCS masks, E911 AID: zero */
	body[b++] = 12; body[b++] = 0;  /* the 500-byte extension: 12, then {1, 8, u64 0}, then zeros */
	body[b++] = 1; body[b++] = 0; body[b++] = 8; body[b++] = 0;
	b += 8 + 488;
	printf("modem: 9: IMS: hidden menus and ADD_PDN_INFO (%u bytes) sent\n", b);
	sit_test_id = 0x0d08;
	return sit_request(0x0d08, body, b) ? 0 : EIO;
}
SYSCTL_PROC(_kern_hakios, OID_AUTO, modem_ims_register, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, NULL, 0, ims_register_sysctl, "I",
    "1: IMS registration on the IMS connection (hidden menus, ADD_PDN_INFO)");

/*
 * (12-20) a test: one SIT request by hand, root only -- "ID [BYTE ...]" in hex (e.g. "704" or "74f 1f 00 00 00"); its answer is
 * shown in the log. Never for requests that carry the card's numbers.
 */
static int
sit_test_sysctl SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	/*
	 * (12-21) "ID HEX..": the ID, then the payload as a byte string (pairs of hex digits; spaces anywhere between
	 * pairs). Until 12-21 each group was taken as ONE number and cut to its low byte: "0956 02000000" sent 00.
	 * Up to 1024 bytes (SETUP_DATA_CALL is 971). Static buffers: kernel stacks are small; root alone, for tests.
	 */
	static char text[2 + 4 + 1 + 2 * 1024 + 256];
	static uint8_t b[1024];
	unsigned n = 0, id = 0, idd = 0;
	int error;
	const char *p = text;

	text[0] = 0;
	error = sysctl_handle_string(oidp, text, sizeof(text), req);
	if (error != 0 || req->newptr == USER_ADDR_NULL) {
		return error;
	}
	if (proc_suser(current_proc()) != 0) {
		return EPERM;
	}
	while (*p == ' ') {
		p++;
	}
	while ((*p >= '0' && *p <= '9') || (*p >= 'a' && *p <= 'f') || (*p >= 'A' && *p <= 'F')) {
		id = id * 16 + (unsigned)(*p <= '9' ? *p - '0' : (*p | 0x20) - 'a' + 10);
		p++;
		idd++;
	}
	if (idd == 0 || id == 0 || id > 0xffff) {
		return EINVAL;
	}
	for (int half = -1; *p != 0; p++) {
		unsigned v;

		if (*p == ' ') {
			continue;
		}
		if (*p >= '0' && *p <= '9') {
			v = (unsigned)(*p - '0');
		} else if ((*p | 0x20) >= 'a' && (*p | 0x20) <= 'f') {
			v = (unsigned)((*p | 0x20) - 'a' + 10);
		} else {
			return EINVAL;
		}
		if (half < 0) {
			half = (int)v;
		} else {
			if (n >= sizeof(b)) {
				return EINVAL;
			}
			b[n++] = (uint8_t)(half << 4 | v);
			half = -1;
		}
		if (p[1] == 0 && half >= 0) {
			return EINVAL;  /* (an odd number of digits) */
		}
	}
	sit_test_id = id;
	return sit_request(id, n ? b : NULL, n) ? 0 : EIO;
}
/*
 * (12-20) The modem's AT commands: umts_router, raw channel 21 (the Pixel's device tree). kern.hakios.modem_at="AT+CEREG?"
 * (root) sends one; its answer is printed by at_say() with every quoted field blanked (areas, cells) and every run of 4 or
 * more digits masked. Commands that would say the card's or the phone's numbers are refused here.
 */
#define CH_AT                   21u

static int
at_test_sysctl SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	char text[96] = "";
	static uint8_t line[100];
	int error = sysctl_handle_string(oidp, text, sizeof(text) - 2, req);
	size_t n;

	if (error != 0 || req->newptr == USER_ADDR_NULL) {
		return error;
	}
	if (proc_suser(current_proc()) != 0) {
		return EPERM;
	}
	for (size_t i = 0; text[i] != 0; i++) {
		if (strncasecmp(text + i, "CGSN", 4) == 0 || strncasecmp(text + i, "CIMI", 4) == 0 || strncasecmp(text + i, "CCID", 4) == 0 ||
		    strncasecmp(text + i, "ICCID", 5) == 0 || strncasecmp(text + i, "CNUM", 4) == 0 || strncasecmp(text + i, "GSN", 3) == 0 ||
		    strncasecmp(text + i, "IMEI", 4) == 0 || strncasecmp(text + i, "NV", 2) == 0) {
			return EPERM;
		}
	}
	n = strlcpy((char *)line, text, sizeof(line) - 1);
	line[n++] = '\r';
	if (!frame_put(&RAW_TX, CH_AT, line, (uint32_t)n, NULL, 0)) {
		return EIO;
	}
	message(MSG_SEND_RAW);
	printf("modem: at: sent %s\n", text);
	return 0;
}
SYSCTL_PROC(_kern_hakios, OID_AUTO, modem_at, CTLTYPE_STRING | CTLFLAG_RW | CTLFLAG_LOCKED, NULL, 0, at_test_sysctl, "A",
    "root, a test: one AT command to the modem; the answer, masked, is in the log");

/* an AT answer, line by line: quoted fields blanked, 4+ digit runs masked */
static void
at_say(const uint8_t *p, uint32_t len)
{
	static char out[160];
	uint32_t k = 0;
	bool quoted = false;

	for (uint32_t i = 0; i <= len; i++) {
		char c = i < len ? (char)p[i] : '\n';

		if (c == '\r' || c == '\n' || k >= sizeof(out) - 2) {
			out[k] = 0;
			if (k > 0) {
				uint32_t run = 0;

				for (uint32_t j = 0; j <= k; j++) {
					if (j < k && out[j] >= '0' && out[j] <= '9') {
						run++;
					} else {
						if (run >= 4) {
							memset(out + j - run, '#', run);
						}
						run = 0;
					}
				}
				printf("modem: at: %s\n", out);
			}
			k = 0;
			quoted = false;
			continue;
		}
		if (c == '"') {
			quoted = !quoted;
			if (quoted) {
				out[k++] = '"';
				out[k++] = '-';
			} else {
				out[k++] = '"';
			}
			continue;
		}
		if (!quoted && c >= 0x20 && c < 0x7f) {
			out[k++] = c;
		}
	}
}

SYSCTL_PROC(_kern_hakios, OID_AUTO, modem_sit, CTLTYPE_STRING | CTLFLAG_RW | CTLFLAG_LOCKED, NULL, 0, sit_test_sysctl, "A",
    "root, a test: one SIT request, \"ID [BYTE ...]\" in hex; the answer is in the log");

/* the APN the phone attaches to LTE with (boot-arg modem_apn=, or kern.hakios.modem_apn live); none: not said */
static void attach_apn_send(void);

/*
 * (12-21) The rest of stock's start-up once the radio is on, in its order (Trijal Saha's mm-sit-boot-config.c, from
 * captures of the Tensor G4's own Android): its queries, SGC, TTY, three JSON switches, cell broadcast off, the
 * SIM's network code as "open carrier info", data allowed, mobile data on, NR mode 0, VoNR on, the network types,
 * fast dormancy. Sent after the radio-on and before the attach APN (4 s later). Boot-arg modem_stock=0: not sent.
 */
static unsigned modem_stock = 1;
static char modem_mccmnc[8] = "311480";

static void
stock_block_send(void)
{
	static const uint16_t queries[] = { 0x0400, 0x0403, 0x070c, 0x0711, 0x0718, 0x0810, 0x091b, 0x0957, 0x0615, 0x0615 };
	static const uint8_t sgc[12] = { 1, 1 }, one[1] = { 1 }, zero1[1] = { 0 }, zero4[4] = { 0 };
	static const char e0[] = "{\"enable\":0}", e1[] = "{\"enabled\":1}", nr[] = "{\"mode\":0}";
	static const uint8_t vonr[4] = { 1, 0, 0, 0 }, dormancy[4] = { 10, 10, 10, 10 };
	const uint8_t types[4] = { rat_mask & 0xff, (rat_mask >> 8) & 0xff, (rat_mask >> 16) & 0xff, rat_mask >> 24 };
	uint8_t carrier[10] = { 0 }, data_state[2] = { (uint8_t)ril_stack, 1 };

	if (!modem_stock) {
		return;
	}
	for (unsigned i = 0; i < sizeof(queries) / sizeof(queries[0]); i++) {
		(void)sit_request(queries[i], NULL, 0);
	}
	(void)sit_request(0x0404, sgc, sizeof(sgc));
	(void)sit_request(0x0c20, one, 1);
	(void)sit_request(0x0c33, zero1, 1);
	(void)sit_request(0x0903, zero4, 4);
	(void)sit_request(0x0413, NULL, 0);
	(void)sit_request(0x097b, (const uint8_t *)e0, sizeof(e0));
	(void)sit_request(0x097e, (const uint8_t *)e0, sizeof(e0));
	(void)sit_request(0x096d, (const uint8_t *)e1, sizeof(e1));
	(void)sit_request(0x0107, zero4, 4);
	strlcpy((char *)carrier, modem_mccmnc, sizeof(carrier));
	(void)sit_request(0x090d, carrier, sizeof(carrier));
	(void)sit_request(0x0761, NULL, 0);
	(void)sit_request(SIT_ALLOW_DATA, one, 1);
	(void)sit_request(0x0625, data_state, sizeof(data_state));
	(void)sit_request(0x1307, NULL, 0);
	for (unsigned i = 0; i < 2; i++) {
		(void)sit_request(0x0760, (const uint8_t *)nr, sizeof(nr));
	}
	for (unsigned i = 0; i < 3; i++) {
		(void)sit_request(0x0954, vonr, sizeof(vonr));
	}
	(void)sit_request(0x0755, NULL, 0);
	for (unsigned i = 0; i < 3; i++) {
		(void)sit_request(0x074f, types, sizeof(types));
	}
	(void)sit_request(0x0605, dormancy, sizeof(dormancy));
	printf("modem: stock's radio-on block sent (network code %s)\n", modem_mccmnc);
}

/* (12-21) after a radio-on, as stock: "data allowed" twice more, and the attach APN about four seconds later */
static uint64_t attach_due_ms;

/*
 * (12-21) The carrier's APN list, as Android registers it before the radio (Trijal Saha's samsung-sit: the CP takes
 * the attach and the IMS context from this list). Verizon's, and the card's own attach APN as the default one. Layout
 * (after the 12-byte header): u32 profile id (all ones: the CP picks), apn[101], pdp, roaming pdp, auth, user[50],
 * password[50], 1 + 8 bytes, u32 wait, u8 enabled, u32 APN types (Android's bits), u32 bearers, u32 reserved.
 */
static void
data_profiles_send(void)
{
	/*
	 * (12-21) Stock's BuildSetDataProfile (omamobile data_call.profile_payload): Android's profile IDs (0 internet,
	 * 2 IMS, 3 FOTA, 4 CBS), 20 connections in 300 s, bearer 0 = any. Ours had ID -1, limits 0 and a bearer mask:
	 * the 5400 refused every one (error 2), so the modem had no profile to attach with.
	 */
	static const struct { uint32_t id; const char *apn; uint32_t types; } list[] = {
		{ 0, "TRACFONE.VZWENTP", 0x1 | 0x4 | 0x8 },     /* default, supl, dun */
		{ 2, "IMS", 0x40 | 0x100 },                     /* ims + initial attach */
		{ 3, "VZWADMIN", 0x20 },                        /* fota */
		{ 4, "VZWAPP", 0x2 | 0x80 },                    /* mms, cbs */
	};
	static uint8_t profile[234];

	for (unsigned i = 0; i < sizeof(list) / sizeof(list[0]); i++) {
		const uint32_t conns_time = 300, conns = 20;

		bzero(profile, sizeof(profile));
		memcpy(profile, &list[i].id, 4);
		strlcpy((char *)profile + 4, list[i].apn, 101);
		profile[0x75 - 12] = 3;         /* IPv4v6, home and roaming */
		profile[0x76 - 12] = 3;
		memcpy(profile + 0xdd - 12, &conns_time, 4);
		memcpy(profile + 0xe1 - 12, &conns, 4);
		profile[0xe9 - 12] = 1;         /* enabled */
		memcpy(profile + 0xea - 12, &list[i].types, 4);
		(void)sit_request(SIT_SET_DATA_PROFILE, profile, sizeof(profile));
	}
	printf("modem: the carrier's APN list given\n");
}

static void
radio_on_said(void)
{
	static const uint8_t allow[1] = { 1 };

	(void)sit_request(SIT_ALLOW_DATA, allow, sizeof(allow));
	(void)sit_request(SIT_ALLOW_DATA, allow, sizeof(allow));
	stock_block_send();
	attach_due_ms = now_ms() + 4000;
}

static void
attach_apn_send(void)
{
	static uint8_t apn[239];

	if (attach_apn[0] == 0) {
		return;
	}
	bzero(apn, sizeof(apn));
	apn[0] = 1;
	apn[1] = 0x0e;
	strlcpy((char *)apn + 4, attach_apn, 100);
	apn[206] = 3;           /* (IPv4 and IPv6, at home and roaming) */
	apn[207] = 0;           /* (12-21: 207 and 237 are the P-CSCF requests, home and roaming; stock asks none) */
	apn[236] = 3;           /* (the roaming protocol) */
	apn[237] = 0;
	if (strcasecmp(attach_apn, "IMS") == 0) {
		/*
		 * (12-21) Verizon attaches only on its IMS APN: stock (omamobile data_call.initial_attach ims=True) marks the
		 * APN type IMS and asks the P-CSCF, home and roaming. Sent as a default APN, every fresh attach got cause 27.
		 */
		apn[3] = 1;
		apn[207] = apn[237] = 3;
	}
	(void)sit_request(SIT_SET_INITIAL_ATTACH_APN, apn, sizeof(apn));
	printf("modem: the attach APN: %s\n", attach_apn);
}

static int
apn_sysctl SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	char text[64];
	int error;

	strlcpy(text, attach_apn, sizeof(text));
	error = sysctl_handle_string(oidp, text, sizeof(text), req);
	if (error != 0 || req->newptr == USER_ADDR_NULL) {
		return error;
	}
	if (proc_suser(current_proc()) != 0) {
		return EPERM;
	}
	strlcpy(attach_apn, text, sizeof(attach_apn));
	attach_apn_send();
	return 0;
}
SYSCTL_PROC(_kern_hakios, OID_AUTO, modem_apn, CTLTYPE_STRING | CTLFLAG_RW | CTLFLAG_LOCKED, NULL, 0, apn_sysctl, "A",
    "root: the APN to attach to LTE with; written: sent to the modem at once");

SYSCTL_PROC(_kern_hakios, OID_AUTO, modem_slot_map, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_ANYBODY | CTLFLAG_LOCKED, &slot_map, 0, slot_map_sysctl, "I",
    "root: which physical SIM slot each stack has: 12, 21; 3: ask");
SYSCTL_PROC(_kern_hakios, OID_AUTO, modem_card_power, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_ANYBODY | CTLFLAG_LOCKED, &card_power, 1, slot_map_sysctl, "I",
    "root: a SIM card's power: 10, 11, 20, 21");

static void
slot_send(void)
{
	unsigned map = slot_map, power = card_power;

	slot_map = card_power = 0;
	if (power != 0) {
		uint8_t p = (uint8_t)(power % 10);

		(void)slot_request(power / 10 - 1, SIT_SET_SIM_CARD_POWER, &p, 1);
	}
	if (map == 12 || map == 21) {
		const uint8_t to[9] = { 2, map == 12 ? 0 : 1, 0, map == 12 ? 1 : 0, 0 };        /* (a slot and its port, a stack) */

		(void)slot_request(0, SIT_SET_LOGICAL_TO_PHYSICAL_SLOT_MAPPING, to, sizeof(to));
	}
	if (map != 0) {
		(void)slot_request(0, SIT_GET_SLOT_STATUS, NULL, 0);
	}
}

/* the physical slots said: how many, then four places of 105 bytes (65 in the older form). The card's number and the
 * eSIM chip's are in it: only their lengths are said */
static void
slots_say(const uint8_t *d, uint32_t n)
{
	uint32_t each = n >= 1 + 4 * 105 ? 105 : 65;

	if (n < 1 + each) {
		printf("modem: %u: the SIM slots: an answer of %u bytes\n", step, n);
		return;
	}
	for (unsigned i = 0; i < d[0] && i < 4 && 1 + (i + 1) * each <= n; i++) {
		const uint8_t *s = d + 1 + i * each;

		if (each == 105) {
			printf("modem: %u: SIM slot %u: card state %u (0 absent, 1 present, 2 error), answer to reset %u bytes, eSIM number %u bytes, %u port%s; "
			    "the first: card number %u bytes, stack %d, state %u\n", step, i + 1, s[0], s[1], s[35], s[52], s[52] == 1 ? "" : "s", s[53],
			    s[53 + 11] == 0xff ? 0 : s[53 + 11] + 1, s[53 + 12]);
		} else {
			printf("modem: %u: SIM slot %u: card state %u (0 absent, 1 present, 2 error), slot state %u, answer to reset %u bytes, card number %u "
			    "bytes, eSIM number %u bytes, stack %d\n", step, i + 1, s[0], s[1], s[2], s[37], s[48], s[36] == 0xff ? 0 : s[36] + 1);
		}
	}
}

/* a message of either stack about its card, before the followed one's is understood; true: it is the followed stack's */
static bool
slot_follow(unsigned stack, unsigned type, unsigned id, const uint8_t *d, uint32_t n)
{
	if ((type == 1 && id == SIT_GET_SLOT_STATUS || type == 2 && id == SIT_IND_SIM_SLOT_STATUS_CHANGED) && n >= 1) {
		slots_say(d, n);
	}
	if (type == 1 && id == SIT_GET_SIM_STATUS && n >= 3) {
		int state = d[0] == 3 ? 1 : d[0];

		state = state == 1 && d[2] == 0 ? 9 : state;
		if (state != slot_card[stack]) {
			printf("modem: %u: SIM stack %u: card state %d (0 absent, 1 present, 2 error, 9 a chip with no profile), %u applications\n", step,
			    stack + 1, state, d[2]);
		}
		slot_card[stack] = state;
		if (modem_slot == 0 && stack != ril_stack && state == 1 && slot_card[ril_stack] != 1 && slot_card[ril_stack] != -1) {
			ril_stack = stack;
			allow_said = false;
			cellular_sim = -1;
			printf("modem: %u: SIM stack %u is followed from here\n", step, stack + 1);
			(void)sit_request(SIT_GET_RADIO_POWER, NULL, 0);
		} else if (stack == ril_stack && state != 1) {
			allow_said = false;     /* (12-20) a card taken out: the next one gets the networks, data modem and APN said again */
			(void)slot_request(1 - stack, SIT_GET_SIM_STATUS, NULL, 0);
		}
	} else if (type == 2 && id == SIT_IND_SIM_STATUS_CHANGED && stack != ril_stack) {
		(void)slot_request(stack, SIT_GET_SIM_STATUS, NULL, 0);
	}
	return stack == ril_stack;
}

/*
 * (11-19) THE CARRIER'S CONFIGURATION. Once the modem knows whose card it has it says so (indication 0x4602: ICCID, IMSI,
 * the network's name -- never printed) and waits to be told the carrier's configuration: request 0x4600 with the
 * directory "/vendor/firmware/carrierconfig" and the 20-byte name of that carrier's manifest; it then reads
 * /vendor/firmware/carrierconfig/manifests/<name in hex> through the file service (below) and applies it. WITHOUT THIS
 * THE MODEM MEASURED GSM ALONE and registered nowhere, where Android's goes GSM, UMTS, LTE within eight seconds of the
 * PIN -- its trace has the exchange right after the PIN, and once at the start for the stack without a card (the
 * default manifest). The manifests and which network takes which are fw/carrierconfig.pack of the image
 * (devices/akita/tools/mkcarrierpack.py, out of Android's /vendor/firmware/carrierconfig).
 */
static const uint8_t *carrier_pack;
static uint64_t carrier_pack_size;

static bool
carrier_pack_there(void)
{
	static bool looked;

	if (!looked) {
		looked = true;
		carrier_pack = nv_file("carrierconfig.pack", 16, &carrier_pack_size);
		if (carrier_pack == NULL || carrier_pack_size < 16 || memcmp(carrier_pack, "HKCC0001", 8) != 0) {
			printf("modem: %u: no carrierconfig.pack in " NV_DIR ": the modem keeps its own defaults (GSM alone)\n", step);
			carrier_pack = NULL;
		}
	}
	return carrier_pack != NULL;
}

/* the manifest (its 20-byte name) of the network NUMBER (5 or 6 digits; "" or unknown: the default's) */
static const uint8_t *
carrier_manifest_of(const char *number)
{
	uint32_t networks;
	const uint8_t *found = NULL;

	if (!carrier_pack_there()) {
		return NULL;
	}
	memcpy(&networks, carrier_pack + 8, 4);
	if (16 + 28ull * networks > carrier_pack_size || networks == 0) {
		return NULL;
	}
	for (unsigned digits = 6; digits >= 5 && found == NULL && number[0] != 0; digits--) {
		for (uint32_t i = 1; i < networks; i++) {
			const char *n = (const char *)carrier_pack + 16 + 28 * i;

			if (strnlen(n, 8) == digits && strncmp(n, number, digits) == 0) {
				found = (const uint8_t *)n + 8;
				break;
			}
		}
	}
	return found != NULL ? found : carrier_pack + 16 + 8;  /* (the first entry: everybody else's) */
}

/* a manifest's bytes by its name in hex (40 characters) */
static const uint8_t *
carrier_manifest_bytes(const char *hex, uint32_t *size)
{
	uint32_t networks, manifests;
	uint8_t name[20];

	if (!carrier_pack_there()) {
		return NULL;
	}
	for (int i = 0; i < 20; i++) {
		int hi = hex[2 * i], lo = hex[2 * i + 1];

		hi = hi >= '0' && hi <= '9' ? hi - '0' : hi >= 'a' && hi <= 'f' ? hi - 'a' + 10 : -1;
		lo = lo >= '0' && lo <= '9' ? lo - '0' : lo >= 'a' && lo <= 'f' ? lo - 'a' + 10 : -1;
		if (hi < 0 || lo < 0) {
			return NULL;
		}
		name[i] = (uint8_t)(hi << 4 | lo);
	}
	memcpy(&networks, carrier_pack + 8, 4);
	memcpy(&manifests, carrier_pack + 12, 4);
	for (uint32_t i = 0; i < manifests && 16 + 28ull * networks + 28ull * (i + 1) <= carrier_pack_size; i++) {
		const uint8_t *e = carrier_pack + 16 + 28 * networks + 28 * i;
		uint32_t offset, bytes;

		memcpy(&offset, e + 20, 4);
		memcpy(&bytes, e + 24, 4);
		if (memcmp(e, name, 20) == 0 && (uint64_t)offset + bytes <= carrier_pack_size) {
			*size = bytes;
			return carrier_pack + offset;
		}
	}
	return NULL;
}

/* the modem said whose card a stack has (D: the indication's bytes; the IMSI is 15 digits at +25, none without a card) */
static void
carrier_answer(unsigned channel, const uint8_t *d, uint32_t n)
{
	static uint8_t request[12 + 520];
	static uint16_t token = 0x4000;
	char number[8] = "";
	const uint8_t *manifest;

	if (n >= 25 + 6) {
		for (unsigned i = 0; i < 6 && d[25 + i] >= '0' && d[25 + i] <= '9'; i++) {
			number[i] = (char)d[25 + i];
		}
	}
	printf("modem: %u: SIM stack %u: its card %s\n", step, channel - CH_RIL + 1, number[0] != 0 ? "has a subscriber (not shown)" : "has none");
	if (channel == CH_RIL + ril_stack) {
		/* (the carrier's name as the card or the modem's table has it, a byte and then the text at +57: what the status
		 * bar shows when the network gives only its number) */
		size_t k = 0;

		for (unsigned i = 58; i < n && i < 58 + sizeof(carrier_name) - 1 && d[i] >= 0x20 && d[i] < 0x7f; i++) {
			carrier_name[k++] = (char)d[i];
		}
		carrier_name[k] = 0;
		strlcpy(carrier_number, number, sizeof(carrier_number));
	}
	if (strcmp(cc_override, "none") == 0) {   /* (12-21) modem_cc=none: no manifest at all, as omamobile's RIL by default */
		printf("modem: %u: SIM stack %u: no carrier manifest told (modem_cc=none)\n", step, channel - CH_RIL + 1);
		return;
	}
	if ((manifest = carrier_manifest_of(number)) == NULL) {
		return;
	}
	/*
	 * (12-20) boot-arg modem_cc=<the manifest's 40 hex digits>: our card's stack takes that carrier's instead. The network's
	 * number alone picks its owner (311480: Verizon's own), but a reseller's card on it (Tracfone: GID1 BA0127..., carrier
	 * 10008) has its own manifest, and Verizon's had the phone try 5G standalone and be refused (#27) and nothing else.
	 */
	if (channel == CH_RIL + ril_stack && number[0] != 0 && cc_override[0] != 0) {
		static uint8_t name[20];
		uint32_t size;
		bool good = carrier_manifest_bytes(cc_override, &size) != NULL;

		for (int i = 0; good && i < 20; i++) {
			int hi = cc_override[2 * i], lo = cc_override[2 * i + 1];

			hi = hi >= '0' && hi <= '9' ? hi - '0' : hi >= 'a' && hi <= 'f' ? hi - 'a' + 10 : -1;
			lo = lo >= '0' && lo <= '9' ? lo - '0' : lo >= 'a' && lo <= 'f' ? lo - 'a' + 10 : -1;
			good = hi >= 0 && lo >= 0;
			name[i] = (uint8_t)(hi << 4 | lo);
		}
		if (good) {
			manifest = name;
			printf("modem: %u: SIM stack %u: the carrier's manifest as modem_cc says\n", step, channel - CH_RIL + 1);
		} else {
			printf("modem: %u: modem_cc: no such manifest in the pack, the network's own kept\n", step);
		}
	}
	bzero(request, sizeof(request));
	request[2] = (uint8_t)SIT_OEM_SET_CARRIER_CONFIG;
	request[3] = (uint8_t)(SIT_OEM_SET_CARRIER_CONFIG >> 8);
	request[4] = (uint8_t)sizeof(request);
	request[5] = (uint8_t)(sizeof(request) >> 8);
	token++;
	request[6] = (uint8_t)token;
	request[7] = (uint8_t)(token >> 8);
	request[12] = 30;
	memcpy(request + 12 + 4, "/vendor/firmware/carrierconfig", 30);
	request[12 + 260] = 20;
	memcpy(request + 12 + 264, manifest, 20);
	if (frame_put(&FMT_TX, (uint8_t)channel, request, 12, request + 12, 520)) {
		message(MSG_SEND_FMT);
	}
	printf("modem: %u: SIM stack %u: the carrier's configuration told: manifest %02x%02x%02x%02x... (%s)\n", step, channel - CH_RIL + 1,
	    manifest[0], manifest[1], manifest[2], manifest[3], number[0] != 0 ? "the card's network's" : "no card: the default");
}

/*
 * (12-19) THE MODEM'S QUESTIONS. Channels 130 and 132 (Android's /dev/oem_ipc1 and oem_ipc3) carry Pigweed RPC, answered
 * there by Google's shared_modem_platform: a property, the temperature, a file. Left without a word the modem waits 5 s
 * for each -- and lets our own requests lie meanwhile -- and asks three times. What is not served here is therefore
 * declined at once, as Pigweed's own server does for a service it has not got: SERVER_ERROR, NOT_FOUND.
 * A packet is a protobuf: 1 type, 2 channel, 3 service, 4 method (fixed32), 5 payload, 6 status, 7 call; bare, or in an
 * HDLC frame (0x7e, address, control, packet, CRC-32, 0x7e; 0x7d escapes).
 */
struct rpc_packet {
	uint32_t type, channel, service, method, payload, status, call, payload_at;
	bool framed;
	uint8_t address[2], address_len, control;
};
enum { RPC_REQUEST = 0, RPC_SERVER_ERROR = 5, RPC_NOT_FOUND = 5 };

static uint32_t
rpc_crc(const uint8_t *p, uint32_t n)
{
	uint32_t crc = 0xffffffffu;

	while (n-- != 0) {
		crc ^= *p++;
		for (unsigned b = 0; b < 8; b++) {
			crc = crc >> 1 ^ (0xedb88320u & (0u - (crc & 1)));
		}
	}
	return ~crc;
}

static bool
rpc_varint(const uint8_t *p, uint32_t n, uint32_t *at, uint64_t *value)
{
	*value = 0;
	for (unsigned shift = 0; shift < 64 && *at < n; shift += 7) {
		uint8_t b = p[(*at)++];

		*value |= (uint64_t)(b & 0x7f) << shift;
		if ((b & 0x80) == 0) {
			return true;
		}
	}
	return false;
}

/* p is changed (an HDLC frame's escapes are taken out in place) */
static bool
rpc_read(uint8_t *p, uint32_t n, struct rpc_packet *r)
{
	uint32_t at = 0;
	bool service = false, method = false;

	memset(r, 0, sizeof(*r));
	if (n >= 8 && p[0] == 0x7e) {
		uint32_t m = 0, i = 1;

		for (; i < n && p[i] != 0x7e; i++) {
			if (p[i] == 0x7d) {
				if (++i >= n) {
					return false;
				}
				p[m++] = p[i] ^ 0x20;
			} else {
				p[m++] = p[i];
			}
		}
		if (i >= n || m < 7) {
			return false;
		}
		m -= 4;
		if (rpc_crc(p, m) != ((uint32_t)p[m] | (uint32_t)p[m + 1] << 8 | (uint32_t)p[m + 2] << 16 | (uint32_t)p[m + 3] << 24)) {
			return false;
		}
		r->framed = true;
		do {
			if (r->address_len == 2 || at >= m) {
				return false;
			}
			r->address[r->address_len++] = p[at];
		} while ((p[at++] & 1) == 0);
		if (at >= m) {
			return false;
		}
		r->control = p[at++];
		n = m;
	}
	while (at < n) {
		uint64_t key, value = 0;

		if (!rpc_varint(p, n, &at, &key)) {
			return false;
		}
		switch (key & 7) {
		case 0:
			if (!rpc_varint(p, n, &at, &value)) {
				return false;
			}
			break;
		case 5:
			if (n - at < 4) {
				return false;
			}
			value = (uint32_t)p[at] | (uint32_t)p[at + 1] << 8 | (uint32_t)p[at + 2] << 16 | (uint32_t)p[at + 3] << 24;
			at += 4;
			break;
		case 2:
			if (!rpc_varint(p, n, &at, &value) || value > n - at) {
				return false;
			}
			if (key == (5 << 3 | 2)) {
				r->payload_at = at;
			}
			at += (uint32_t)value;
			break;
		default:
			return false;
		}
		switch (key) {
		case 1 << 3: r->type = (uint32_t)value; break;
		case 2 << 3: r->channel = (uint32_t)value; break;
		case 3 << 3 | 5: r->service = (uint32_t)value; service = true; break;
		case 4 << 3 | 5: r->method = (uint32_t)value; method = true; break;
		case 5 << 3 | 2: r->payload = (uint32_t)value; break;
		case 6 << 3: r->status = (uint32_t)value; break;
		case 7 << 3: r->call = (uint32_t)value; break;
		default: break;
		}
	}
	return service && method;
}

static uint32_t
rpc_put_varint(uint8_t *out, uint32_t at, uint32_t value)
{
	for (; value >= 0x80; value >>= 7) {
		out[at++] = (uint8_t)(value | 0x80);
	}
	out[at++] = (uint8_t)value;
	return at;
}

/* the refusal of a request, framed as the request was; out: RPC_REFUSAL bytes */
#define RPC_REFUSAL 96
static uint32_t
rpc_refusal(const struct rpc_packet *r, uint8_t *out)
{
	uint8_t raw[48];
	uint32_t n = 0, m = 0;

	for (unsigned i = 0; r->framed && i < r->address_len; i++) {
		raw[n++] = r->address[i];
	}
	if (r->framed) {
		raw[n++] = r->control;
	}
	raw[n++] = 1 << 3;
	raw[n++] = RPC_SERVER_ERROR;
	raw[n++] = 2 << 3;
	n = rpc_put_varint(raw, n, r->channel);
	for (unsigned f = 3; f <= 4; f++) {
		uint32_t id = f == 3 ? r->service : r->method;

		raw[n++] = (uint8_t)(f << 3 | 5);
		for (unsigned b = 0; b < 4; b++) {
			raw[n++] = (uint8_t)(id >> (8 * b));
		}
	}
	raw[n++] = 6 << 3;
	raw[n++] = RPC_NOT_FOUND;
	if (r->call != 0) {
		raw[n++] = 7 << 3;
		n = rpc_put_varint(raw, n, r->call);
	}
	if (!r->framed) {
		memcpy(out, raw, n);
		return n;
	}
	{
		uint32_t crc = rpc_crc(raw, n);

		for (unsigned b = 0; b < 4; b++) {
			raw[n++] = (uint8_t)(crc >> (8 * b));
		}
	}
	out[m++] = 0x7e;
	for (uint32_t i = 0; i < n; i++) {
		if (raw[i] == 0x7e || raw[i] == 0x7d) {
			out[m++] = 0x7d;
			out[m++] = raw[i] ^ 0x20;
		} else {
			out[m++] = raw[i];
		}
	}
	out[m++] = 0x7e;
	return m;
}

/*
 * Channel 130 carries Google's older ModemSvcMessage: 1 type (1 request, 2 response), 2 message id (fixed32), 3 token
 * (fixed32), 4 result, and one message of a kind (5 ... 13). Kind 7 is a property of Android's: 1 read {1 name}, 2 its
 * answer {1 value}, 3 write {1 name, 2 value}, 4 its answer. A property nobody set is answered as Android does: result
 * 7 AND an empty value, both written out (fields left out because they are 0 or empty: the modem does not take the
 * answer and waits its 5 s). A write is confirmed and not kept; any other request ends in INTERNAL_ERROR.
 */
struct svc_message {
	uint32_t type, id, token, kind, what;
	const uint8_t *name, *value;
	uint32_t name_len, value_len;
};

/* a field that holds bytes, at p[*at]: its number and where they are; other fields: len 0, value */
static bool
svc_field(const uint8_t *p, uint32_t n, uint32_t *at, uint32_t *number, const uint8_t **bytes, uint32_t *len, uint32_t *value)
{
	uint64_t key, v = 0;

	*bytes = NULL;
	*len = 0;
	*value = 0;
	if (!rpc_varint(p, n, at, &key) || key >> 3 == 0 || key >> 3 > 1000) {
		return false;
	}
	*number = (uint32_t)(key >> 3);
	switch (key & 7) {
	case 0:
		if (!rpc_varint(p, n, at, &v)) {
			return false;
		}
		*value = (uint32_t)v;
		return true;
	case 5:
		if (n - *at < 4) {
			return false;
		}
		*value = (uint32_t)p[*at] | (uint32_t)p[*at + 1] << 8 | (uint32_t)p[*at + 2] << 16 | (uint32_t)p[*at + 3] << 24;
		*at += 4;
		return true;
	case 2:
		if (!rpc_varint(p, n, at, &v) || v > n - *at) {
			return false;
		}
		*bytes = p + *at;
		*len = (uint32_t)v;
		*at += (uint32_t)v;
		return true;
	default:
		return false;
	}
}

static bool
svc_read(const uint8_t *p, uint32_t n, struct svc_message *m)
{
	uint32_t at = 0, number, len, value, body_len = 0;
	const uint8_t *bytes, *body = NULL;

	memset(m, 0, sizeof(*m));
	while (at < n) {
		if (!svc_field(p, n, &at, &number, &bytes, &len, &value)) {
			return false;
		}
		if (number == 1) {
			m->type = value;
		} else if (number == 2) {
			m->id = value;
		} else if (number == 3) {
			m->token = value;
		} else if (number >= 5 && bytes != NULL) {
			m->kind = number;
			body = bytes;
			body_len = len;
		}
	}
	if (m->type < 1 || m->type > 3 || m->kind == 0) {
		return false;
	}
	at = 0;
	if (body_len == 0) {
		return true;
	}
	if (!svc_field(body, body_len, &at, &m->what, &bytes, &len, &value)) {
		return false;
	}
	if (m->kind == 7 && bytes != NULL && len != 0) {
		body = bytes;
		body_len = len;
		at = 0;
		if (!svc_field(body, body_len, &at, &number, &bytes, &len, &value)) {
			return false;
		}
		if (number == 1 && bytes != NULL) {
			m->name = bytes;
			m->name_len = len;
			if (at < body_len && svc_field(body, body_len, &at, &number, &bytes, &len, &value) && number == 2 && bytes != NULL) {
				m->value = bytes;
				m->value_len = len;
			}
		}
	}
	return true;
}

#define SVC_ANSWER 24
static uint32_t
svc_answer(const struct svc_message *m, uint8_t *out)
{
	uint32_t n = 0;

	out[n++] = 1 << 3;
	out[n++] = 2;
	for (unsigned f = 2; f <= 3; f++) {
		uint32_t v = f == 2 ? m->id : m->token;

		out[n++] = (uint8_t)(f << 3 | 5);
		for (unsigned b = 0; b < 4; b++) {
			out[n++] = (uint8_t)(v >> (8 * b));
		}
	}
	out[n++] = 4 << 3;
	if (m->kind == 7 && m->what == 1 && carrier_id[0] != 0 && m->name != NULL && m->name_len == 32 &&
	    memcmp(m->name, "vendor.ril.modem.cfg.carrier_id", 31) == 0 && m->name[31] == (uint8_t)('0' + ril_stack)) {
		uint32_t len = (uint32_t)strlen(carrier_id);

		/* (12-20) our card's stack: Android's carrier number, as rild sets it: result 0, kind 7 { 2 answer { 1 value } } */
		out[n++] = 0;
		out[n++] = 7 << 3 | 2;
		out[n++] = (uint8_t)(len + 4);
		out[n++] = 2 << 3 | 2;
		out[n++] = (uint8_t)(len + 2);
		out[n++] = 1 << 3 | 2;
		out[n++] = (uint8_t)len;
		memcpy(out + n, carrier_id, len);
		n += len;
	} else if (m->kind == 7 && m->what == 1) {
		out[n++] = 7;
		out[n++] = 7 << 3 | 2;
		out[n++] = 4;
		out[n++] = 2 << 3 | 2;
		out[n++] = 2;
		out[n++] = 1 << 3 | 2;
		out[n++] = 0;
	} else if (m->kind == 7 && m->what == 3) {
		out[n++] = 0;
		out[n++] = 7 << 3 | 2;
		out[n++] = 2;
		out[n++] = 4 << 3 | 2;
		out[n++] = 0;
	} else {
		out[n++] = 5;
	}
	return n;
}

static unsigned int rpc_answer = 1;
SYSCTL_UINT(_kern_hakios, OID_AUTO, modem_answer, CTLFLAG_RW | CTLFLAG_LOCKED, &rpc_answer, 0, "1: the modem's questions for Android's services are declined at once");

/*
 * (12-21) the modem's own log, gems.gipc.UserspaceLog.SentLog (0x4e39c4ae / 0x0500bd5b, a client stream): its readable
 * runs said, digits of four or more masked, and a line naming a subscriber's or a place's number left out altogether
 */
static uint32_t mlog_lines;

static bool
mlog_has(const char *h, const char *n)
{
	size_t nl_ = strlen(n);

	for (; *h != 0; h++) {
		if (strncmp(h, n, nl_) == 0) {
			return true;
		}
	}
	return false;
}

static void
mlog_say(const uint8_t *p, uint32_t len)
{
	static const char *const secret[] = { "IMSI", "imsi", "IMEI", "imei", "ICCID", "iccid", "MSISDN", "msisdn", "CELL", "cell_id",
		"cellId", "TAC", "tac", "PCI", "GCI", "ECI", "NCI", "LAT", "LON", "lat", "lon", "GUTI", "guti", "TMSI", "tmsi", "LOC", "SUPI", "SUCI",
		"PLMN_ID", "Phone", "phone", "MDN", "mdn" };
	char out[200];
	uint32_t k = 0;

	for (uint32_t i = 0; i <= len && mlog_lines < 600; i++) {
		char c = i < len ? (char)p[i] : 0;

		if (c >= 0x20 && c < 0x7f && k < sizeof(out) - 1) {
			out[k++] = c;
			continue;
		}
		out[k] = 0;
		if (k >= 6) {
			bool hide = false;
			uint32_t run = 0;

			for (unsigned s = 0; s < sizeof(secret) / sizeof(secret[0]); s++) {
				if (mlog_has(out, secret[s])) {
					hide = true;
				}
			}
			for (uint32_t j = 0; j <= k; j++) {
				if (j < k && ((out[j] >= '0' && out[j] <= '9') || (run > 0 && ((out[j] >= 'a' && out[j] <= 'f') || (out[j] >= 'A' && out[j] <= 'F'))))) {
					run++;
				} else {
					if (run >= 4) {
						memset(out + j - run, '#', run);
					}
					run = 0;
				}
			}
			if (!hide) {
				mlog_lines++;
				printf("modem: mlog: %s\n", out);
			}
		}
		k = 0;
	}
}

/*
 * (12-21) THE MODEM'S UE CAPABILITY FILES. The modem asks, on channel 132, gems.uecap_file.UecapFileService.Read
 * (0xe62d33e2 / 0x5b7866da) for files of Android's /vendor/firmware/uecapconfig: UecapFileReadRequest {1 size, 2 block_size,
 * 3 file_dir, 4 file_name}. Android's shared_modem_platform streams UecapFileReadResponse {1 offset, 2 data, 3 result,
 * 4 last_block} back, block by block (SERVER_STREAM), then ends the call (RESPONSE, OK). Declined, the modem had no
 * capabilities to attach with. The files: NV_DIR "uecap/", copied there from the phone's own vendor image.
 */
#define UECAP_BLOCK     1500u
#define RPC_RESPONSE    1u
#define RPC_SERVER_STREAM 7u     /* (pw_rpc packet.proto: 3 is the deprecated SERVER_STREAM_END) */
static uint32_t uecap_served, uecap_missing;
static unsigned uecap_mode;        /* (12-21) 0 stock's stream, 1 the same blocks as unary responses, 2 the old whole-file reply */
SYSCTL_UINT(_kern_hakios, OID_AUTO, modem_uecap, CTLFLAG_RW | CTLFLAG_LOCKED, &uecap_mode, 0, "uecap answer: 0 stream, 1 unary blocks, 2 whole file");
SYSCTL_UINT(_kern_hakios, OID_AUTO, modem_rat_mask, CTLFLAG_RW | CTLFLAG_LOCKED, &rat_mask, 0, "(12-21) 0x074f bitmap, also sent before the radio");
SYSCTL_UINT(_kern_hakios, OID_AUTO, modem_crash_after, CTLFLAG_RW | CTLFLAG_LOCKED, &crash_after_s, 0, "(12-21) seconds into step 9: the modem asked to stop and started again (1 = now)");
static char uecap_name[96];        /* (unary: one block per request; the next request for the same file goes on from here) */
static uint64_t uecap_next;

static uint32_t
rpc_build(const struct rpc_packet *r, uint32_t type, const uint8_t *payload, uint32_t payload_len, uint8_t *raw, uint8_t *out)
{
	uint32_t n = 0, m = 0;

	for (unsigned i = 0; r->framed && i < r->address_len; i++) {
		raw[n++] = r->address[i];
	}
	if (r->framed) {
		raw[n++] = r->control;
	}
	raw[n++] = 1 << 3;
	n = rpc_put_varint(raw, n, type);
	raw[n++] = 2 << 3;
	n = rpc_put_varint(raw, n, r->channel);
	for (unsigned f = 3; f <= 4; f++) {
		uint32_t id = f == 3 ? r->service : r->method;

		raw[n++] = (uint8_t)(f << 3 | 5);
		for (unsigned b = 0; b < 4; b++) {
			raw[n++] = (uint8_t)(id >> (8 * b));
		}
	}
	if (payload_len != 0) {
		raw[n++] = 5 << 3 | 2;
		n = rpc_put_varint(raw, n, payload_len);
		memcpy(raw + n, payload, payload_len);
		n += payload_len;
	}
	if (r->call != 0) {
		raw[n++] = 7 << 3;
		n = rpc_put_varint(raw, n, r->call);
	}
	if (!r->framed) {
		memcpy(out, raw, n);
		return n;
	}
	{
		uint32_t crc = rpc_crc(raw, n);

		for (unsigned b = 0; b < 4; b++) {
			raw[n++] = (uint8_t)(crc >> (8 * b));
		}
	}
	out[m++] = 0x7e;
	for (uint32_t i = 0; i < n; i++) {
		if (raw[i] == 0x7e || raw[i] == 0x7d) {
			out[m++] = 0x7d;
			out[m++] = raw[i] ^ 0x20;
		} else {
			out[m++] = raw[i];
		}
	}
	out[m++] = 0x7e;
	return m;
}

static void
uecap_serve(uint8_t channel, const struct rpc_packet *r, uint8_t *req, uint32_t req_len)
{
	char name[96] = "uecap/";
	uint32_t dir = 0, at = 0, pieces = 0, p = 0, len = 0, block = 0;
	uint64_t size = 0;
	uint8_t *file = NULL, *payload = NULL, *raw = NULL, *out = NULL;
	uint32_t payload_cap = 0, raw_cap = 0, out_cap = 0;
	bool name_ok = false;

	while (at < req_len) {
		uint64_t key, v = 0;

		if (!rpc_varint(req, req_len, &at, &key)) {
			break;
		}
		if ((key & 7) == 0) {
			if (!rpc_varint(req, req_len, &at, &v)) {
				break;
			}
			if ((key >> 3) == 3) {
				dir = (uint32_t)v;
			}
			if ((key >> 3) == 2) {
				block = (uint32_t)v;
			}
		} else if ((key & 7) == 2) {
			if (!rpc_varint(req, req_len, &at, &v) || v > req_len - at) {
				break;
			}
			if ((key >> 3) == 4 && v > 0 && v < sizeof(name) - 7) {
				name_ok = true;
				for (uint32_t i = 0; i < v; i++) {
					char c = (char)req[at + i];

					if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '-' ||
					    (c == '.' && i > 0))) {
						name_ok = false;
					}
					name[6 + i] = c;
					name[7 + i] = 0;
				}
			}
			at += (uint32_t)v;
		} else {
			break;
		}
	}
	if (name_ok) {
		file = nv_file(name, 1, &size);
	}
	/*
	 * (12-21, after Trijal08/exynos-modem's capture of stock) the answer is a stream: per block of the size the modem asked
	 * (block_size, 4000), one SERVER_STREAM packet whose payload is only field 1, the block's bytes -- no offset, no
	 * result, no last_block --, each in a whole frame of its own and with the request's call; then one bare RESPONSE that
	 * ends the read. The old answer (data in field 2, one response cut into standalone 1500-byte frames) was not read
	 * by the modem at all: it asked again and again (VZW_*.binarypb 10 times) and went on without its LTE capabilities.
	 */
	if (block == 0 || block > 4000) {
		block = 4000;
	}
	payload_cap = block + 16;
	raw_cap = payload_cap + 96;
	out_cap = 2 * raw_cap + 2;
	payload = kalloc_data(payload_cap, Z_WAITOK);
	raw = kalloc_data(raw_cap, Z_WAITOK);
	out = kalloc_data(out_cap, Z_WAITOK);
	if (payload == NULL || raw == NULL || out == NULL) {
		goto done;
	}
	if (uecap_mode == 2 && file != NULL) {
		uint8_t *whole = kalloc_data((uint32_t)size + 32, Z_WAITOK), *wraw = kalloc_data((uint32_t)size + 128, Z_WAITOK),
		    *wout = kalloc_data(2 * ((uint32_t)size + 128) + 2, Z_WAITOK);

		if (whole != NULL && wraw != NULL && wout != NULL) {
			p = 0;
			whole[p++] = 2 << 3 | 2;
			p = rpc_put_varint(whole, p, (uint32_t)size);
			memcpy(whole + p, file, size);
			p += (uint32_t)size;
			whole[p++] = 4 << 3;
			whole[p++] = 1;
			len = rpc_build(r, RPC_RESPONSE, whole, p, wraw, wout);
			for (uint32_t o = 0; o < len; o += 1500) {
				uint32_t k = len - o < 1500 ? len - o : 1500;

				if (!frame_put(&FMT_TX, channel, wout + o, 0, wout + o, k)) {
					break;
				}
				message(MSG_SEND_FMT);
				pieces++;
			}
		}
		if (whole != NULL) {
			kfree_data(whole, (uint32_t)size + 32);
		}
		if (wraw != NULL) {
			kfree_data(wraw, (uint32_t)size + 128);
		}
		if (wout != NULL) {
			kfree_data(wout, 2 * ((uint32_t)size + 128) + 2);
		}
		goto done;
	}
	if (file == NULL) {
		len = rpc_refusal(r, out);
		if (frame_put(&FMT_TX, channel, out, 0, out, len)) {
			message(MSG_SEND_FMT);
		}
		goto done;
	}
	for (uint64_t o = 0; o < size;) {
		uint32_t n = size - o < block ? (uint32_t)(size - o) : block;

		for (;;) {
			p = 0;
			payload[p++] = 1 << 3 | 2;
			p = rpc_put_varint(payload, p, n);
			memcpy(payload + p, file + o, n);
			p += n;
			len = rpc_build(r, uecap_mode == 1 ? RPC_RESPONSE : RPC_SERVER_STREAM, payload, p, raw, out);
			if (((FRAME_HEADER + len + 7) & ~7u) < IPC_FMT_TX_SIZE - 8 || n <= 256) {
				break;
			}
			n /= 2;         /* (an escaped HDLC packet that would not fit the 4 KB ring: a smaller block) */
		}
		if (!frame_put(&FMT_TX, channel, out, 0, out, len)) {
			printf("modem: %u: uecap: %s: block at %llu not sent\n", step, name + 6, o);
			goto done;
		}
		message(MSG_SEND_FMT);
		pieces++;
		o += n;
	}
	if (uecap_mode == 0) {
		len = rpc_build(r, RPC_RESPONSE, NULL, 0, raw, out);
		if (frame_put(&FMT_TX, channel, out, 0, out, len)) {
			message(MSG_SEND_FMT);
		}
	}
done:
	if (file != NULL) {
		uecap_served++;
	} else {
		uecap_missing++;
	}
	printf("modem: %u: uecap: %s (dir %u): %s, %llu bytes, %u stream blocks of up to %u, then the end\n", step, name + 6, dir,
	    file != NULL ? "served" : "not there", size, pieces, block);
	if (file != NULL) {
		kfree_data(file, size);
	}
	if (payload != NULL) {
		kfree_data(payload, payload_cap);
	}
	if (raw != NULL) {
		kfree_data(raw, raw_cap);
	}
	if (out != NULL) {
		kfree_data(out, out_cap);
	}
}

/* a packet of channel 130 or 132: which service and method it is for (their numbers; never what it holds), a request declined */
static void
rpc_take(uint8_t channel, uint8_t *packet, uint32_t len)
{
	struct rpc_packet r;
	uint8_t refusal[RPC_REFUSAL];
	uint32_t n;
	char head[3 * 24 + 1] = "";
	struct svc_message m;

	if (channel == 130 && svc_read(packet, len, &m)) {
		char name[65] = "";

		for (uint32_t i = 0; i < m.name_len && i < sizeof(name) - 1; i++) {
			name[i] = m.name[i] >= 0x20 && m.name[i] < 0x7f ? (char)m.name[i] : '?';
			name[i + 1] = 0;
		}
		printf("modem: %u: channel %u: service message type %u, id %u, kind %u.%u %s\n", step, channel, m.type, m.id, m.kind, m.what, name);
		/* (other values are not said: they may be the subscriber's) */
		if (m.what == 3 && strcmp(name, "vendor.modem.psim_voltage_not_supported") == 0 && m.value_len < 16) {
			printf("modem: %u: the modem on the card's voltage not being supported: %.*s\n", step, (int)m.value_len, (const char *)m.value);
		}
		if (m.type != 1 || rpc_answer == 0) {
			return;
		}
		n = svc_answer(&m, refusal);
		if (frame_put(&FMT_TX, channel, refusal, 0, refusal, n)) {
			message(MSG_SEND_FMT);
			printf("modem: %u: channel %u: answered%s\n", step, channel, m.kind == 7 && m.what == 1 ? ": not set" : "");
		}
		return;
	}

	for (uint32_t i = 0; i < len && i < 24; i++) {
		snprintf(head + 3 * i, 4, " %02x", packet[i]);
	}
	if (!rpc_read(packet, len, &r)) {
		printf("modem: %u: channel %u: %u bytes, not a packet as known; its head%s\n", step, channel, len, head);
		return;
	}
	printf("modem: %u: channel %u: rpc type %u, channel %u, service 0x%08x, method 0x%08x, call %s, %u bytes of payload%s\n", step, channel,
	    r.type, r.channel, r.service, r.method, r.call != 0 ? "yes" : "no", r.payload, r.framed ? ", framed" : "");
	if (r.service == 0xe62d33e2u) {   /* (12-21) gems.uecap_file.UecapFileService: what the modem asks for, said whole */
		char hx[3 * 80 + 1] = "", tx[81] = "";

		for (uint32_t i = 0; i < r.payload && i < 80; i++) {
			uint8_t c = packet[r.payload_at + i];

			snprintf(hx + 3 * i, 4, " %02x", c);
			tx[i] = c >= 0x20 && c < 0x7f ? (char)c : '.';
			tx[i + 1] = 0;
		}
		printf("modem: %u: uecap ask:%s | %s\n", step, hx, tx);
	}
	if (r.type == 4) {
		static uint32_t client_errors;

		if (client_errors++ < 6) {
			printf("modem: %u: channel %u: the modem's error on service 0x%08x: status %u\n", step, channel, r.service, r.status);
		}
	}
	if (r.service == 0x4e39c4aeu) {   /* (the modem's log: taken, never declined) */
		if (r.payload != 0) {
			mlog_say(packet + r.payload_at, r.payload);
		}
		return;
	}
	if (r.type != RPC_REQUEST || rpc_answer == 0) {
		return;
	}
	if (r.service == 0xe62d33e2u && r.method == 0x5b7866dau && r.payload != 0) {
		uecap_serve(channel, &r, packet + r.payload_at, r.payload);
		return;
	}
	if (channel == 132) {   /* (12-21) GIPC: stock's shared_modem_platform acks every request with a bare OK RESPONSE */
		uint8_t raw_ack[RPC_REFUSAL], ack[2 * RPC_REFUSAL + 2];

		n = rpc_build(&r, RPC_RESPONSE, NULL, 0, raw_ack, ack);
		if (frame_put(&FMT_TX, channel, ack, 0, ack, n)) {
			message(MSG_SEND_FMT);
			printf("modem: %u: channel %u: service 0x%08x acked\n", step, channel, r.service);
		}
		return;
	}
	n = rpc_refusal(&r, refusal);
	if (frame_put(&FMT_TX, channel, refusal, 0, refusal, n)) {
		message(MSG_SEND_FMT);
		printf("modem: %u: channel %u: declined\n", step, channel);
	}
}

/* every whole frame in a queue said: its channel, its length, its first bytes */
static unsigned
frames_say(const struct queue *q)
{
	static uint8_t payload[1025];
	unsigned n = 0;

	for (;;) {
		uint8_t channel = 0;
		uint32_t length = 0, shown;
		uint16_t config = 0;
		char text[3 * 96 + 1];
		int r = frame_take(q, &channel, payload, sizeof(payload) - 1, &length, &config);

		if (r <= 0) {
			return n;
		}
		talked_at = now_ms();
		if ((channel == 130 || channel == 132) && length <= sizeof(payload) - 1) {
			rpc_take(channel, payload, length);
			n++;
			continue;
		}
		if (channel != CH_RIL && channel != CH_RIL + 1 || (payload[0] | payload[1] << 8) == 2) {
			poke_ms = 3000;         /* (it spoke by itself) */
			if (channel == CH_RIL || channel == CH_RIL + 1) {
				ril_at = talked_at;
			}
		}
		/* (bytes are shown only of the messages that hold nothing of a card, the phone's identity or where it is) */
		shown = length < 96 ? length : 96;
		{
			unsigned id = length >= 4 ? payload[2] | payload[3] << 8 : 0;

			if (!(channel == CH_RIL + ril_stack && (id == SIT_GET_RADIO_POWER || id == SIT_IND_RADIO_STATE_CHANGED || id == SIT_IND_RADIO_READY ||
			    id == SIT_SET_RADIO_POWER || id == SIT_GET_SIGNAL_STRENGTH || id == SIT_GET_NTW_MODE || id == SIT_SET_NTW_MODE_AUTO ||
			    id == SIT_CARRIER_CONFIG_STATUS || id == SIT_ALLOW_DATA || id == 0x0720 /* (12-21) IND_AC_BARRING_INFO: flags */ || id == 0x0956 || id == 0x0957 || id == SIT_SET_DATA_PROFILE || id == SIT_OEM_SW_VERSION ||
			    id == sit_test_id))) {
				shown = 0;
			}
			if (id == 0x0600 || id == 0x0602 || id == 0x0604) {
				shown = shown < 17 ? shown : 17;  /* (12-21) data connections: status, CID, active, type only; never addresses */
			}
		}
		text[0] = 0;
		for (uint32_t i = 0; i < shown; i++) {
			snprintf(text + 3 * i, 4, " %02x", payload[i]);
		}
		if ((channel == CH_RIL || channel == CH_RIL + 1) && length >= 8) {
			unsigned type = payload[0] | payload[1] << 8, id = payload[2] | payload[3] << 8, head = type == 2 ? 8 : 12;
			const char *name = sit_name(id);

			if (type == 2 && id == SIT_IND_SIGNAL_STRENGTH) {
				/* (once a second while a cell is heard: only a change is said, by sit_understand) */
			} else if (type == 1 && length >= 12) {
				if (id == 0x0600 && (payload[10] | payload[11] << 8) == 0 && length - 12 >= 132 && length - 12 <= sizeof(ims_resp) &&
				    (payload[12] | payload[13] << 8) == 0 && payload[14] == 2 && payload[15] != 0) {
					/* (12-21) the IMS connection is up (CID 2): its answer kept for ADD_PDN_INFO; its addresses never said */
					memcpy(ims_resp, payload + 12, length - 12);
					ims_resp_len = length - 12;
					printf("modem: 9: IMS connection up (CID 2, PDP type %u); kept for kern.hakios.modem_ims_register\n", payload[16]);
				}
				if (id == 0x0600 && (payload[10] | payload[11] << 8) == 0) {
					data_bearer(payload + 12, length - 12);
				}
				if (id == 0x0108 || id == 0x0d1b) {
					sms_answer(id, payload[10] | payload[11] << 8, payload + 12, length - 12);
				}
				printf("modem: %u: SIM stack %u: answer 0x%04x %s (token 0x%x, error %u), %u bytes:%s\n", step, channel - CH_RIL + 1, id,
				    name, payload[6] | payload[7] << 8, payload[10] | payload[11] << 8, length - head, shown > head ? text + 3 * head : " (not shown)");
			} else if (type == 2 && (id == 0x0d1e || id == 0x010c || id == 0x0d20 || id == 0x010d)) {
				sms_incoming(id, payload, length);
			} else if (type == 2 && id == 0x0d01 && length >= 13) {
				/* (12-21) IND_AIMS_CALL_RING: type u16, call id, number length u16, number -- the number NEVER said */
				call_id = payload[10];
				{
					uint32_t nl = payload[11] | payload[12] << 8;

					if (nl <= 513 && 13 + nl <= length) {
						call_number_set(payload + 13, nl);
					}
				}
				printf("modem: 9: CALL: ringing (incoming), call id %u, type %u, caller %s\n", payload[10], payload[8] | payload[9] << 8,
				    call_number[0] ? "known (not shown)" : "not given");
				if (call_st == 0 || call_st == 6) {
					call_state_set(1);
				}
			} else if (type == 2 && id == 0x0d04 && length >= 16) {
				/* (12-21) IND_AIMS_CALL_STATUS: type u16, call id, state, multiparty, users, ..., cause at 15 */
				static const char *const states[9] = { "active", "held", "dialing", "ringing out", "ringing in", "waiting",
					"ENDED", "held", "active" };

				call_id = payload[10];
				printf("modem: 9: CALL: call id %u %s (state %u, cause %u)\n", payload[10],
				    payload[11] <= 8 ? states[payload[11]] : "?", payload[11], payload[15]);
				{
					/* modem states: 0/8 active, 1/7 held, 2 dialing, 3 ringing out, 4 ringing in, 5 waiting, 6 ended */
					static const unsigned to_st[9] = { 4, 5, 2, 3, 1, 1, 6, 5, 4 };

					if (payload[11] <= 8) {
						call_state_set(to_st[payload[11]]);
					}
				}
				if (payload[11] == 0 || payload[11] == 8 || payload[11] == 2 || payload[11] == 3) {
					in_call = 1;            /* dialing/ringing out/active: the link stays up */
				} else if (payload[11] == 6) {
					in_call = 0;
				}
				if (call_audio && (payload[11] == 0 || payload[11] == 8)) {
					zuma_aoc_voice(1);      /* (12-21) the call's audio through the AoC */
				} else if (call_audio && payload[11] == 6) {
					zuma_aoc_voice(0);
				}
			} else if (type == 2 && id == 0x0d05 && length >= 16) {
				/* (12-21) IND_AIMS_REGISTRATION: state (2 VoLTE registered), features (bit 0 voice, 1 SMS), status; never the URI */
				printf("modem: 9: IMS registration: state %u, features 0x%x, status %u (%s)\n", payload[8], payload[9],
				    payload[14] | payload[15] << 8, payload[8] == 2 ? "VoLTE REGISTERED" : payload[8] == 1 ? "not registered" : "other");
			} else if (id == SIT_OEM_IND_CARRIER_INFO) {
				/* (the card's numbers are in it -- ICCID, IMSI --: NEVER printed) */
				printf("modem: %u: SIM stack %u: indication 0x%04x (whose card it is), %u bytes not shown\n", step, channel - CH_RIL + 1,
				    id, length > head ? length - head : 0);
			} else {
				printf("modem: %u: SIM stack %u: %s 0x%04x %s, %u bytes:%s\n", step, channel - CH_RIL + 1,
				    type == 2 ? "indication" : "message", id, name, length > head ? length - head : 0, shown > head ? text + 3 * head : " (not shown)");
			}
			if (type == 2 && id == 0x074b && length > head + 4) {
				/*
				 * (12-20) IND_BARRING_INFO_CHANGED: the cell's identity (never printed), then a 4-byte count and that many
				 * 17-byte records {service, barring type, factor, time, barred} -- found from the end, where the count
				 * must agree. Android's service types: 0 CS service, 1 PS service, 2 CS voice, 3 MO signalling, 4 MO
				 * data, 5 CS fallback, 6 MMTEL voice, 7 MMTEL video, 8 emergency, 9 SMS; barring type 0 none, 1 conditional, 2 unconditional.
				 */
				uint32_t body = length - head, count = 0;
				const uint8_t *f = payload + head;

				for (uint32_t c = 1; c <= 32 && 17 * c + 4 <= body; c++) {
					if ((uint32_t)s32_at(f, body - 17 * c - 4) == c) {
						count = c;
						break;
					}
				}
				printf("modem: barring: %u records%s\n", count, count == 0 ? " (layout not matched)" : "");
				for (uint32_t c = 0; c < count; c++) {
					const uint8_t *r = f + body - 17 * count + 17 * c;

					printf("modem: barring: service %u, type %u, factor %u, time %u, barred %u\n", (uint32_t)s32_at(r, 0), (uint32_t)s32_at(r, 4),
					    (uint32_t)s32_at(r, 8), (uint32_t)s32_at(r, 12), r[16]);
				}
			}
			if (type == 2 && id == 0x0932 && length > head) {
				/* (12-20) IND_FORWARDING_AT_COMMAND: an AT answer to SIT_SET_FORWARDING_AT_COMMAND 0x931 -- masked as at_say does */
				printf("modem: at: (%u bytes)\n", length - head);
				at_say(payload + head, length - head);
			}
			if (type == 2 && id == 0x090a && length > head) {
				/*
				 * (12-20) IND_DISPLAY_ENG: the modem's engineering screen (kern.hakios.modem_sit="908 MODE"), as text. A
				 * piece naming where the phone is or who it is (a cell, an area, a network, the card) is left out and
				 * every run of 4 or more digits masked.
				 */
				static char piece[128];
				static const char *const hide[] = { "CELL", "TAC", "LAC", "PCI", "GCI", "ECI", "NCI", "PLMN", "IMSI", "IMEI",
					"LOC", "MCC", "MNC", "ICCID", "MSISDN", "ARFCN", "GPS", "LAT", "LON" };
				uint32_t k = 0;

				for (uint32_t i = head; i <= length; i++) {
					uint8_t c = i < length ? payload[i] : 0;

					if (c >= 0x20 && c < 0x7f && k < sizeof(piece) - 1) {
						piece[k++] = (char)c;
						continue;
					}
					piece[k] = 0;
					if (k >= 3) {
						bool bad = false;
						uint32_t run = 0;

						for (unsigned h = 0; h < sizeof(hide) / sizeof(hide[0]) && !bad; h++) {
							size_t hl = strlen(hide[h]);

							for (uint32_t j = 0; j + hl <= k && !bad; j++) {
								bad = strncasecmp(piece + j, hide[h], hl) == 0;
							}
						}
						for (uint32_t j = 0; j <= k; j++) {
							if (j < k && piece[j] >= '0' && piece[j] <= '9') {
								run++;
							} else {
								if (run >= 4) {
									memset(piece + j - run, '#', run);
								}
								run = 0;
							}
						}
						if (!bad) {
							printf("modem: eng: %s\n", piece);
						}
					}
					k = 0;
				}
			}
			if (type == 2 && id == 0x070e && length >= head + 48) {
				/*
				 * (12-21) IND_NTW_STATE_CHANGED: its head (state, cause, rat) and its last 40 bytes -- the cell's identity
				 * sits between and is NEVER printed. Looking for the network's reason for "denied".
				 */
				const uint8_t *f = payload + head;
				unsigned m = length - head;
				char t[3 * 40 + 1];

				for (unsigned i = 0; i < 40; i++) {
					snprintf(t + 3 * i, 4, "%02x ", f[m - 40 + i]);
				}
				printf("modem: %u: network state report (%u bytes): head %02x %02x %02x %02x, tail %s\n", step, m, f[0], f[1], f[2], f[3], t);
			}
			if (type == 2 && id == 0x074a && length >= head + 9) {
				/*
				 * (12-20) IND_REG_FAILED, as libsitril's ProtocolRegistrationFailedAdapter reads it: the network (6 characters),
				 * the domain (1 CS, 2 PS, 3 both), the cause and the additional cause (0xff none); then the cell's identity --
				 * where the phone is -- NEVER printed.
				 */
				const uint8_t *f = payload + head;
				char plmn[7];

				for (unsigned i = 0; i < 6; i++) {
					plmn[i] = f[i] >= 0x20 && f[i] < 0x7f ? (char)f[i] : '.';
				}
				plmn[6] = 0;
				printf("modem: %u: REGISTRATION FAILED on %s: domain %u, cause %u, additional cause %u\n", step, plmn, f[6], f[7], f[8]);
			}
			if (type == 2 && id == SIT_OEM_IND_CARRIER_INFO && length >= head) {
				carrier_answer(channel, payload + head, length - head);
			}
			if (length >= head && length <= sizeof(payload) - 1 && slot_follow(channel - CH_RIL, type, id, payload + head, length - head)) {
				sit_answer_error = type == 1 && length >= 12 ? payload[10] | payload[11] << 8 : 0;
				sit_understand(type, id, payload + head, length - head);
			}
			if (type == 1 && id == SIT_GET_BASEBAND_VERSION && length > 14) {
				payload[length < sizeof(payload) ? length : sizeof(payload) - 1] = 0;
				printf("modem: %u: the baseband's version: %s\n", step, (const char *)payload + 13);
			}
		} else {
			printf("modem: %u: %s: channel %u, %u bytes (frame config 0x%04x):%s\n", step, q->name, channel, length, config, text);
		}
		n++;
	}
}

/* ---- the file service ---- */

#define RFS_CHUNK               0x7dcu
#define RFS_CHUNK_OUT           0x7dcu
#define RFS_MAX_FILE            0x100000u

/* (11-19) a file of Android's the modem reads by its path: a carrier's manifest out of the pack. As rfsd answers (its
 * trace): the open (command 4: a handle, the path) is answered with command 3 { 0, handle, the file's size }; a read
 * (command 6: handle, offset, bytes, direction 1) with command 1 messages { handle, offset, bytes, the data } of at most
 * 2012 bytes, each acknowledged by the modem with a command 1 before the next, and a command 3 { 0, handle } at the end */
static struct {
	const uint8_t *data;
	uint32_t size, handle;
	uint32_t at, end;               /* the read under way (end 0: none) */
	uint16_t sequence;
} rfs_file;

static void
rfs_file_send(void)
{
	static uint8_t m[8 + 12 + RFS_CHUNK_OUT];
	uint32_t n = rfs_file.end - rfs_file.at < RFS_CHUNK_OUT ? rfs_file.end - rfs_file.at : RFS_CHUNK_OUT, len = 12 + n;

	bzero(m, 20);
	m[0] = 1;
	m[2] = (uint8_t)rfs_file.sequence;
	m[3] = (uint8_t)(rfs_file.sequence >> 8);
	memcpy(m + 4, &len, 4);
	memcpy(m + 8, &rfs_file.handle, 4);
	memcpy(m + 12, &rfs_file.at, 4);
	memcpy(m + 16, &n, 4);
	memcpy(m + 20, rfs_file.data + rfs_file.at, n);
	if (frame_put(&RAW_TX, CH_RFS, m, 8, m + 8, len)) {
		message(MSG_SEND_RAW);
	}
	rfs_file.at += n;
}

static struct {
	uint32_t id, size, offset;      /* the transfer under way (size 0: none) */
	uint16_t sequence;
	uint8_t *data;
	uint32_t saved[8];              /* bytes kept, by file id */
} rfs;

static void
rfs_send(unsigned command, unsigned sequence, uint32_t a, uint32_t b, uint32_t c, unsigned words)
{
	uint8_t m[20] = { (uint8_t)command, 0, (uint8_t)sequence, (uint8_t)(sequence >> 8), (uint8_t)(4 * words) };

	memcpy(m + 8, &a, 4);
	memcpy(m + 12, &b, 4);
	memcpy(m + 16, &c, 4);
	if (frame_put(&RAW_TX, CH_RFS, m, 8, m + 8, 4 * words)) {
		message(MSG_SEND_RAW);
	}
}

static void
rfs_message(const uint8_t *m, uint32_t length)
{
	uint32_t command, sequence, v[4] = { 0, 0, 0, 0 };

	if (length < 8) {
		return;
	}
	command = m[0] | m[1] << 8;
	sequence = m[2] | m[3] << 8;
	memcpy(v, m + 8, length - 8 < sizeof(v) ? length - 8 : sizeof(v));
	switch (command) {
	case 7:
		printf("modem: %u: files: the modem opens NV file %u\n", step, v[0]);
		rfs_send(3, sequence, 0, v[0], 0, 2);
		break;
	case 5:
		rfs_send(3, sequence, 0, v[0], 0, 2);
		break;
	case 6:
		if (v[3] == 1 && rfs_file.data != NULL && v[0] == rfs_file.handle && v[1] <= rfs_file.size && v[2] <= rfs_file.size - v[1]) {
			rfs_file.at = v[1];
			rfs_file.end = v[1] + v[2];
			rfs_file.sequence = (uint16_t)sequence;
			if (rfs_file.end == rfs_file.at) {
				rfs_file.end = 0;
				rfs_send(3, sequence, 0, rfs_file.handle, 0, 2);
			} else {
				rfs_file_send();
			}
			break;
		}
		if (v[3] != 2 || v[2] == 0 || v[2] > RFS_MAX_FILE || v[1] != 0 || rfs.size != 0) {
			printf("modem: %u: files: a transfer not served: file %u, offset 0x%x, 0x%x bytes, direction %u\n", step, v[0], v[1], v[2],
			    v[3]);
			break;
		}
		if (rfs.data == NULL && (rfs.data = kalloc_data(RFS_MAX_FILE, Z_WAITOK)) == NULL) {
			break;
		}
		rfs.id = v[0];
		rfs.size = v[2];
		rfs.offset = 0;
		rfs.sequence = (uint16_t)sequence;
		printf("modem: %u: files: the modem saves file %u: 0x%x bytes\n", step, rfs.id, rfs.size);
		rfs_send(2, sequence, rfs.id, 0, rfs.size < RFS_CHUNK ? rfs.size : RFS_CHUNK, 3);
		break;
	case 2:
		if (rfs.size == 0 || length < 20 || v[1] != rfs.id || v[2] > length - 20 || v[2] > rfs.size - rfs.offset) {
			printf("modem: %u: files: data nobody asked for (file %u, %u bytes, %u in the message)\n", step, v[1], v[2], length);
			break;
		}
		memcpy(rfs.data + rfs.offset, m + 20, v[2]);
		rfs.offset += v[2];
		if (rfs.offset < rfs.size) {
			rfs_send(2, rfs.sequence, rfs.id, rfs.offset, rfs.size - rfs.offset < RFS_CHUNK ? rfs.size - rfs.offset : RFS_CHUNK, 3);
		} else {
			uint32_t sum = 0;

			for (uint32_t i = 0; i < rfs.size; i++) {
				sum = sum * 31 + rfs.data[i];
			}
			printf("modem: %u: files: file %u: 0x%x bytes taken (sum 0x%08x), kept as nvsave_%u.bin: error %d\n", step, rfs.id, rfs.size, sum,
			    rfs.id, nv_save_file(rfs.id, rfs.data, rfs.size));
			if (rfs.id < 8) {
				rfs.saved[rfs.id] = rfs.size;
			}
			rfs_send(3, rfs.sequence, 0, rfs.id, 0, 2);
			rfs.size = 0;
		}
		break;
	case 1:
		/* (its acknowledgement of a piece of a file it reads: the next piece, or the end) */
		if (rfs_file.end != 0 && rfs_file.at < rfs_file.end) {
			rfs_file_send();
		} else if (rfs_file.end != 0) {
			rfs_file.end = 0;
			rfs_send(3, rfs_file.sequence, 0, rfs_file.handle, 0, 2);
		}
		break;
	case 3:
		break;          /* its acknowledgement */
	case 4: {
		/* (a carrier's manifest, then the configuration sequences it names: files called by their SHA-1 in two directories) */
		static const char dir[] = "/vendor/firmware/carrierconfig/manifests/", dir2[] = "/vendor/firmware/carrierconfig/confseqs/";
		const char *path = (const char *)m + 16;
		uint32_t n = length > 16 ? length - 16 : 0, size = 0;
		const uint8_t *file = NULL;

		if (n >= sizeof(dir) - 1 + 40 && strncmp(path, dir, sizeof(dir) - 1) == 0) {
			file = carrier_manifest_bytes(path + sizeof(dir) - 1, &size);
		} else if (n >= sizeof(dir2) - 1 + 40 && strncmp(path, dir2, sizeof(dir2) - 1) == 0) {
			file = carrier_manifest_bytes(path + sizeof(dir2) - 1, &size);
		}
		if (file == NULL) {
			printf("modem: %u: files: the modem asks for a file of Android's that is not here: %.*s\n", step, (int)(n < 120 ? n : 120),
			    path);
			rfs_send(3, sequence, 2, v[0], 0, 3);          /* (no such file; what rfsd says then is not known) */
			break;
		}
		rfs_file.data = file;
		rfs_file.size = size;
		rfs_file.handle = v[0];
		rfs_file.end = 0;
		{
			static unsigned opened;

			if (opened++ < 6 || opened % 20 == 0) {
				printf("modem: %u: files: the modem opens a file of the carrier's configuration (%u bytes), handle %u; %u so far\n",
				    step, size, v[0], opened);
			}
		}
		{
			/* (as rfsd: three words, the length saying two) */
			uint8_t reply[20] = { 3, 0, (uint8_t)sequence, (uint8_t)(sequence >> 8), 8 };

			memcpy(reply + 12, &v[0], 4);
			memcpy(reply + 16, &size, 4);
			if (frame_put(&RAW_TX, CH_RFS, reply, 8, reply + 8, 12)) {
				message(MSG_SEND_RAW);
			}
		}
		break;
	}
	default:
		printf("modem: %u: files: command %u (sequence %u, %u bytes): %08x %08x %08x %08x\n", step, command, sequence, length, v[0], v[1],
		    v[2], v[3]);
		break;
	}
}

/* the GNSS receiver's starter, channel 240: its last answer (gnss_boot_command) */
static volatile bool gnss_answered;
static uint8_t gnss_answer[16];

/* the raw queue's frames: the file service's served, the others said */
static void
raw_serve(void)
{
	static uint8_t *payload;

	if (payload == NULL && (payload = kalloc_data(2048, Z_WAITOK)) == NULL) {
		return;
	}
	pktproc_poll();
	for (;;) {
		uint8_t channel = 0;
		uint32_t length = 0;
		uint16_t config = 0;

		if (frame_take(&RAW_RX, &channel, payload, 2048, &length, &config) <= 0) {
			return;
		}
		if (channel == CH_RFS && length <= 2048 && (config & 0xc000) == 0xc000) {
			rfs_message(payload, length);
		} else if (channel == CH_RFS && length <= 2048 && config == 0) {
			rfs_message(payload, length);   /* (the modem's own frames here carry 0: whole messages all the same) */
		} else if (channel == CH_AT) {
			at_say(payload, length < 2048 ? length : 2048);
		} else if (channel == data_channel && data_conf_ok) {
			data_packet(payload, length < 2048 ? length : 2048);
		} else if (channel == 239 && data_conf_ok && length >= 20 && (payload[0] >> 4) == 4 &&
		    memcmp(payload + 16, data_conf, 4) == 0) {
			/* (12-22) the MMS server's replies come on channel 239: IPv4 to our own address goes to the data path */
			data_ch239++;
			data_packet(payload, length < 2048 ? length : 2048);
		} else if (channel == CH_GNSS_BOOT) {
			talked_at = now_ms();
			bzero(gnss_answer, sizeof(gnss_answer));
			memcpy(gnss_answer, payload, length < sizeof(gnss_answer) ? length : sizeof(gnss_answer));
			gnss_answered = true;
		} else {
			printf("modem: %u: RAW rx: channel %u, %u bytes (frame config 0x%04x)\n", step, channel, length, config);
		}
	}
}

/* a stage of BOOT, already in the shared memory, told to the modem, and its progress word waited for */
static bool
boot_stage_wait(uint32_t size, uint32_t want, const char *what)
{
	uint32_t stage = 0;
	uint64_t t0;

	wr(msi, MSI_IMG_ADDR_LO, (uint32_t)(IPC_PHYS + IPC_BOOT_IMG));
	wr(msi, MSI_IMG_ADDR_HI, 0);
	wr(msi, MSI_IMG_SIZE, size);
	ring(DOORBELL_MSG);
	t0 = now_ms();
	for (;;) {
		uint32_t s = rd(msi, MSI_BOOT_STAGE);

		if (s != stage) {
			printf("modem: 3: boot stage 0x%x, sub-stage 0x%x (%llu ms)\n", s, rd(msi, MSI_SUB_BOOT_STAGE), now_ms() - t0);
			stage = s;
		}
		if (s == want) {
			printf("modem: 3: %s: taken after %llu ms\n", what, now_ms() - t0);
			return true;
		}
		if (now_ms() - t0 > 5000) {
			printf("modem: 3: %s: not taken in 5 s: boot stage 0x%x (wanted 0x%x), sub-stage 0x%x, error 0x%x, doorbells seen 0x%x, the "
			    "doorbell reads 0x%x: stopped\n", what, s, want, rd(msi, MSI_SUB_BOOT_STAGE), rd(msi, MSI_ERR_REPORT),
			    rd(msi, MSI_DB_RECEIVED), rd(doorbell, 0));
			pins_say("ROM");
			return false;
		}
		sleep_ms(2);
	}
}

/*
 * The GNSS receiver (Samsung Kepler, devices/akita/drivers/gnss) is started by the modem: the phone puts its firmware
 * in the modem's shared memory (the GNSS_FW region) and asks the modem, on channel 240 (Android's /dev/gnss_boot), to
 * power the chip and load it. What gnssd was seen to send (11-20; each answered on the same channel by { command, its
 * length, ... }) and, on Android, done again by hand with the same result (tools-ext/kepler):
 *   01 02                                   the state: answered 01 05 00 <state> 00 00 00 (Android: 1, then 2 once powered; Darwin's first: 0, then 1)
 *   09 0e 00 00 02 01 00..                  power on (answered 09 05 00 ..)
 *   03 02, 04 02                            (answered 03 01 00, 04 01 00)
 *   01 02                                   state 2
 *   the firmware (kepler.bin, in the modem's folder) at the region's start; 05 0e 00 00 00.. <u32 size>        load it (05 01 00)
 *   the configuration block (gnss-cfg.bin, 0x3c0 bytes) over the region's start; 05 0e 04 00 00.. <u32 size>
 *   09 0e 20 00 02 00 01 00 00 60 00..      run (09 05 00 ..): CHPP on the chip's SPI link some 0.3 s later
 * zuma_gnss_state: 0 not asked, 1 under way, 2 running, -1 failed (read by the GNSS driver).
 */
int zuma_gnss_state;
int zuma_gnss_wanted;                   /* set by zuma_gnss.c: the modem's loop then starts the receiver */

/* a file of the modem's folder, for the GNSS driver (kalloc_data's, NULL: not there) */
uint8_t *
zuma_modem_file(const char *name, uint64_t least, uint64_t *size)
{
	return nv_file(name, least, size);
}

static bool
gnss_boot_command(const uint8_t *c, uint32_t n, uint32_t wait_ms)
{
	uint64_t until = now_ms() + wait_ms;

	gnss_answered = false;
	if (!frame_put(&RAW_TX, CH_GNSS_BOOT, c, n, NULL, 0)) {
		printf("modem: gnss: command %02x %02x: the raw queue is full\n", c[0], c[2]);
		return false;
	}
	message(MSG_SEND_RAW);
	while (!gnss_answered && now_ms() < until) {
		frames_say(&FMT_RX);
		raw_serve();
		if (link_sleep) {
			link_follow();
		}
		sleep_ms(5);
	}
	if (!gnss_answered) {
		printf("modem: gnss: command %02x %02x %02x %02x: no answer in %u ms\n", c[0], c[1], c[2], n > 4 ? c[4] : 0, wait_ms);
		return false;
	}
	printf("modem: gnss: command %02x %02x %02x %02x: answered %02x %02x %02x %02x %02x %02x %02x\n", c[0], c[1], c[2],
	    n > 4 ? c[4] : 0, gnss_answer[0], gnss_answer[1], gnss_answer[2], gnss_answer[3], gnss_answer[4], gnss_answer[5],
	    gnss_answer[6]);
	return gnss_answer[0] == c[0];
}

static void
gnss_boot_run(void)
{
	static const uint8_t state[] = { 0x01, 0x02 }, power[14] = { 0x09, 0x0e, 0, 0, 0x02, 0x01 }, c3[] = { 0x03, 0x02 },
	    c4[] = { 0x04, 0x02 }, run[14] = { 0x09, 0x0e, 0x20, 0x00, 0x02, 0x00, 0x01, 0x00, 0x00, 0x60 };
	uint8_t load_fw[14] = { 0x05, 0x0e }, load_cfg[14] = { 0x05, 0x0e, 0x04 };
	uint8_t *fw, *cfg;
	uint64_t fw_size = 0, cfg_size = 0;
	static volatile uint8_t *region;

	zuma_gnss_state = 1;
	fw = nv_file("kepler.bin", 0x1000, &fw_size);
	cfg = nv_file("gnss-cfg.bin", 0x100, &cfg_size);
	if (fw == NULL || cfg == NULL || fw_size == 0 || fw_size > GNSS_FW_SIZE || cfg_size == 0 || cfg_size > fw_size) {
		printf("modem: gnss: no kepler.bin or gnss-cfg.bin in the modem's folder (%llu, %llu bytes): the receiver left off\n",
		    fw_size, cfg_size);
		zuma_gnss_state = -1;
		goto out;
	}
	if (region == NULL) {
		region = map_ram(GNSS_FW_PHYS, GNSS_FW_SIZE);
	}
	if (region == NULL) {
		zuma_gnss_state = -1;
		goto out;
	}
	memcpy(load_fw + 10, &fw_size, 4);
	memcpy(load_cfg + 10, &cfg_size, 4);
	printf("modem: gnss: starting the receiver (kepler.bin %llu bytes, its configuration %llu)\n", fw_size, cfg_size);
	if (!gnss_boot_command(state, sizeof(state), 3000) || !gnss_boot_command(power, sizeof(power), 3000) ||
	    !gnss_boot_command(c3, sizeof(c3), 3000) || !gnss_boot_command(c4, sizeof(c4), 3000) ||
	    !gnss_boot_command(state, sizeof(state), 3000)) {
		zuma_gnss_state = -1;
		goto out;
	}
	shared_put(region, fw, (uint32_t)fw_size);
	if (!gnss_boot_command(load_fw, sizeof(load_fw), 5000)) {
		zuma_gnss_state = -1;
		goto out;
	}
	shared_put(region, cfg, (uint32_t)cfg_size);
	if (!gnss_boot_command(load_cfg, sizeof(load_cfg), 5000) || !gnss_boot_command(run, sizeof(run), 5000)) {
		zuma_gnss_state = -1;
		goto out;
	}
	printf("modem: gnss: THE RECEIVER RUNS\n");
	zuma_gnss_state = 2;
out:
	if (fw != NULL) {
		kfree_data(fw, fw_size);
	}
	if (cfg != NULL) {
		kfree_data(cfg, cfg_size);
	}
}

static void
modem_run(void)
{
	uint8_t handover[IPC_HANDOVER_SIZE];
	uint64_t t0, t_stay, t_said;
	uint32_t turns = 0;
	unsigned radio_at_start = 0, radio_told;
	uint8_t *boot;

	if (!announce(1, "reads: the pins, the shared memory, the ROM's page; the firmware's table of contents; what Google's loader left")) {
		return;
	}
	if (ipc == NULL) {      /* (once: the steps may be asked for again) */
		pin_base[CTL_PERIC0] = (volatile uint8_t *)ml_io_map(PIN_PERIC0, 0x1000);
		pin_base[CTL_PERIC1] = (volatile uint8_t *)ml_io_map(PIN_PERIC1, 0x1000);
		pin_base[CTL_FAR] = (volatile uint8_t *)ml_io_map(PIN_FAR, 0x1000);
		msi = map_ram(MSI_PHYS, 0x1000);
		pktproc = map_ram(PKTPROC_PHYS, PKTPROC_MAPPED);
		ipc = map_ram(IPC_PHYS, IPC_SIZE);
	}
	if (ipc == NULL || msi == NULL || pktproc == NULL) {
		printf("modem: 1: the shared memory could not be mapped: stopped\n");
		return;
	}
	pins_say("as found");
	shared_say("as found");
	boot_log_say();
	if (!firmware_open() || !handover_make(handover) || !rf_config_open() || !nv_files_there()) {
		return;
	}

restart:
	ril_stack = modem_slot == 2 ? 1 : 0;
	slot_card[0] = slot_card[1] = -1;
	if (!announce(2, "writes: the shared memory for a boot, the handover block, the first-stage loader; the modem off and on")) {
		return;
	}
	if ((boot = kalloc_data(toc[1].size, Z_WAITOK)) == NULL ||
	    zuma_modem_file_read(firmware, toc[1].file_offset, boot, toc[1].size) != 0) {
		printf("modem: 2: BOOT could not be read from modem.bin: stopped\n");
		return;
	}
	/* (Android's order: the handover block; power_on_cp; the image; start_normal_boot's control words) */
	shared_put(ipc + IPC_HANDOVER, handover, IPC_HANDOVER_SIZE);
	wr(msi, MSI_BOOT_STAGE, 0);
	wr(msi, MSI_SUB_BOOT_STAGE, 0);
	wr(msi, MSI_FLAG_CAFE, 0);
	wr(msi, MSI_OTP_VERSION, 0);
	wr(msi, MSI_DB_LOOP_COUNT, 0);
	wr(msi, MSI_DB_RECEIVED, 0);
	wr(msi, MSI_BOOT_SIZE, 0);
	pin_out(&AP2CP_PARTIAL_RST_N, 1, 0);
	pin_out(&AP2CP_AP_ACTIVE, 1, 0);
	pin_out(&AP2CP_DUMP_NOTI, 0, 0);
	pin_input(&CP2AP_CP_WRST_N, 0);
	pin_input(&CP2AP_PS_HOLD, 0);
	pin_input(&CP2AP_WAKEUP, 1);            /* pulled down */
	pin_input(&CP2AP_CP_ACTIVE, 0);
	wr(ipc, IPC_AP2CP_MSG, 0);
	wr(ipc, IPC_CP2AP_MSG, 0);
	/* off ... */
	pin_out(&AP2CP_WAKEUP, 1, 10);
	pin_out(&AP2CP_WAKEUP, 0, 0);
	pin_out(&AP2CP_NRESET, 0, 0);
	pin_out(&AP2CP_CP_WRST_N, 0, 0);
	pin_out(&AP2CP_CP_PWR, 0, 30);
	pin_out(&AP2CP_PM_WRST_N, 0, 50);
	pins_say("off");
	/* ... and on */
	pin_out(&AP2CP_PM_WRST_N, 1, 10);
	pin_out(&AP2CP_CP_PWR, 1, 10);
	pin_out(&AP2CP_NRESET, 1, 10);
	pin_out(&AP2CP_CP_WRST_N, 1, 0);
	pins_say("on");
	shared_put(ipc + IPC_BOOT_IMG, boot, BOOT_BL1_SIZE);    /* (the first stage; the second after the ROM took it) */
	wr(ipc, IPC_CAP_OFFSET, IPC_AP_CAP0);
	wr(ipc, IPC_SRINFO_OFFSET, 0x400000);
	wr(ipc, IPC_AP2CP_STATUS, 0);
	wr(ipc, IPC_CP2AP_STATUS, 0);
	for (uint32_t o = IPC_AP_CAP0; o <= IPC_CP_CAP1; o += 4) {
		wr(ipc, o, 0);
	}
	wr(ipc, IPC_AP2CP_STATUS, STATUS_DUAL_SIM);
	pin_out(&AP2CP_AP_ACTIVE, 1, 0);
	if (!queues_reset()) {
		printf("modem: 2: the shared memory does not keep what is written (magic 0x%x): stopped\n", rd(ipc, IPC_MAGIC));
		return;
	}
	wr(ipc, IPC_MAGIC, MAGIC_BOOT);
	shared_say("for the boot");
	sleep_ms(200);
	pins_say("200 ms on");

	if (!announce(3, "writes: PCIe channel 0 up at Gen1, the modem on it; the loader told to the ROM, the doorbell; the boot stage")) {
		return;
	}
	if (!zuma_pcie0_up(1)) {
		printf("modem: 3: no link (boot stage 0x%x, error 0x%x): stopped\n", rd(msi, MSI_BOOT_STAGE), rd(msi, MSI_ERR_REPORT));
		pins_say("no link");
		return;
	}
	if (!endpoint_setup(true)) {
		return;
	}
	/* the ROM says when it waits for the doorbell (stage bit 6 on this modem) */
	t0 = now_ms();
	while ((rd(msi, MSI_BOOT_STAGE) & BOOT_STAGE_WAITS) == 0 && now_ms() - t0 < 1000) {
		sleep_ms(2);
	}
	printf("modem: 3: boot stage 0x%x before the doorbell (%llu ms after the link)\n", rd(msi, MSI_BOOT_STAGE), now_ms() - t0);
	if (!boot_stage_wait(BOOT_BL1_SIZE, BOOT_STAGE_BL1_DONE, "the first stage (BL1)")) {
		kfree_data(boot, toc[1].size);
		return;
	}
	shared_put(ipc + IPC_BOOT_IMG, boot + BOOT_BL1_SIZE, BOOT_LOADER_SIZE);
	kfree_data(boot, toc[1].size);
	if (!boot_stage_wait(BOOT_LOADER_SIZE, BOOT_STAGE_DONE, "the second stage (the loader)")) {
		return;
	}
	wr(msi, MSI_BOOT_STAGE, 0);

	if (!announce(4, "writes: the link down, the modem's wake pin, the link up at Gen3, the link ack")) {
		return;
	}
	sleep_ms(30);
	pin_out(&AP2CP_WAKEUP, 0, 5);
	link_up = false;
	zuma_pcie0_down();
	t0 = now_ms();
	while (pin_get(&CP2AP_WAKEUP) == 0) {
		if (now_ms() - t0 > 4000) {
			printf("modem: 4: the modem's wake pin stayed low for 4 s: stopped\n");
			pins_say("no wake");
			boot_log_say();
			return;
		}
		sleep_ms(5);
	}
	printf("modem: 4: the modem's wake pin went high after %llu ms\n", now_ms() - t0);
	pin_out(&AP2CP_WAKEUP, 1, 5);
	if (!zuma_pcie0_up(3)) {
		printf("modem: 4: no link: stopped\n");
		pins_say("no link");
		boot_log_say();
		return;
	}
	if (!endpoint_setup(false)) {
		return;
	}
	ring(DOORBELL_LINK_ACK);
	boot_log_say();

	if (!announce(5, "writes: the firmware to the loader (the table, PSP, MAIN, APM, VSS, DBGCORE, RF_CFG, NV_NORM, NV_PROT, REPLAY)")) {
		return;
	}
	if (!download()) {
		shared_say("download");
		pins_say("download");
		boot_log_say();
		return;
	}

	if (!announce(6, "writes: the start handshake (INIT_START, PIF_INIT_DONE, PHONE_START, INIT_END)")) {
		return;
	}
	if (!message_wait(MSG_INIT_START, 15000, "INIT_START")) {
		shared_say("handshake");
		boot_log_say();
		return;
	}
	pktproc_headers(false);
	wr(ipc, IPC_AP_CAP0, pktproc_on ? AP_CAPABILITIES : 0x2u);
	wr(ipc, IPC_AP_CAP1, 0);
	message(MSG_PIF_INIT_DONE);
	if (!message_wait(MSG_PHONE_START, 15000, "PHONE_START")) {
		shared_say("handshake");
		boot_log_say();
		return;
	}
	printf("modem: 6: capabilities: ours 0x%x, the modem's 0x%x%s\n", pktproc_on ? AP_CAPABILITIES : 0x2u, rd(ipc, IPC_CP_CAP0),
	    ((pktproc_on ? AP_CAPABILITIES : 0x2u) & ~rd(ipc, IPC_CP_CAP0)) != 0 ? " -- IT LACKS ONE OF OURS" : "");
	printf("modem: 6: the uplink header as the modem left it: 0x%x 0x%x\n", rd(pktproc, PKTPROC_UL_INFO), rd(pktproc, PKTPROC_UL_INFO + 4));
	pktproc_headers(true);
	if (!queues_reset()) {
		printf("modem: 6: the queues could not be reset: stopped\n");
		return;
	}
	message(MSG_INIT_END);
	printf("modem: 6: INIT_END sent: THE MODEM IS ONLINE\n");
	shared_say("online");
	pins_say("online");
	boot_log_say();

	if (!announce(7, "reads: what the modem says by itself")) {
		return;
	}
	t0 = now_ms();
	for (uint32_t word = rd(ipc, IPC_CP2AP_MSG), status = rd(ipc, IPC_CP2AP_STATUS); now_ms() - t0 < 3000;) {
		uint32_t w = rd(ipc, IPC_CP2AP_MSG), s = rd(ipc, IPC_CP2AP_STATUS), taken = zuma_pcie0_msi_take();

		if (w != word || s != status) {
			printf("modem: 7: the modem's word 0x%x, status 0x%x (MSI 0x%x; %llu ms)\n", w, s, taken, now_ms() - t0);
			word = w;
			status = s;
		}
		frames_say(&FMT_RX);
		frames_say(&RAW_RX);
		sleep_ms(2);
	}
	shared_say("after listening");
	pins_say("after listening");

	if (!announce(8, "writes: requests to the modem (radio power, version, SIM, registration, operator, signal)")) {
		return;
	}
	{
		static const struct { uint16_t id; uint8_t len; uint8_t parameters[4]; } asks[] = {
			{ SIT_GET_RADIO_POWER, 0, { 0 } }, { SIT_GET_BASEBAND_VERSION, 1, { 0xff } }, { SIT_GET_SIM_STATUS, 0, { 0 } }, { SIT_GET_SLOT_STATUS, 0, { 0 } },
			{ SIT_GET_CS_REG_STATE, 0, { 0 } }, { SIT_GET_PS_REG_STATE, 0, { 0 } }, { SIT_GET_OPERATOR, 0, { 0 } },
			{ SIT_GET_SIGNAL_STRENGTH, 0, { 0 } },
		};
		unsigned next = 0;
		uint64_t next_at;
		clock_sec_t seconds = 0;
		clock_usec_t micro = 0;
		uint8_t when[6], info[128];
		uint64_t days, of_day, era, doe, yoe, doy, mp, year, month, day;

		/*
		 * As rild begins: the time (year - 1900, month from 0, day, hour, minute, second: UTC) and who we are -- four
		 * 32-byte names, Android's own for this phone (the model, a build, the device, the system's version). The modem's
		 * indications (SIM, radio ready, network, signal) start only after the second one's answer.
		 */
		if (start_delay_s != 0) {
			/*
			 * (12-21) omamobile cheetah MODEM-PLAN "a race with sitd": a client that talks before the modem has
			 * finished its own start leaves it in packet state 20 for good (the sign: SET_NR_MODE taken with the
			 * radio off). Ours is in the kernel and faster than any; wait. Boot-arg modem_start_delay=SECONDS.
			 */
			printf("modem: 8: waiting %u s before speaking (modem_start_delay)\n", start_delay_s);
			for (unsigned w = 0; w < start_delay_s * 10; w++) {
				sleep_ms(100);
			}
		}
		clock_get_calendar_microtime(&seconds, &micro);
		days = seconds / 86400;
		of_day = seconds % 86400;
		days += 719468;                         /* days to a date (the civil calendar from a day count) */
		era = days / 146097;
		doe = days - era * 146097;
		yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
		doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
		mp = (5 * doy + 2) / 153;
		day = doy - (153 * mp + 2) / 5 + 1;
		month = mp < 10 ? mp + 3 : mp - 9;
		year = yoe + era * 400 + (month <= 2 ? 1 : 0);
		when[0] = (uint8_t)(year - 1900);
		when[1] = (uint8_t)(month - 1);
		when[2] = (uint8_t)day;
		when[3] = (uint8_t)(of_day / 3600);
		when[4] = (uint8_t)(of_day / 60 % 60);
		when[5] = (uint8_t)(of_day % 60);
		printf("modem: 8: the time told: %llu-%02llu-%02llu %02u:%02u:%02u UTC\n", year, month, day, when[3], when[4], when[5]);
		(void)sit_request(SIT_SET_AP_SYSTEM_TIME, when, sizeof(when));
		memset(info, 0, sizeof(info));
		strlcpy((char *)info, "Pixel 9 Pro", 32);
		strlcpy((char *)info + 32, "AP4A.250205.002", 32);
		strlcpy((char *)info + 64, "caiman", 32);
		strlcpy((char *)info + 96, "16", 32);
		(void)sit_request(SIT_SET_DEVICE_INFO, info, sizeof(info));
		{
			/*
			 * (11-19) Android's start, in its order (its trace through a modem restart with a SIM): the modem's
			 * configuration, the radio's power, the data modem, the null-cipher setting, the indications' filter,
			 * the screen's state -- and THE NETWORKS THE MODEM MAY USE, before any PIN. Said only after the card was
			 * ready, the modem had begun on GSM alone: the home network refused it there (circuit registration 3,
			 * cause 3) and it never looked further, where Android's goes GSM, UMTS, LTE in eight seconds.
			 */
			static const uint8_t trace[1] = { 0 }, config[1] = { 1 }, sgc[12] = { 1, 1 }, on[6] = { 2, 0, 0, 0, 0, 0 };
			const uint8_t data_modem[1] = { (uint8_t)ril_stack };
			static const uint8_t cipher[] = "{\"enabled\":1}", filter[4] = { 0x7f, 0, 0, 0 };
			static const uint8_t screen[4] = { 1, 0, 0, 0 };
			uint8_t set[4] = { (uint8_t)allow_networks, (uint8_t)(allow_networks >> 8), (uint8_t)(allow_networks >> 16),
				           (uint8_t)(allow_networks >> 24) };

			if (!modem_minimal) {
				static const uint8_t allow[1] = { 1 };

				(void)sit_request(SIT_GET_IMEISV_Q, NULL, 0);       /* (its answer sends the software version: sit_understand) */
				(void)sit_request(SIT_SET_DEBUG_TRACE, trace, sizeof(trace));
				(void)sit_request(SIT_ALLOW_DATA, allow, sizeof(allow));
				(void)sit_request(SIT_SET_MODEM_CONFIG, config, sizeof(config));
				if (usage_setting != 0) {
					/* (12-21) UE usage setting 0x0956 (1 voice-centric, 2 data-centric), sent early: refused later (error 2) */
					const uint8_t u[4] = { usage_setting, 0, 0, 0 };

					(void)sit_request(0x0956, u, sizeof(u));
					(void)sit_request(0x0957, NULL, 0);
				}
				(void)sit_request(SIT_SET_SGC, sgc, sizeof(sgc));
			}
			radio_at_start = radio_on;
			if (radio_at_start) {
				attach_apn_send();      /* (12-21) before the radio: the first attach happens ~5 s after it */
				{
					const uint8_t m[4] = { rat_mask & 0xff, (rat_mask >> 8) & 0xff, (rat_mask >> 16) & 0xff, rat_mask >> 24 };

					(void)sit_request(0x074f, m, sizeof(m));
				}
				(void)sit_request(SIT_SET_RADIO_POWER, on, sizeof(on));
				radio_on_said();
			}
			if (!modem_minimal) {
				(void)sit_request(SIT_SET_PREFERRED_DATA_MODEM, data_modem, sizeof(data_modem));
				(void)sit_request(SIT_SET_NULL_CIPHER_INTEGRITY_ENABLE, cipher, sizeof(cipher));
			}
			(void)sit_request(SIT_SET_IND_CMD_FILTER, filter, sizeof(filter));
			(void)sit_request(SIT_SET_SCREEN_STATE, screen, sizeof(screen));
			if (allow_networks != 0) {
				(void)sit_request(SIT_SET_ALLOW_NETWORK, set, sizeof(set));
			}
		}
		next_at = now_ms() + 1500;

		t0 = now_ms();
		for (uint32_t word = rd(ipc, IPC_CP2AP_MSG), status = rd(ipc, IPC_CP2AP_STATUS); now_ms() - t0 < 1000ull * listen_s;) {
			uint32_t w = rd(ipc, IPC_CP2AP_MSG), st = rd(ipc, IPC_CP2AP_STATUS), taken = zuma_pcie0_msi_take();

			if (next < sizeof(asks) / sizeof(asks[0]) && now_ms() >= next_at) {
				(void)sit_request(asks[next].id, asks[next].parameters, asks[next].len);
				next++;
				next_at = now_ms() + 400;
			}
			if (w != word || st != status) {
				printf("modem: 8: the modem's word 0x%x, status 0x%x (MSI 0x%x; %llu ms)\n", w, st, taken, now_ms() - t0);
				word = w;
				status = st;
			}
			frames_say(&FMT_RX);
			raw_serve();
			sleep_ms(2);
		}
	}
	shared_say("after the requests");
	pins_say("after the requests");

	if (!announce(9, "stays: the modem's file service answered, what it says said")) {
		return;
	}
	radio_told = radio_at_start;
	if (use_irq) {
		interrupts_on();        /* (again after a restart: the power sequence makes the pins plain inputs) */
	}
	t0 = t_stay = t_said = now_ms();
	for (uint32_t word = rd(ipc, IPC_CP2AP_MSG), status = rd(ipc, IPC_CP2AP_STATUS), wake = (uint32_t)pin_get(&CP2AP_WAKEUP);;) {
		uint32_t w = rd(ipc, IPC_CP2AP_MSG), st = rd(ipc, IPC_CP2AP_STATUS), k = (uint32_t)pin_get(&CP2AP_WAKEUP);

		(void)zuma_pcie0_msi_take();
		if (irq_msi_masked && link_up) {
			irq_msi_masked = 0;
			gic_v3_spi_unmask(INTID_MSI0);
		}
		for (unsigned i = 0; i < 10; i++) {
			if (itmon_hit[i] != itmon_said[i]) {
				uint64_t ns;

				itmon_said[i] = itmon_hit[i];
				absolutetime_to_nanoseconds(itmon_when[i], &ns);
				printf("modem: ITMON: bus error line SPI 0x%x fired at %llu ms (in a call: %u): masked\n",
				    itmon_spi[i], ns / 1000000ull, (unsigned)in_call);
			}
		}
		if (irq_storm > 1) {
			printf("modem: 9: the interrupt of the modem's %s pin fired without end: masked, by the clock from here\n",
			    irq_storm == 2 ? "wake" : "active");
			irq_storm = 1;
		}
		if (w != word || st != status || k != wake) {
			printf("modem: 9: the modem's word 0x%x, status 0x%x, its wake pin %u, active %d\n", w, st, k, pin_get(&CP2AP_CP_ACTIVE));
			word = w;
			status = st;
			wake = k;
		}
		if (crash_after_s != 0 && now_ms() - t_stay >= 1000ull * crash_after_s) {
			crash_after_s = 0;
			printf("modem: 9: a test: the modem asked to stop (the dump-request pin high, as Android's forced crash)\n");
			pin_out(&AP2CP_DUMP_NOTI, 1, 0);
		}
		if (pin_get(&CP2AP_CP_ACTIVE) == 0) {
			/*
			 * Its "active" pin low after the start: the modem's firmware stopped (a crash, as Android's driver takes
			 * it). What it left is said; then it is started again from the power sequence, three times at most.
			 */
			printf("modem: 9: THE MODEM STOPPED (its active pin is low): its word 0x%x, status 0x%x\n", w, st);
			zuma_gnss_state = 0;    /* (the receiver's power is the modem's) */
			shared_say("stopped");
			pins_say("stopped");
			boot_log_say();
			cellular_up = cellular_registered = cellular_bars = cellular_dbm = 0;
			cellular_radio = cellular_sim = -1;
			allow_said = false;
			if (link_up) {
				link_up = false;
				zuma_pcie0_down();
			}
			doorbell_owed = false;
			rfs.size = 0;
			if (++restarts > 8) {   /* (12-21) 3 -> 8: live restart tests */
				printf("modem: 9: started again three times already: left off\n");
				return;
			}
			printf("modem: 9: starting it again (%u)\n", restarts);
			if (radio_auto) {
				/* (12-21) the radio on again once the new modem has the card (else it stayed told "on": never sent) */
				radio_on = 0;
				radio_auto_done = false;
				sim_ready_ms = 0;
			}
			goto restart;
		}
		frames_say(&FMT_RX);
		raw_serve();
		if (link_sleep) {
			link_follow();
		}
		pin_send();
		slot_send();
		if (zuma_gnss_wanted) {
			zuma_gnss_wanted = 0;
			gnss_boot_run();
		}
		if (attach_due_ms != 0 && now_ms() >= attach_due_ms) {
			attach_due_ms = 0;
			attach_apn_send();       /* (stock: the attach APN ~4 s after the radio, then registered a second later) */
		}
		if (now_ms() - talked_at >= poke_ms) {
			poke_ms = poke_ms < 30000 ? poke_ms * 2 : 60000;
			(void)sit_request(SIT_GET_RADIO_POWER, NULL, 0);
		}
		if (radio_auto && !radio_auto_done) {
			/*
			 * (12-21) The radio on by itself each boot, as it registered by hand: 5 s after the card is ready (state 5),
			 * through the path below that gives the data profiles and the attach APN first. Once per boot: a later
			 * modem_radio=0 (by hand or the heat guard) is kept. Boot-arg modem_radio_auto=0: not.
			 */
			if (cellular_sim != 5) {
				sim_ready_ms = 0;
			} else if (sim_ready_ms == 0) {
				sim_ready_ms = now_ms();
			} else if (now_ms() - sim_ready_ms >= 5000) {
				radio_auto_done = true;
				if (!radio_on) {
					radio_on = 1;
					printf("modem: 9: the radio on by itself (the card ready; modem_radio_auto)\n");
				}
			}
		}
		if (radio_on != radio_told) {
			poke_ms = 3000;
			/* (kern.hakios.modem_radio written: 2 is on, 1 off, as the modem itself gives its state) */
			const uint8_t power[6] = { radio_on ? 2 : 1, 0, 0, 0, 0, 0 };

			radio_told = radio_on;
			if (radio_on) {
				static const uint8_t allow[1] = { 1 };

				data_profiles_send();
				(void)sit_request(SIT_ALLOW_DATA, allow, sizeof(allow));
			}
			if (radio_on) {
				attach_apn_send();      /* (12-21) before the radio */
				{
					const uint8_t m[4] = { rat_mask & 0xff, (rat_mask >> 8) & 0xff, (rat_mask >> 16) & 0xff, rat_mask >> 24 };

					(void)sit_request(0x074f, m, sizeof(m));
				}
			}
			(void)sit_request(SIT_SET_RADIO_POWER, power, sizeof(power));
			if (radio_on) {
				radio_on_said();
			}
			(void)sit_request(SIT_GET_RADIO_POWER, NULL, 0);
		}
		if (ask_every_s != 0 && now_ms() - t0 >= 1000ull * ask_every_s) {
			t0 = now_ms();
			(void)sit_request(SIT_GET_RADIO_POWER, NULL, 0);        /* (a request now and then: the wake from our side) */
		}
		if (now_ms() - t_said >= 60000) {
			t_said = now_ms();
			printf("modem: 9: a minute: %u turns of this loop; interrupts: MSI %u, wake pin %u, active pin %u; link sleeps %u, wakes %u\n",
			    turns, irq_count[0], irq_count[1], irq_count[2], link_sleeps, link_wakes);
			turns = 0;
		}
		turns++;
		/* with the link up the queues are looked at every 10 ms (and its idle time counted); asleep: once a second */
		stay_wait(doorbell_owed || (link_up && (!link_held() || now_ms() - talked_at < 1000)) ? 10 : link_up ? 100 : 1000);
	}
}

static volatile SInt32 modem_running;

static void
modem_thread(__unused void *a, __unused wait_result_t w)
{
	modem_run();
	printf("modem: the sequence ended at step %u (asked: %u)\n", step, steps);
	OSDecrementAtomic(&modem_running);
	thread_terminate(current_thread());
}

static void
modem_start(__unused thread_call_param_t a, __unused thread_call_param_t b)
{
	thread_t thread;

	if (!OSCompareAndSwap(0, 1, (volatile UInt32 *)&modem_running)) {
		return;
	}
	if (kernel_thread_start(modem_thread, NULL, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	} else {
		modem_running = 0;
	}
}

/* kern.hakios.modem_run=N, root: steps 1 to N now (while a sequence runs: EBUSY); read: the step it is at */
static int
modem_run_sysctl SYSCTL_HANDLER_ARGS
{
	int value = (int)step, error;

#pragma unused(arg1, arg2)
	error = sysctl_handle_int(oidp, &value, 0, req);
	if (error != 0 || req->newptr == USER_ADDR_NULL) {
		return error;
	}
	if (proc_suser(current_proc()) != 0) {
		return EPERM;
	}
	if (value < 1 || value > 9) {
		return EINVAL;
	}
	if (modem_running != 0) {
		return EBUSY;
	}
	steps = (unsigned)value;
	modem_start(NULL, NULL);
	return 0;
}
SYSCTL_PROC(_kern_hakios, OID_AUTO, modem_run, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_ANYBODY | CTLFLAG_LOCKED, NULL, 0, modem_run_sysctl, "I",
    "root: start the modem, steps 1 to N (zuma_modem.c)");
SYSCTL_UINT(_kern_hakios, OID_AUTO, modem_listen, CTLFLAG_RW | CTLFLAG_LOCKED, &listen_s, 0, "the seconds step 8 listens");
SYSCTL_UINT(_kern_hakios, OID_AUTO, modem_pktproc, CTLFLAG_RW | CTLFLAG_LOCKED, &pktproc_on, 0, "1: the packet processor (Android), 0: packets through the RAW queue; read at each modem start");
SYSCTL_UINT(_kern_hakios, OID_AUTO, modem_radio, CTLFLAG_RW | CTLFLAG_LOCKED, &radio_on, 0, "1: the radio on, 0: off (from step 8 on)");

/*
 * the phone's IMEI, as the bootloader gave it (before the modem is started too): for root and for who holds iOS's own
 * entitlement for it, as Settings does (About); in no log
 */
extern boolean_t IOCurrentTaskHasEntitlement(const char *entitlement);

static int
imei_sysctl SYSCTL_HANDLER_ARGS
{
	char text[17];

#pragma unused(arg1, arg2)
	if (proc_suser(current_proc()) != 0 && !IOCurrentTaskHasEntitlement("com.apple.coretelephony.Identity.get")) {
		return EPERM;
	}
	strlcpy(text, identity[0], sizeof(text));
	return sysctl_handle_string(oidp, text, sizeof(text), req);
}
SYSCTL_PROC(_kern_hakios, OID_AUTO, cellular_imei, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_ANYBODY | CTLFLAG_LOCKED, NULL, 0, imei_sysctl, "A",
    "root, and who holds com.apple.coretelephony.Identity.get: this phone's IMEI");

/* the IMEI for Settings without the modem: the bootloader's, read once (before the modem's thread can be there) */
static void
identity_early(__unused thread_call_param_t a, __unused thread_call_param_t b)
{
	const uint8_t *given;
	uint32_t n = 0;

	if (!OSCompareAndSwap(0, 1, (volatile UInt32 *)&modem_running)) {
		return;
	}
	if (abl_take() && (given = abl_property("/chosen/config", "imei1", &n)) != NULL) {
		memcpy(identity[0], given, n < 16 ? n : 16);
	}
	modem_running = 0;
}

static void
zuma_modem_init(void)
{
	static thread_call_t early;
	uint32_t caiman = 0;
	static thread_call_t call;
	uint32_t delay_s = 25;
	uint64_t deadline;

	/* (zbatt=1: the caiman image's; no other board has that copy at that address) */
	if (PE_parse_boot_argn("zbatt", &caiman, sizeof(caiman)) && caiman != 0) {
		early = thread_call_allocate(identity_early, NULL);
		clock_interval_to_deadline(4, NSEC_PER_SEC, &deadline);
		thread_call_enter_delayed(early, deadline);
	}
	PE_parse_boot_argn("modem_delay", &delay_s, sizeof(delay_s));
	PE_parse_boot_argn("modem_listen", &listen_s, sizeof(listen_s));
	PE_parse_boot_argn("modem_link_sleep", &link_sleep, sizeof(link_sleep));
	PE_parse_boot_argn("modem_radio", &radio_on, sizeof(radio_on));
	PE_parse_boot_argn("modem_crash_after", &crash_after_s, sizeof(crash_after_s));
	PE_parse_boot_argn("modem_irq", &use_irq, sizeof(use_irq));
	PE_parse_boot_argn("modem_ask_every", &ask_every_s, sizeof(ask_every_s));
	PE_parse_boot_argn("modem_allow", &allow_networks, sizeof(allow_networks));
	(void)PE_parse_boot_arg_str("modem_apn", attach_apn, sizeof(attach_apn));
	PE_parse_boot_argn("modem_ntw_auto", &ntw_auto, sizeof(ntw_auto));
	PE_parse_boot_argn("modem_sa", &sa_mode, sizeof(sa_mode));
	PE_parse_boot_argn("modem_minimal", &modem_minimal, sizeof(modem_minimal));
	if (modem_minimal) {
		allow_networks = 0;     /* (skips the networks and the whole SIM-ready block: data modem, voice, VoNR, selection, SA, APN) */
		printf("modem: minimal start: radio power alone, the modem left to its own settings\n");
	}
	PE_parse_boot_argn("modem_cc", cc_override, sizeof(cc_override));
	PE_parse_boot_argn("modem_nr_after", &nr_after_radio, sizeof(nr_after_radio));
	PE_parse_boot_argn("modem_rat_mask", &rat_mask, sizeof(rat_mask));
	PE_parse_boot_argn("modem_usage", &usage_setting, sizeof(usage_setting));
	PE_parse_boot_argn("modem_start_delay", &start_delay_s, sizeof(start_delay_s));
	PE_parse_boot_argn("modem_radio_auto", &radio_auto, sizeof(radio_auto));
	PE_parse_boot_argn("modem_call_audio", &call_audio, sizeof(call_audio));
	PE_parse_boot_argn("modem_dl_buffers", &dl_buffers, sizeof(dl_buffers));
	pktproc_on = pktproc_on_init;
	PE_parse_boot_argn("modem_pktproc", &pktproc_on, sizeof(pktproc_on));
	PE_parse_boot_argn("modem_carrier_id", carrier_id, sizeof(carrier_id));
	/* (the caiman image says zmodem=N: "modem" belongs to the Qualcomm boards' driver, mpss.c) */
	if (!PE_parse_boot_argn("zmodem", &steps, sizeof(steps)) || steps == 0) {
		return;
	}
	printf("modem: steps 1 to %u in %u s\n", steps, delay_s);
	call = thread_call_allocate(modem_start, NULL);
	clock_interval_to_deadline(delay_s, NSEC_PER_SEC, &deadline);
	thread_call_enter_delayed(call, deadline);
}
STARTUP(EARLY_BOOT, STARTUP_RANK_LAST, zuma_modem_init);
