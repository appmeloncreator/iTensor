/*
 * en0 over the USB cable on the Tensor G4 phones (caiman, Pixel 9 Pro): boot-arg usbnet=1.
 *
 * The phone's USB controller is a Synopsys DWC3 (usb@11210000/dwc3). ABL used it for fastboot just before it
 * started us, and leaves it powered and clocked with its PHY set up; only the device controller is restarted here
 * (soft reset, an event buffer, endpoint 0, run), as caiman-xnu's tegu_usb.c did on a Qualcomm phone (same DWC3
 * core; the Qualcomm wrapper's VBUS override is not needed: on this phone VBUS is the cable's own). High speed only.
 *
 * The function is a CDC NCM network adapter (USB class 2, subclass 0x0d), which Windows 11 (UsbNcm), Linux and
 * macOS drive with their own drivers. Each frame goes in a 16-bit NTB of its own; what the host sends may carry
 * several. The interface is HakiOS's en0 (include/board/net.h): this is its link.
 *
 * The address: 169.254.7.2/16, link-local, set here when the host first selects the data interface. Windows gives
 * its side of a network without DHCP an address of 169.254.0.0/16 by itself, so `ssh root@169.254.7.2` from the PC
 * needs nothing set up there.
 *
 * DMA: the phone's DMA is fenced (S2MPU) to what the bootloader used; the buffers are in its reserved window
 * abl@f8800000 (32 MiB), where U-Boot's storage driver has its own too: the page ABL had its USB event buffer in,
 * when that is in the window and clear of the storage's, else 0xfa000000. Boot-arg usbnet_dma=PA chooses.
 * Mapped cached, as board/ufs.c maps its buffer: each piece is cleaned and invalidated around the controller's use.
 *
 * Events are polled by a thread every millisecond; no interrupt.
 * References: Synopsys DWC3 databook as Linux drivers/usb/dwc3 uses it (gadget.c, ep0.c); USB CDC NCM 1.0.
 */
#include <kern/clock.h>
#include <kern/kalloc.h>
#include <kern/locks.h>
#include <kern/thread.h>
#include <machine/machine_routines.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <pexpert/pexpert.h>
#include <sys/kpi_mbuf.h>
#include <sys/kpi_socket.h>
#include <sys/socket.h>
#include <sys/sockio.h>
#include <net/if.h>
#include <netinet/in.h>
#include <mach/vm_param.h>
#include <vm/memory_types.h>
#include <net/kpi_interface.h>
#include <net/kpi_protocol.h>
#include <sys/board/net.h>
#include <sys/board/input.h>
extern void hakios_battery_report(const struct hakios_battery_state *b);

extern vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
extern vm_offset_t ml_io_map_unmappable(vm_offset_t phys_addr, vm_size_t size, unsigned int flags);
extern void FlushPoC_DcacheRegion(vm_offset_t va, size_t length);

/* the buffers are mapped cached (a device mapping faults on memcpy's unaligned accesses): cleaned and invalidated */
#define zu_sync(off, len)       FlushPoC_DcacheRegion((vm_offset_t)(zu.dma + (off)), (len))
static void zl_clean(void);             /* zuma_log.c */
static void zl_init(void);
void hakios_crumb(uint32_t what, uint32_t a, uint32_t b);
void hakios_zuma_usb_net_init(void);
void hakios_zuma_battery_init(void);
extern void (*hakios_halt_restart_hook)(boolean_t reboot);
static void zu_halt_restart(boolean_t reboot);
extern void (*hakios_reboot_begin_hook)(int howto);
static void zu_reboot_begin(int howto);

#define ZU_DWC3_PA      0x11210000UL
#define ZU_DWC3_SIZE    0x10000
#define ZU_UFS_PA       0x13200000UL
#define ZU_ABL_LO       0xf8800000ULL
#define ZU_ABL_HI       0xfa800000ULL

#define GSNPSID         0xc120
#define GCTL            0xc110
#define GEVNTADRLO      0xc400
#define GEVNTADRHI      0xc404
#define GEVNTSIZ        0xc408
#define GEVNTCOUNT      0xc40c
#define DCFG            0xc700
#define DCTL            0xc704
#define DEVTEN          0xc708
#define DSTS            0xc70c
#define DALEPENA        0xc720
#define DEPCMDPAR2(n)   (0xc800 + 0x10 * (n))
#define DEPCMDPAR1(n)   (0xc804 + 0x10 * (n))
#define DEPCMDPAR0(n)   (0xc808 + 0x10 * (n))
#define DEPCMD(n)       (0xc80c + 0x10 * (n))

#define DCTL_RUN_STOP   (1u << 31)
#define DCTL_CSFTRST    (1u << 30)
#define DSTS_DEVCTRLHLT (1u << 22)

#define DEPCMD_SETEPCONFIG       1
#define DEPCMD_SETTRANSFRESOURCE 2
#define DEPCMD_SETSTALL          4
#define DEPCMD_STARTTRANSFER     6
#define DEPCMD_DEPSTARTCFG       9
#define DEPCMD_CMDACT            (1u << 10)

#define TRB_HWO         (1u << 0)
#define TRB_LST         (1u << 1)
#define TRB_ISP_IMI     (1u << 10)
#define TRB_IOC         (1u << 11)
#define TRBCTL_NORMAL   (1u << 4)
#define TRBCTL_SETUP    (2u << 4)
#define TRBCTL_STATUS2  (3u << 4)
#define TRBCTL_STATUS3  (4u << 4)
#define TRBCTL_DATA     (5u << 4)

/* the DMA area, 64 KiB */
#define ZU_EVT          0x0000
#define ZU_EVT_SIZE     0x1000
#define ZU_TRB_OUT      0x1000
#define ZU_TRB_IN       0x1010
#define ZU_TRB_RX       0x1020
#define ZU_TRB_TX       0x1030
#define ZU_SETUP        0x1040
#define ZU_TRB_INT      0x1050
#define ZU_DATA         0x1100          /* ep0 data stage, 512 */
#define ZU_NOTIFY       0x1300          /* 16 */
#define ZU_RX           0x4000          /* one NTB from the host */
#define ZU_RX_SIZE      0x4000
#define ZU_TX           0x8000          /* one NTB to the host */
#define ZU_TX_SIZE      0x1000
#define ZU_DMA_SIZE     0x10000

#define EP_RX           2               /* 0x01 bulk OUT */
#define EP_TX           3               /* 0x81 bulk IN */
#define EP_INT          5               /* 0x82 interrupt IN */

#define ZU_TXQ          32
#define ZU_NTB_IN_MAX   ZU_TX_SIZE
#define ZU_DGRAM_AT     32              /* where the one datagram of an NTB we send starts */

static struct {
	vm_offset_t dwc;
	uint8_t *   dma;
	uint64_t    dma_pa;
	uint32_t    evt_pos;
	enum { EP0_SETUP, EP0_DATA, EP0_WAIT_STATUS2, EP0_WAIT_STATUS3, EP0_STATUS } state;
	bool        data_in;
	bool        configured;
	bool        link;
	bool        addressed;      /* the address has been put on en0 */
	bool        want_address;
	uint8_t     data_alt;
	int         notify_next;    /* -1: none; else which notification goes when the interrupt endpoint is free */
	bool        int_busy;
	uint8_t     xfer[6];        /* per endpoint: 0x80 | the transfer resource of the transfer started, 0 none */
	uint32_t    resets;
	lck_mtx_t * lock;
	uint8_t     txq[ZU_TXQ][HAKIOS_NET_FRAME_MAX];
	uint16_t    txq_len[ZU_TXQ];
	unsigned    txq_head, txq_count;
	bool        tx_busy;
	uint16_t    tx_seq;
	uint64_t    rx_frames, tx_frames, rx_bad, events;
} zu;

static const uint8_t zu_phone_mac[6] = { 0x02, 0x00, 0x5e, 0x77, 0xee, 0x02 };

static inline void
zu_wr(uint32_t off, uint32_t v)
{
	*(volatile uint32_t *)(zu.dwc + off) = v;
	__asm__ volatile ("dsb sy" ::: "memory");
}

static inline uint32_t
zu_rd(uint32_t off)
{
	uint32_t v = *(volatile uint32_t *)(zu.dwc + off);
	__asm__ volatile ("dmb oshld" ::: "memory");
	return v;
}

static int
zu_epcmd(unsigned ep, uint32_t cmd, uint32_t p0, uint32_t p1, uint32_t p2)
{
	zu_wr(DEPCMDPAR0(ep), p0);
	zu_wr(DEPCMDPAR1(ep), p1);
	zu_wr(DEPCMDPAR2(ep), p2);
	zu_wr(DEPCMD(ep), cmd | DEPCMD_CMDACT);
	for (int i = 0; i < 1000; i++) {
		uint32_t v = zu_rd(DEPCMD(ep));
		if (!(v & DEPCMD_CMDACT)) {
			if ((v >> 12) & 0xf) {
				printf("usbnet: ep%u command %u: status %u\n", ep, cmd & 0xf, (v >> 12) & 0xf);
				return -1;
			}
			return 0;
		}
		delay(1);
	}
	printf("usbnet: ep%u command %u: timed out\n", ep, cmd & 0xf);
	return -1;
}

static void
zu_start_trb(unsigned ep, uint32_t trb, uint32_t buf, uint32_t len, uint32_t ctl)
{
	volatile uint32_t *t = (volatile uint32_t *)(zu.dma + trb);
	uint64_t bpa = zu.dma_pa + buf, tpa = zu.dma_pa + trb;

	t[0] = (uint32_t)bpa;
	t[1] = (uint32_t)(bpa >> 32);
	t[2] = len;
	t[3] = ctl | TRB_HWO | TRB_LST | TRB_ISP_IMI | TRB_IOC;
	zu_sync(trb, 16);
	if (len) {
		zu_sync(buf, len);
	}
	if (zu_epcmd(ep, DEPCMD_STARTTRANSFER, (uint32_t)(tpa >> 32), (uint32_t)tpa, 0) == 0) {
		zu.xfer[ep] = (uint8_t)(0x80 | ((zu_rd(DEPCMD(ep)) >> 16) & 0x7f));
	}
}

/* The transfer started on `ep`, ended (DEPCMD END TRANSFER, ForceRM): after a bus reset or an unplugging. */
static void
zu_end_transfer(unsigned ep)
{
	if (zu.xfer[ep] & 0x80) {
		(void)zu_epcmd(ep, 8u | ((uint32_t)(zu.xfer[ep] & 0x7f) << 16) | (1u << 11), 0, 0, 0);
		delay(100);
		zu.xfer[ep] = 0;
	}
}

static void zu_set_link(bool up);
static void zu_ep0_start(unsigned ep, uint32_t buf, uint32_t len, uint32_t ctl);

/*
 * The host is gone or starts over (a bus reset: every time the cable is put back in, or the PC resets the port): the
 * data endpoints' transfers ended and the endpoints disabled, the configuration forgotten, ep0 back to waiting for a
 * SETUP -- so the next enumeration configures everything afresh and the network comes back by itself. Before
 * 12-13 the configuration was kept and the next SET_CONFIGURATION did nothing: unplugged once, no SSH until a reboot.
 */
static void
zu_forget_host(const char *why)
{
	static const unsigned eps[] = { EP_RX, EP_TX, EP_INT };

	zu_set_link(false);
	for (unsigned i = 0; i < 3; i++) {
		zu_end_transfer(eps[i]);
	}
	zu_wr(DALEPENA, zu_rd(DALEPENA) & ~((1u << EP_RX) | (1u << EP_TX) | (1u << EP_INT)));
	zu.configured = false;
	zu.data_alt = 0;
	zu.tx_busy = false;
	zu.int_busy = false;
	zu.notify_next = -1;
	if (zu.state != EP0_SETUP) {
		zu_end_transfer(0);
		zu_end_transfer(1);
		zu.state = EP0_SETUP;
		zu_ep0_start(0, ZU_SETUP, 8, TRBCTL_SETUP);
	}
	zu.resets++;
	printf("usbnet: %s: the host forgotten (%u times); the next enumeration starts afresh\n", why, zu.resets);
}

static void
zu_ep0_start(unsigned ep, uint32_t buf, uint32_t len, uint32_t ctl)
{
	zu_start_trb(ep, ep ? ZU_TRB_IN : ZU_TRB_OUT, buf, len, ctl);
}

static void
zu_start_setup(void)
{
	zu.state = EP0_SETUP;
	zu_ep0_start(0, ZU_SETUP, 8, TRBCTL_SETUP);
}

static void
zu_stall(void)
{
	zu_epcmd(0, DEPCMD_SETSTALL, 0, 0, 0);
	zu_start_setup();
}

/* ---- descriptors: an NCM function behind an interface association ------------------------------------------- */

static const uint8_t zu_dev_desc[18] = {
	18, 1, 0x00, 0x02, 0xef, 0x02, 0x01, 64,        /* USB 2.0; class from the interface association */
	0x09, 0x12, 0x01, 0x00, 0x00, 0x01, 1, 2, 3, 1, /* VID 0x1209 PID 0x0001: pid.codes' test ID */
};
static const uint8_t zu_cfg_desc[94] = {
	9, 2, 94, 0, 2, 1, 0, 0x80, 250,
	8, 0x0b, 0, 2, 0x02, 0x0d, 0x00, 0,                     /* association: interfaces 0 and 1, CDC NCM */
	9, 4, 0, 0, 1, 0x02, 0x0d, 0x00, 0,                     /* communication interface 0, NCM */
	5, 0x24, 0x00, 0x10, 0x01,                              /* header, CDC 1.10 */
	5, 0x24, 0x06, 0, 1,                                    /* union: control 0, data 1 */
	13, 0x24, 0x0f, 4, 0, 0, 0, 0, 0xea, 0x05, 0, 0, 0,     /* Ethernet: MAC string 4, segments of 1514 */
	6, 0x24, 0x1a, 0x00, 0x01, 0x00,                        /* NCM 1.0, no optional requests */
	7, 5, 0x82, 0x03, 16, 0, 9,                             /* notifications: interrupt IN, 16 bytes */
	9, 4, 1, 0, 0, 0x0a, 0x00, 0x01, 0,                     /* data interface 1, alternate 0: no endpoints */
	9, 4, 1, 1, 2, 0x0a, 0x00, 0x01, 0,                     /* alternate 1: the two bulk endpoints */
	7, 5, 0x81, 0x02, 0x00, 0x02, 0,
	7, 5, 0x01, 0x02, 0x00, 0x02, 0,
};
static const char *const zu_strings[] = {
	NULL, "HakiOS", "HakiOS caiman (USB network)", "0001", "02005E77EE01",  /* 4: the host side's MAC */
};

static uint32_t
zu_string(unsigned idx, uint8_t *out)
{
	if (idx == 0) {
		out[0] = 4; out[1] = 3; out[2] = 0x09; out[3] = 0x04;
		return 4;
	}
	if (idx >= sizeof(zu_strings) / sizeof(zu_strings[0])) {
		return 0;
	}
	uint32_t n = 2;
	for (const char *s = zu_strings[idx]; *s && n < 126; s++) {
		out[n++] = (uint8_t)*s;
		out[n++] = 0;
	}
	out[0] = (uint8_t)n;
	out[1] = 3;
	return n;
}

static inline void
zu_put16(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8);
}

static inline void
zu_put32(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
}

static inline uint32_t
zu_get16(const uint8_t *p)
{
	return (uint32_t)p[0] | (uint32_t)p[1] << 8;
}

static inline uint32_t
zu_get32(const uint8_t *p)
{
	return zu_get16(p) | zu_get16(p + 2) << 16;
}

/* ---- notifications: the speed, then "connected" ------------------------------------------------------------- */

static void
zu_notify_kick(void)
{
	uint8_t *n = zu.dma + ZU_NOTIFY;
	uint32_t len;

	if (zu.int_busy || zu.notify_next < 0 || !zu.configured) {
		return;
	}
	if (zu.notify_next == 0) {      /* CONNECTION_SPEED_CHANGE: 480 Mbit/s both ways */
		n[0] = 0xa1; n[1] = 0x2a; zu_put16(n + 2, 0); zu_put16(n + 4, 0); zu_put16(n + 6, 8);
		zu_put32(n + 8, 480000000); zu_put32(n + 12, 480000000);
		len = 16;
		zu.notify_next = 1;
	} else {                        /* NETWORK_CONNECTION: connected */
		n[0] = 0xa1; n[1] = 0x00; zu_put16(n + 2, 1); zu_put16(n + 4, 0); zu_put16(n + 6, 0);
		len = 8;
		zu.notify_next = -1;
	}
	zu.int_busy = true;
	zu_start_trb(EP_INT, ZU_TRB_INT, ZU_NOTIFY, len, TRBCTL_NORMAL);
}

/* ---- frames ------------------------------------------------------------------------------------------------- */

static void
zu_rx_arm(void)
{
	zu_start_trb(EP_RX, ZU_TRB_RX, ZU_RX, ZU_RX_SIZE, TRBCTL_NORMAL);
}

static bool zu_dhcp(const uint8_t *f, uint32_t len);

/* usbnet_unit=1: en1 (then en0 is the Wi-Fi's: board/zuma_pcie.c zpcie_unit=0), as Jesvi-iOS has its USB network */
static uint32_t zu_unit;

/* An NTB from the host: each datagram of each of its NDPs to en<zu_unit>. */
static void
zu_rx_done(void)
{
	volatile uint32_t *t = (volatile uint32_t *)(zu.dma + ZU_TRB_RX);
	uint32_t len, ndp, hops = 0;
	const uint8_t *b = zu.dma + ZU_RX;

	zu_sync(ZU_TRB_RX, 16);
	len = ZU_RX_SIZE - (t[2] & 0xffffff);
	zu_sync(ZU_RX, len);

	if (len < 12 || zu_get32(b) != 0x484d434e /* NCMH */ || zu_get16(b + 4) != 12) {
		zu.rx_bad++;
		goto again;
	}
	if (zu_get16(b + 8) < len) {
		len = zu_get16(b + 8);
	}
	for (ndp = zu_get16(b + 10); ndp != 0 && hops < 8; hops++) {
		uint32_t ndp_len;

		if (ndp + 16 > len || (zu_get32(b + ndp) != 0x304d434e /* NCM0 */ && zu_get32(b + ndp) != 0x314d434e)) {
			zu.rx_bad++;
			break;
		}
		ndp_len = zu_get16(b + ndp + 4);
		if (ndp + ndp_len > len) {
			zu.rx_bad++;
			break;
		}
		for (uint32_t e = ndp + 8; e + 4 <= ndp + ndp_len; e += 4) {
			uint32_t at = zu_get16(b + e), n = zu_get16(b + e + 2);

			if (at == 0 || n == 0) {
				break;
			}
			if (at + n > len || n < 14 || n > HAKIOS_NET_FRAME_MAX) {
				zu.rx_bad++;
				continue;
			}
			zu.rx_frames++;
			if (!zu_dhcp(b + at, n)) {
				hakios_net_input_unit(zu_unit, b + at, n);
			}
		}
		ndp = zu_get16(b + ndp + 6);
	}
again:
	zu_rx_arm();
}

/*
 * The next queued frame in an NTB of its own, when the IN endpoint is free. The thread's alone: zu.lock guards only
 * the queue (zu_transmit() is called by the network stack, which a frame handed to it may call back into).
 */
static void
zu_tx_kick(void)
{
	uint8_t *b = zu.dma + ZU_TX;
	uint32_t len, block;

	if (zu.tx_busy || !zu.configured || zu.data_alt != 1) {
		return;
	}
	lck_mtx_lock(zu.lock);
	if (zu.txq_count == 0) {
		lck_mtx_unlock(zu.lock);
		return;
	}
	len = zu.txq_len[zu.txq_head];
	memcpy(b + ZU_DGRAM_AT, zu.txq[zu.txq_head], len);
	zu.txq_head = (zu.txq_head + 1) % ZU_TXQ;
	zu.txq_count--;
	lck_mtx_unlock(zu.lock);
	block = ZU_DGRAM_AT + len;
	if (block % 512 == 0) {
		b[block++] = 0;          /* (a block of a whole number of packets would need a zero-length packet after it) */
	}
	zu_put32(b, 0x484d434e);        /* NTH16 */
	zu_put16(b + 4, 12);
	zu_put16(b + 6, zu.tx_seq++);
	zu_put16(b + 8, block);
	zu_put16(b + 10, 12);
	zu_put32(b + 12, 0x304d434e);   /* NDP16 at 12: one datagram, then the end */
	zu_put16(b + 16, 16);
	zu_put16(b + 18, 0);
	zu_put16(b + 20, ZU_DGRAM_AT);
	zu_put16(b + 22, len);
	zu_put16(b + 24, 0);
	zu_put16(b + 26, 0);
	zu_put32(b + 28, 0);
	zu.tx_busy = true;
	zu.tx_frames++;
	zu_start_trb(EP_TX, ZU_TRB_TX, ZU_TX, block, TRBCTL_NORMAL);
}

static bool
zu_transmit(mbuf_t packet, size_t length)
{
	bool sent = false;

	if (length > HAKIOS_NET_FRAME_MAX || length < 14) {
		return false;
	}
	lck_mtx_lock(zu.lock);
	if (zu.link && zu.txq_count < ZU_TXQ) {
		unsigned slot = (zu.txq_head + zu.txq_count) % ZU_TXQ;

		if (mbuf_copydata(packet, 0, length, zu.txq[slot]) == 0) {
			zu.txq_len[slot] = (uint16_t)length;
			zu.txq_count++;
			sent = true;
		}
	}
	lck_mtx_unlock(zu.lock);
	return sent;
}

static struct hakios_net_link zu_link = {
	.name = "usb-ncm",
	.unit = 0,
	.address = { 0x02, 0x00, 0x5e, 0x77, 0xee, 0x02 },
	.wireless = false,
	.up = false,
	.transmit = zu_transmit,
	.poll = NULL,
};

/*
 * A second address off the link-local range, as Jesvi-iOS's USB network has it (redwood_usbnet.c, 10.77.0.2 and a DHCP
 * server for the computer): the phone 10.77.0.2/24 on this interface next to 169.254.7.2, and the PC given 10.77.0.1 by
 * the few lines below (OFFER to DISCOVER, ACK to REQUEST; no router, no DNS: the PC's own network stays its own). iOS's
 * IPConfiguration manages 169.254/16 itself (one link-local interface at a time): when the Wi-Fi's DHCP failed (12-13)
 * the cable's 169.254.7.2 stopped answering. 10.77.0.2 is outside that.
 */
#define ZU_PHONE_IP     0x0a4d0002u     /* 10.77.0.2 */
#define ZU_PC_IP        0x0a4d0001u     /* 10.77.0.1 */
#define ZU_NET_MASK     0xffffff00u

static uint32_t zu_dhcp_said;

static void
zu_be32(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v;
}

static uint16_t
zu_ip_sum(const uint8_t *p, size_t n)
{
	uint32_t s = 0;

	for (size_t i = 0; i + 1 < n; i += 2) {
		s += (uint32_t)(p[i] << 8 | p[i + 1]);
	}
	while (s >> 16) {
		s = (s & 0xffff) + (s >> 16);
	}
	return (uint16_t)~s;
}

/* A DHCP request from the PC (UDP 68 to 67)? Answered here, and true: not handed to the stack. */
static bool
zu_dhcp(const uint8_t *f, uint32_t len)
{
	const uint8_t *ip = f + 14, *udp, *bp, *o, *end = f + len;
	uint8_t kind = 0, out[14 + 20 + 8 + 300], *oi = out + 14, *ou = oi + 20, *ob = ou + 8, *w;

	if (len < 14 + 20 + 8 + 240 || f[12] != 0x08 || f[13] != 0x00 || (ip[0] >> 4) != 4 || ip[9] != 17) {
		return false;
	}
	udp = ip + 4 * (ip[0] & 0xf);
	if (udp + 8 + 240 > end || (udp[0] << 8 | udp[1]) != 68 || (udp[2] << 8 | udp[3]) != 67) {
		return false;
	}
	bp = udp + 8;
	if (bp[0] != 1 || bp[236] != 99 || bp[237] != 130 || bp[238] != 83 || bp[239] != 99) {
		return true;
	}
	for (o = bp + 240; o < end && *o != 255;) {
		if (*o == 0) {
			o++;
			continue;
		}
		if (o + 2 > end || o + 2 + o[1] > end) {
			break;
		}
		if (o[0] == 53 && o[1] == 1) {
			kind = o[2];
		}
		o += 2 + o[1];
	}
	if (kind != 1 && kind != 3) {           /* DISCOVER and REQUEST answered; the rest needs nothing */
		return true;
	}
	bzero(out, sizeof(out));
	memset(out, 0xff, 6);
	memcpy(out + 6, zu_link.address, 6);
	out[12] = 0x08;
	ob[0] = 2; ob[1] = 1; ob[2] = 6;        /* BOOTREPLY, Ethernet */
	memcpy(ob + 4, bp + 4, 4);              /* xid */
	memcpy(ob + 10, bp + 10, 2);            /* flags */
	zu_be32(ob + 16, ZU_PC_IP);             /* yiaddr */
	zu_be32(ob + 20, ZU_PHONE_IP);          /* siaddr */
	memcpy(ob + 28, bp + 28, 16);           /* chaddr */
	ob[236] = 99; ob[237] = 130; ob[238] = 83; ob[239] = 99;
	w = ob + 240;
	*w++ = 53; *w++ = 1; *w++ = kind == 1 ? 2 : 5;            /* OFFER / ACK */
	*w++ = 54; *w++ = 4; zu_be32(w, ZU_PHONE_IP); w += 4;      /* server */
	*w++ = 51; *w++ = 4; zu_be32(w, 86400); w += 4;            /* lease: a day */
	*w++ = 1; *w++ = 4; zu_be32(w, ZU_NET_MASK); w += 4;
	*w++ = 255;
	ou[1] = 67; ou[3] = 68; ou[4] = (uint8_t)((8 + 300) >> 8); ou[5] = (uint8_t)(8 + 300);  /* no UDP checksum */
	oi[0] = 0x45; oi[2] = (uint8_t)((20 + 8 + 300) >> 8); oi[3] = (uint8_t)(20 + 8 + 300); oi[8] = 64; oi[9] = 17;
	zu_be32(oi + 12, ZU_PHONE_IP);
	zu_be32(oi + 16, 0xffffffffu);
	{
		uint16_t sum = zu_ip_sum(oi, 20);

		oi[10] = (uint8_t)(sum >> 8); oi[11] = (uint8_t)sum;
	}
	lck_mtx_lock(zu.lock);
	if (zu.txq_count < ZU_TXQ) {
		unsigned slot = (zu.txq_head + zu.txq_count) % ZU_TXQ;

		memcpy(zu.txq[slot], out, sizeof(out));
		zu.txq_len[slot] = (uint16_t)sizeof(out);
		zu.txq_count++;
	}
	lck_mtx_unlock(zu.lock);
	if (zu_dhcp_said++ < 16) {
		printf("usbnet: DHCP %s to the PC: 10.77.0.1 (the phone: ssh root@10.77.0.2)\n", kind == 1 ? "OFFER" : "ACK");
	}
	return true;
}

static void
zu_set_link(bool up)
{
	if (zu.link == up) {
		return;
	}
	zu.link = up;
	if (up) {
		zu.want_address = !zu.addressed;
	} else {
		lck_mtx_lock(zu.lock);
		zu.txq_count = 0;
		lck_mtx_unlock(zu.lock);
		zu.tx_busy = false;
	}
	printf("usbnet: link %s\n", up ? "UP: the host has selected the data interface" : "down");
	hakios_net_link_state_unit(zu_unit, up);
}

/* 169.254.7.2/16 on en0. */
static void
zu_address(void)
{
	struct ifaliasreq ifra;
	struct sockaddr_in *a;
	socket_t so = NULL;
	errno_t err;

	bzero(&ifra, sizeof(ifra));
	snprintf(ifra.ifra_name, sizeof(ifra.ifra_name), "en%u", zu_unit);
	a = (struct sockaddr_in *)&ifra.ifra_addr;
	a->sin_len = sizeof(*a); a->sin_family = AF_INET; a->sin_addr.s_addr = htonl(0xa9fe0702);       /* 169.254.7.2 */
	a = (struct sockaddr_in *)&ifra.ifra_mask;
	a->sin_len = sizeof(*a); a->sin_family = AF_INET; a->sin_addr.s_addr = htonl(0xffff0000);
	a = (struct sockaddr_in *)&ifra.ifra_broadaddr;
	a->sin_len = sizeof(*a); a->sin_family = AF_INET; a->sin_addr.s_addr = htonl(0xa9feffff);
	{
		ifnet_t ifp = NULL;

		char name[8];

		snprintf(name, sizeof(name), "en%u", zu_unit);
		if (ifnet_find_by_name(name, &ifp) == 0 && ifp != NULL) {
			(void)proto_plumb(PF_INET, ifp);        /* (EEXIST when configd has done it) */
			ifnet_release(ifp);
		}
	}
	err = sock_socket(PF_INET, SOCK_DGRAM, 0, NULL, NULL, &so);
	if (err == 0) {
		err = sock_ioctl(so, SIOCAIFADDR, &ifra);
		sock_close(so);
	}
	zu.addressed = err == 0;
	printf("usbnet: en%u 169.254.7.2/16 %s (%d): from the PC, ssh root@169.254.7.2\n", zu_unit, err ? "NOT set" : "set", err);
	{
		errno_t e2;

		a = (struct sockaddr_in *)&ifra.ifra_addr;
		a->sin_addr.s_addr = htonl(ZU_PHONE_IP);
		a = (struct sockaddr_in *)&ifra.ifra_mask;
		a->sin_addr.s_addr = htonl(ZU_NET_MASK);
		a = (struct sockaddr_in *)&ifra.ifra_broadaddr;
		a->sin_addr.s_addr = htonl(ZU_PHONE_IP | ~ZU_NET_MASK);
		e2 = sock_socket(PF_INET, SOCK_DGRAM, 0, NULL, NULL, &so);
		if (e2 == 0) {
			e2 = sock_ioctl(so, SIOCAIFADDR, &ifra);
			sock_close(so);
		}
		printf("usbnet: en%u 10.77.0.2/24 %s (%d): the PC gets 10.77.0.1 by DHCP, ssh root@10.77.0.2\n", zu_unit,
		    e2 ? "NOT set" : "set", e2);
	}
}

/* ---- endpoint 0 ---------------------------------------------------------------------------------------------- */

static void
zu_configure(void)
{
	if (zu.configured) {
		return;
	}
	if (zu_epcmd(0, DEPCMD_DEPSTARTCFG | (2u << 16), 0, 0, 0) ||
	    zu_epcmd(EP_RX, DEPCMD_SETEPCONFIG, (2u << 1) | (512u << 3), (1u << 8) | ((uint32_t)EP_RX << 25), 0) ||
	    zu_epcmd(EP_RX, DEPCMD_SETTRANSFRESOURCE, 1, 0, 0) ||
	    zu_epcmd(EP_TX, DEPCMD_SETEPCONFIG, (2u << 1) | (512u << 3) | (1u << 17), (1u << 8) | ((uint32_t)EP_TX << 25), 0) ||
	    zu_epcmd(EP_TX, DEPCMD_SETTRANSFRESOURCE, 1, 0, 0) ||
	    zu_epcmd(EP_INT, DEPCMD_SETEPCONFIG, (3u << 1) | (16u << 3) | (2u << 17),
	    (1u << 8) | (8u << 16) | ((uint32_t)EP_INT << 25), 0) ||
	    zu_epcmd(EP_INT, DEPCMD_SETTRANSFRESOURCE, 1, 0, 0)) {
		printf("usbnet: the data endpoints could not be set up\n");
		return;
	}
	zu_wr(DALEPENA, zu_rd(DALEPENA) | (1u << EP_RX) | (1u << EP_TX) | (1u << EP_INT));
	zu.configured = true;
	zu_rx_arm();
	printf("usbnet: configured: NCM endpoints set up\n");
}

/* NCM's own requests (to interface 0). Returns the bytes of an IN answer, or -1 to stall. */
static int
zu_ncm_request(uint8_t req, uint16_t length, uint8_t *data)
{
	switch (req) {
	case 0x80:                      /* GET_NTB_PARAMETERS */
		bzero(data, 28);
		zu_put16(data, 28);
		zu_put16(data + 2, 0x0001);             /* 16-bit NTBs only */
		zu_put32(data + 4, ZU_NTB_IN_MAX);      /* the largest NTB we send */
		zu_put16(data + 8, 4);                  /* datagrams we send: aligned to 4 */
		zu_put16(data + 12, 4);
		zu_put32(data + 16, ZU_RX_SIZE);        /* the largest NTB we take */
		zu_put16(data + 20, 4);
		zu_put16(data + 24, 4);
		return 28;
	case 0x83:                      /* GET_NTB_FORMAT: 16-bit */
		zu_put16(data, 0);
		return 2;
	case 0x85:                      /* GET_NTB_INPUT_SIZE */
		zu_put32(data, ZU_NTB_IN_MAX);
		return 4;
	case 0x84:                      /* SET_NTB_FORMAT */
	case 0x86:                      /* SET_NTB_INPUT_SIZE (its data taken and not used: ours stay one frame each) */
	case 0x43:                      /* SET_ETHERNET_PACKET_FILTER */
	case 0x40: case 0x41: case 0x42:  /* multicast filters, power management filters */
		return 0;
	default:
		(void)length;
		return -1;
	}
}

static void
zu_setup(void)
{
	const uint8_t *st = zu.dma + ZU_SETUP;
	uint8_t *data = zu.dma + ZU_DATA;
	uint8_t type = st[0], req = st[1];
	uint16_t value = (uint16_t)zu_get16(st + 2), index = (uint16_t)zu_get16(st + 4), length = (uint16_t)zu_get16(st + 6);
	int n = 0;
	bool ok = true;

	zu.data_in = (type & 0x80) != 0;
	if ((type & 0x60) == 0x20) {            /* class */
		n = zu_ncm_request(req, length, data);
		ok = n >= 0;
		if (!zu.data_in) {
			n = 0;
		}
	} else if ((type & 0x60) != 0) {
		ok = false;
	} else if (req == 6) {                  /* GET_DESCRIPTOR */
		switch (value >> 8) {
		case 1: memcpy(data, zu_dev_desc, sizeof(zu_dev_desc)); n = sizeof(zu_dev_desc); break;
		case 2: memcpy(data, zu_cfg_desc, sizeof(zu_cfg_desc)); n = sizeof(zu_cfg_desc); break;
		case 3: n = (int)zu_string(value & 0xff, data); ok = n != 0; break;
		default: ok = false; break;
		}
	} else if (req == 5) {                  /* SET_ADDRESS */
		zu_wr(DCFG, (zu_rd(DCFG) & ~(0x7fu << 3)) | ((uint32_t)(value & 0x7f) << 3));
		printf("usbnet: address %u\n", value & 0x7f);
	} else if (req == 9) {                  /* SET_CONFIGURATION */
		if (value == 1) {
			zu_configure();
		} else if (value == 0 && zu.configured) {
			zu_forget_host("unconfigured");
		}
	} else if (req == 8) {                  /* GET_CONFIGURATION */
		data[0] = zu.configured ? 1 : 0; n = 1;
	} else if (req == 0) {                  /* GET_STATUS */
		data[0] = 0; data[1] = 0; n = 2;
	} else if (req == 11) {                 /* SET_INTERFACE */
		if (index == 1) {
			zu.data_alt = (uint8_t)value;
			if (value == 1 && zu.configured) {
				zu.notify_next = 0;
				zu_notify_kick();
				zu_set_link(true);
			} else {
				zu_set_link(false);
			}
		}
	} else if (req == 10) {                 /* GET_INTERFACE */
		data[0] = index == 1 ? zu.data_alt : 0; n = 1;
	} else if (req == 1 || req == 3) {      /* CLEAR_FEATURE, SET_FEATURE */
	} else {
		ok = false;
	}
	if (!ok) {
		zu_stall();
		return;
	}
	if (length == 0) {
		zu.state = EP0_WAIT_STATUS2;
		return;
	}
	zu.state = EP0_DATA;
	if (zu.data_in) {
		zu_ep0_start(1, ZU_DATA, (uint32_t)n > length ? length : (uint32_t)n, TRBCTL_DATA);
	} else {
		zu_ep0_start(0, ZU_DATA, 64, TRBCTL_DATA);
	}
}

static void
zu_event(uint32_t ev)
{
	if (ev & 1) {                           /* device event */
		uint32_t type = (ev >> 8) & 0xf;

		if (type == 1) {                /* bus reset */
			zu_wr(DCFG, zu_rd(DCFG) & ~(0x7fu << 3));
			zu_forget_host("bus reset");
		} else if (type == 2) {         /* connect done: ep0's packets are 64 bytes at high speed */
			zu_epcmd(0, DEPCMD_SETEPCONFIG, (64u << 3) | (2u << 30), (1u << 8) | (1u << 10), 0);
			zu_epcmd(1, DEPCMD_SETEPCONFIG, (64u << 3) | (2u << 30), (1u << 8) | (1u << 10) | (1u << 25), 0);
			printf("usbnet: connected to a host, speed %u\n", zu_rd(DSTS) & 7);
		} else if (type == 0) {
			zu_wr(DCFG, zu_rd(DCFG) & ~(0x7fu << 3));
			zu_forget_host("disconnected");
		}
		return;
	}
	unsigned ep = (ev >> 1) & 0x1f, type = (ev >> 6) & 0xf, status = (ev >> 12) & 0xf;

	if (type == 1 && ep < 6) {
		zu.xfer[ep] = 0;                /* XferComplete: the transfer (its last TRB) is over, its resource free */
	}

	if (ep == EP_RX && type == 1) {
		zu_rx_done();
		return;
	}
	if (ep == EP_TX && type == 1) {
		zu.tx_busy = false;
		zu_tx_kick();
		return;
	}
	if (ep == EP_INT && type == 1) {
		zu.int_busy = false;
		zu_notify_kick();
		return;
	}
	if (ep > 1) {
		return;
	}
	if (type == 1) {                        /* XferComplete */
		switch (zu.state) {
		case EP0_SETUP:
			zu_sync(ZU_SETUP, 8);
			zu_setup();
			break;
		case EP0_DATA:
			zu.state = EP0_WAIT_STATUS3;
			break;
		case EP0_STATUS:
			zu_start_setup();
			break;
		default:
			break;
		}
		return;
	}
	if (type == 3 && status == 2 && (zu.state == EP0_WAIT_STATUS2 || zu.state == EP0_WAIT_STATUS3)) {
		uint32_t ctl = zu.state == EP0_WAIT_STATUS3 ? TRBCTL_STATUS3 : TRBCTL_STATUS2;

		zu.state = EP0_STATUS;
		zu_ep0_start(ep, ZU_DATA, 0, ctl);
	}
}

/*
 * The cable back (12-13): unplugged, the PHY loses its state (Google's driver brings it up at every plug) and the controller
 * hears nothing more -- no disconnect, no reset; the PC saw no device at all until a reboot. The charger's look at VBUS
 * (zc_policy, every 10 s) sets zu_replug when VBUS comes back; this thread then forgets the host and brings the PHY and the
 * controller up again as at boot.
 */
static volatile int zu_replug;
static void zu_phy_up(void);
static bool zu_core_start(void);

static void
zu_restart(void)
{
	zu_set_link(false);
	zu.configured = false;
	zu.data_alt = 0;
	zu.tx_busy = false;
	zu.int_busy = false;
	zu.notify_next = -1;
	for (unsigned ep = 0; ep < 6; ep++) {
		zu.xfer[ep] = 0;
	}
	zu.resets++;
	zu_phy_up();
	printf("usbnet: the cable is back: PHY and controller started again (%s)\n", zu_core_start() ? "running" : "FAILED");
}

static void
zu_thread(__unused void *parameter, __unused wait_result_t result)
{
	uint64_t ticks = 0;
	unsigned quiet = 0;             /* looks in a row with nothing to do: past 200, one look every 10 ms (12-13, power) */

	for (;;) {
		uint32_t count = zu_rd(GEVNTCOUNT) & 0xffff;
		const uint64_t frames_before = zu.rx_frames + zu.tx_frames;

		if (count) {
			zu_sync(ZU_EVT, ZU_EVT_SIZE);
			for (uint32_t done = 0; done < count; done += 4) {
				uint32_t ev = *(volatile uint32_t *)(zu.dma + ZU_EVT + zu.evt_pos);

				zu.evt_pos = (zu.evt_pos + 4) % ZU_EVT_SIZE;
				zu.events++;
				zu_event(ev);
			}
			zu_wr(GEVNTCOUNT, count);
		}
		if (zu_replug) {
			zu_replug = 0;
			zu_restart();
			continue;
		}
		zu_tx_kick();
		if (zu.want_address) {
			zu.want_address = false;
			zu_address();
		}
		if (++ticks % 60000 == 0) {
			printf("usbnet: %llu events, %llu frames in, %llu out, %llu bad NTBs\n", zu.events, zu.rx_frames,
			    zu.tx_frames, zu.rx_bad);
		}
		quiet = count != 0 || zu.rx_frames + zu.tx_frames != frames_before || zu.tx_busy ? 0 : quiet + 1;
		delay_for_interval(quiet > 200 ? 10 : 1, NSEC_PER_MSEC);
	}
}

/* Where the buffers go: see the top of this file. */
static uint64_t
zu_dma_choice(void)
{
	uint64_t pa = 0, abl, ufs_lo = 0, ufs_hi = 0, candidates[3];
	vm_offset_t ufs = ml_io_map(ZU_UFS_PA, 0x1000);

	if (PE_parse_boot_argn("usbnet_dma", &pa, sizeof(pa)) && pa != 0) {
		return pa;
	}
	if (ufs != 0) {
		ufs_lo = ((uint64_t)*(volatile uint32_t *)(ufs + 0x54) << 32 | *(volatile uint32_t *)(ufs + 0x50)) & ~0xfffULL;
		ufs_hi = ufs_lo + 0x120000;     /* U-Boot's storage area: list, descriptors, 1 MiB bounce */
	}
	abl = ((uint64_t)zu_rd(GEVNTADRHI) << 32 | zu_rd(GEVNTADRLO)) & ~0xffffULL;
	printf("usbnet: the bootloader's event buffer was at %#llx; the storage's DMA is at %#llx\n", abl, ufs_lo);
	candidates[0] = abl;
	candidates[1] = 0xfa000000ULL;
	candidates[2] = 0xf9800000ULL;
	for (unsigned i = 0; i < 3; i++) {
		uint64_t c = candidates[i];

		if (c >= ZU_ABL_LO && c + ZU_DMA_SIZE <= ZU_ABL_HI && (c + ZU_DMA_SIZE <= ufs_lo || c >= ufs_hi)) {
			return c;
		}
	}
	return 0;
}

/*
 * THE USB PHY, BACK ON. Google's bootloader turns the USB PHY off before it starts U-Boot (the Pixel 8a's port found it so:
 * its U-Boot's `eusb init`): restarting the controller alone, the PC saw no device at all, not even an unknown one. The
 * same blocks are at the same places on zumapro (its tree's phy@11100000: link control 0x11100000, eUSB2 PHY 0x11110000,
 * pmu_offset 0x3eb0, a 19.2 MHz reference), so they are brought up as Google's driver does at a plug:
 *   1. the PHY's supplies (S2MPG14 LDO8M 0x44 bits 1:0, LDO9M 0x33 bits 7:6, LDO19M 0x3d bits 7:6, as on the Pixel 8a),
 *      through ACPM, only where they are off; boot-arg usbnet_ldo=0 leaves them alone
 *   2. the PMU's USB PHY control (+0x3eb0) bit 0: the PHY's isolation released (the PMU's secure-register SMC)
 *   3. the link: Q-channel off, filters, a link reset, VBUS and B-session forced valid, UTMI on
 *   4. the eUSB2 PHY: held in reset, repeater mode at 19.2 MHz (PLL feedback 368), out of IDDQ, on, out of reset
 * Register meanings: Linux's Exynos USB DRD PHY driver (eUSB2 part) and the Pixel 8a's port's notes.
 */
int akita_acpm_xfer(unsigned channel, uint32_t cmd[4]);

#define ZU_USBCON_PA            0x11100000UL
#define ZU_EUSB_PA              0x11110000UL
#define ZU_PMU_USB_PHY          0x15463eb0UL
#define ZU_LINKCTRL             0x04
#define ZU_LINK_CLKRST          0x0c
#define ZU_UTMI_CTRL            0x10
#define ZU_EUSB_RST_CTRL        0x00
#define ZU_EUSB_CMN_CTRL        0x04
#define ZU_EUSB_PLLCFG0         0x08
#define ZU_EUSB_PLLCFG1         0x0c
#define ZU_EUSB_TXTUNE          0x14
#define ZU_EUSB_TESTSE          0x20

static uint64_t
zu_phy_smc(uint64_t function, uint64_t a1, uint64_t a2, uint64_t a3)
{
	register uint64_t x0 __asm__("x0") = function, x1 __asm__("x1") = a1, x2 __asm__("x2") = a2, x3 __asm__("x3") = a3;

	__asm__ volatile ("smc #0" : "+r" (x0), "+r" (x1), "+r" (x2), "+r" (x3) : :
	    "x4", "x5", "x6", "x7", "x8", "x9", "x10", "x11", "x12", "x13", "x14", "x15", "x16", "x17", "memory");
	return x0;
}

static bool
zu_pmic(uint8_t func, uint8_t reg, uint8_t value, uint8_t mask, uint8_t *out)
{
	uint32_t cmd[4] = { 0u << 12 | 1u << 8 | reg, func | (uint32_t)value << 8 | (uint32_t)mask << 16, 0, 0 };

	if (akita_acpm_xfer(2, cmd) != 0 || (cmd[1] >> 24) != 0) {
		return false;
	}
	if (out) {
		*out = (uint8_t)(cmd[1] >> 8);
	}
	return true;
}

static void
zu_clrset(vm_offset_t base, uint32_t off, uint32_t clr, uint32_t set)
{
	volatile uint32_t *r = (volatile uint32_t *)(base + off);

	*r = (*r & ~clr) | set;
}

static void
zu_phy_up(void)
{
	static const struct { uint8_t reg, mask; const char *name; } ldo[] = {
		{ 0x44, 0x03, "LDO8M" }, { 0x33, 0xc0, "LDO9M" }, { 0x3d, 0xc0, "LDO19M" },
	};
	uint32_t want_ldo = 1;
	vm_offset_t con, eusb;

	PE_parse_boot_argn("usbnet_ldo", &want_ldo, sizeof(want_ldo));
	for (unsigned i = 0; want_ldo && i < sizeof(ldo) / sizeof(ldo[0]); i++) {
		uint8_t was = 0, now = 0;

		if (!zu_pmic(0, ldo[i].reg, 0, 0, &was)) {
			printf("usbnet: PHY supply %s: the PMIC did not answer\n", ldo[i].name);
			continue;
		}
		if ((was & ldo[i].mask) == 0) {
			(void)zu_pmic(2, ldo[i].reg, ldo[i].mask, ldo[i].mask, NULL);
			delay(1000);
		}
		(void)zu_pmic(0, ldo[i].reg, 0, 0, &now);
		printf("usbnet: PHY supply %s (%#x): %#x -> %#x\n", ldo[i].name, ldo[i].reg, was, now);
	}
	{
		uint64_t was = zu_phy_smc(0x82000504, ZU_PMU_USB_PHY, 0, 0), now;

		if (!(was & 1)) {
			zu_phy_smc(0x82000504, ZU_PMU_USB_PHY, 1, was | 1);
		}
		now = zu_phy_smc(0x82000504, ZU_PMU_USB_PHY, 0, 0);
		printf("usbnet: PMU USB PHY control %#llx -> %#llx\n", was, now);
	}
	con = ml_io_map(ZU_USBCON_PA, 0x1000);
	eusb = ml_io_map(ZU_EUSB_PA, 0x1000);
	if (con == 0 || eusb == 0) {
		printf("usbnet: the PHY could not be mapped\n");
		return;
	}
	printf("usbnet: PHY as found: LINKCTRL %#x UTMI %#x RST %#x CMN %#x\n", *(volatile uint32_t *)(con + ZU_LINKCTRL),
	    *(volatile uint32_t *)(con + ZU_UTMI_CTRL), *(volatile uint32_t *)(eusb + ZU_EUSB_RST_CTRL),
	    *(volatile uint32_t *)(eusb + ZU_EUSB_CMN_CTRL));
	zu_clrset(con, ZU_LINKCTRL, 1u << 8, 1u << 9 | 1u << 10 | 1u << 11 | 1u << 12);
	delay(500);
	zu_clrset(con, ZU_LINKCTRL, 0xf0, 1u << 8 | 0xf0);
	zu_clrset(con, ZU_LINK_CLKRST, 0, 1);
	delay(10);
	zu_clrset(con, ZU_LINK_CLKRST, 1, 0);
	zu_clrset(con, ZU_UTMI_CTRL, 0, 3);
	zu_clrset(eusb, ZU_EUSB_RST_CTRL, 0, 1u << 0 | 1u << 1 | 1u << 4 | 1u << 5);
	zu_clrset(eusb, ZU_EUSB_CMN_CTRL, 7u << 4, 1u << 10);
	zu_clrset(eusb, ZU_EUSB_PLLCFG0, 0xfffu << 8, 368u << 8);
	zu_clrset(eusb, ZU_EUSB_PLLCFG1, 0xfu << 8, 0);
	zu_clrset(eusb, ZU_EUSB_TXTUNE, 3u << 1, 0);
	zu_clrset(eusb, ZU_EUSB_TESTSE, 1u << 6, 0);
	zu_clrset(eusb, ZU_EUSB_CMN_CTRL, 1u << 0, 0);
	delay(10);
	zu_clrset(eusb, ZU_EUSB_RST_CTRL, 1u << 0, 0);
	delay(10);
	zu_clrset(eusb, ZU_EUSB_CMN_CTRL, 0, 1u << 0);
	delay(3600);
	zu_clrset(eusb, ZU_EUSB_RST_CTRL, 1u << 4 | 1u << 5, 0);
	printf("usbnet: PHY up: LINKCTRL %#x UTMI %#x RST %#x CMN %#x\n", *(volatile uint32_t *)(con + ZU_LINKCTRL),
	    *(volatile uint32_t *)(con + ZU_UTMI_CTRL), *(volatile uint32_t *)(eusb + ZU_EUSB_RST_CTRL),
	    *(volatile uint32_t *)(eusb + ZU_EUSB_CMN_CTRL));
}

/*
 * The S2MPG14's real-time clock (Google's rtc-s2mpg14.h / rtc-s2mpg14.c, caimito tree: facts only): its own slave, ACPM PMIC
 * IPC channel 2 type 2. CTRL 0x00 (bit 1 24-hour, bit 0 BCD), UPDATE 0x01 (bit 0 RUDR latches the time into SEC..YEAR, bit 1
 * WUDR takes what was written), SEC 0x06 MIN 0x07 HOUR 0x08 (bit 6 PM) WEEK 0x09 (one bit per weekday) DAY 0x0a MON 0x0b
 * (1-12) YEAR 0x0c (from 2000), binary, UTC as Android keeps it. It runs while the phone is off: the calendar is set from
 * it at boot (before userland), and written back to it at every shutdown, restart and when root asks (kern.hakios.rtc=1).
 * Boot-arg zrtc=0 leaves it alone.
 */
#define ZR_TYPE         2
#define ZR_CTRL         0x00
#define ZR_UPDATE       0x01
#define ZR_SEC          0x06

static bool
zr_reg(uint8_t func, uint8_t reg, uint8_t value, uint8_t mask, uint8_t *out)
{
	uint32_t cmd[4] = { 0u << 12 | ZR_TYPE << 8 | reg, func | (uint32_t)value << 8 | (uint32_t)mask << 16, 0, 0 };

	if (akita_acpm_xfer(2, cmd) != 0 || (cmd[1] >> 24) != 0) {
		return false;
	}
	if (out) {
		*out = (uint8_t)(cmd[1] >> 8);
	}
	return true;
}

/* clear the bit, 50 us, set it, 1 ms: what Google's driver does for RUDR and WUDR */
static bool
zr_pulse(uint8_t bit)
{
	if (!zr_reg(2, ZR_UPDATE, 0, bit, NULL)) {
		return false;
	}
	delay(50);
	if (!zr_reg(2, ZR_UPDATE, bit, bit, NULL)) {
		return false;
	}
	delay(1000);
	return true;
}

static int64_t
zr_days(int y, int m, int d)            /* days since 1970-01-01 of a proleptic Gregorian date */
{
	y -= m <= 2;
	int64_t era = (y >= 0 ? y : y - 399) / 400;
	int64_t yoe = y - era * 400;
	int64_t doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
	int64_t doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
	return era * 146097 + doe - 719468;
}

static bool
zr_read(int64_t *epoch, uint8_t t[7], uint8_t *ctrl)
{
	int hour, y, mo, d;

	if (!zr_reg(0, ZR_CTRL, 0, 0, ctrl) || !zr_pulse(1u << 0)) {
		return false;
	}
	for (int i = 0; i < 7; i++) {
		if (!zr_reg(0, ZR_SEC + i, 0, 0, &t[i])) {
			return false;
		}
	}
	hour = t[2] & 0x1f;
	if (!(*ctrl & 2)) {             /* 12-hour */
		hour = hour % 12 + ((t[2] & 0x40) ? 12 : 0);
	}
	y = 2000 + (t[6] & 0x7f);
	mo = t[5] & 0x0f;
	d = t[4] & 0x1f;
	if (mo < 1 || mo > 12 || d < 1 || d > 31 || hour > 23 || (t[1] & 0x7f) > 59 || (t[0] & 0x7f) > 59) {
		return false;
	}
	*epoch = zr_days(y, mo, d) * 86400 + hour * 3600 + (t[1] & 0x7f) * 60 + (t[0] & 0x7f);
	return true;
}

static bool
zr_write(int64_t epoch)
{
	int64_t days = epoch / 86400, rem = epoch % 86400;
	/* civil from days (Howard Hinnant's algorithm) */
	int64_t z = days + 719468, era = (z >= 0 ? z : z - 146096) / 146097, doe = z - era * 146097;
	int64_t yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365, doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
	int64_t mp = (5 * doy + 2) / 153, d = doy - (153 * mp + 2) / 5 + 1, m = mp < 10 ? mp + 3 : mp - 9, y = yoe + era * 400 + (m <= 2);
	int wday = (int)((days + 4) % 7);       /* 1970-01-01 was a Thursday */
	uint8_t t[7] = { (uint8_t)(rem % 60), (uint8_t)(rem / 60 % 60), (uint8_t)(rem / 3600), (uint8_t)(1u << wday), (uint8_t)d,
		         (uint8_t)m, (uint8_t)(y - 2000) };

	if (y < 2000 || y > 2099) {
		return false;
	}
	/* 24-hour binary, as Google's driver sets it */
	if (!zr_reg(2, ZR_CTRL, 0x02, 0x03, NULL)) {
		return false;
	}
	for (int i = 0; i < 7; i++) {
		if (!zr_reg(2, ZR_SEC + i, t[i], 0xff, NULL)) {
			return false;
		}
	}
	return zr_pulse(1u << 1);
}

static bool zr_enabled;

static void
zr_save(const char *why)
{
	clock_sec_t sec;
	clock_usec_t usec;

	if (!zr_enabled) {
		return;
	}
	clock_get_calendar_microtime(&sec, &usec);
	printf("rtc: %s: the PMIC's clock set to %lu: %s\n", why, (unsigned long)sec, zr_write((int64_t)sec) ? "done" : "FAILED");
}

static void
zr_boot(void)
{
	uint32_t on = 1;
	int64_t epoch = 0;
	uint8_t t[7] = {}, ctrl = 0;
	clock_sec_t sec;
	clock_usec_t usec;

	PE_parse_boot_argn("zrtc", &on, sizeof(on));
	if (!on) {
		return;
	}
	zr_enabled = true;
	clock_get_calendar_microtime(&sec, &usec);
	if (!zr_read(&epoch, t, &ctrl)) {
		printf("rtc: the PMIC's clock did not answer or holds no date (ctrl %#x, %02x %02x %02x %02x %02x %02x %02x): calendar left at %lu\n",
		    ctrl, t[0], t[1], t[2], t[3], t[4], t[5], t[6], (unsigned long)sec);
		return;
	}
	if (epoch < 1735689600) {       /* before 2025: a clock that lost its power */
		printf("rtc: the PMIC's clock reads %lld, before 2025: calendar left at %lu\n", (long long)epoch, (unsigned long)sec);
		return;
	}
	clock_set_calendar_microtime((clock_sec_t)epoch, 0);
	printf("rtc: calendar set from the PMIC's clock: %lld (was %lu)\n", (long long)epoch, (unsigned long)sec);
}

static bool zd_bl_send(uint32_t raw);
extern void hakios_backlight_set_hook(bool (*send)(uint32_t raw), uint32_t raw_min, uint32_t raw_max, uint32_t raw_restore);

static void zu_gov_boot(void *arg, wait_result_t wr);

/*
 * The device controller started (at boot, and again when the cable comes back): stopped, soft-reset, device mode, the
 * event buffer from its start, ep0 waiting for a SETUP, run.
 */
static bool
zu_core_start(void)
{
	unsigned i;

	zu.evt_pos = 0;
	/* the device controller restarted; the PHY and the rest as ABL left them */
	zu_wr(DCTL, zu_rd(DCTL) & ~DCTL_RUN_STOP);
	for (i = 0; i < 100 && !(zu_rd(DSTS) & DSTS_DEVCTRLHLT); i++) {
		delay(1000);
	}
	zu_wr(DCTL, DCTL_CSFTRST);
	for (i = 0; i < 500 && (zu_rd(DCTL) & DCTL_CSFTRST); i++) {
		delay(1000);
	}
	if (zu_rd(DCTL) & DCTL_CSFTRST) {
		printf("usbnet: the controller's soft reset did not finish: no USB network\n");
		return false;
	}
	zu_wr(GCTL, (zu_rd(GCTL) & ~(3u << 12)) | (2u << 12));     /* device mode */
	zu_wr(GEVNTADRLO, (uint32_t)(zu.dma_pa + ZU_EVT));
	zu_wr(GEVNTADRHI, (uint32_t)((zu.dma_pa + ZU_EVT) >> 32));
	zu_wr(GEVNTSIZ, (1u << 31) | ZU_EVT_SIZE);                  /* its interrupt masked: polled */
	zu_wr(GEVNTCOUNT, zu_rd(GEVNTCOUNT) & 0xffff);
	zu_wr(DCFG, zu_rd(DCFG) & ~(7u | (0x7fu << 3)));           /* high speed, address 0 */
	zu_wr(DEVTEN, 0x7);                                         /* disconnect, reset, connect done */
	if (zu_epcmd(0, DEPCMD_DEPSTARTCFG, 0, 0, 0) ||
	    zu_epcmd(0, DEPCMD_SETEPCONFIG, 512u << 3, (1u << 8) | (1u << 10), 0) ||
	    zu_epcmd(0, DEPCMD_SETTRANSFRESOURCE, 1, 0, 0) ||
	    zu_epcmd(1, DEPCMD_SETEPCONFIG, 512u << 3, (1u << 8) | (1u << 10) | (1u << 25), 0) ||
	    zu_epcmd(1, DEPCMD_SETTRANSFRESOURCE, 1, 0, 0)) {
		printf("usbnet: endpoint 0 could not be set up: no USB network\n");
		return false;
	}
	zu_wr(DALEPENA, 0x3);
	zu_start_setup();
	zu_wr(DCTL, zu_rd(DCTL) | DCTL_RUN_STOP);
	for (i = 0; i < 500 && (zu_rd(DSTS) & DSTS_DEVCTRLHLT); i++) {
		delay(1000);
	}
	printf("usbnet: running (DSTS %#x), buffers at %#llx: waiting for the PC\n", zu_rd(DSTS), zu.dma_pa);
	return true;
}

void
hakios_zuma_usb_net_init(void)
{
	static LCK_GRP_DECLARE(zu_lck_grp, "hakios-usbnet");
	uint32_t enabled = 0, id;
	thread_t thread;
	int i;

	zl_init();      /* the last boot's log put aside, this one's kept (zuma_log.c) */
	{
		/* the governor and its heat guard, whatever happens to the USB network below */
		thread_t gov_boot;

		if (kernel_thread_start(zu_gov_boot, NULL, &gov_boot) == KERN_SUCCESS) {
			thread_deallocate(gov_boot);
		}
	}
	hakios_zuma_battery_init();     /* (boot-arg zbatt=1; started here, as this file is caiman's) */
	zr_boot();
	{
		/*
		 * The panel's whole normal range, DBV 176..3271 (2..1250 nits; HBM above is never asked for). Boot-arg zd_dbv_max=N
		 * lowers the top (a test).
		 */
		uint32_t dbv_max = 3271;

		(void)PE_parse_boot_argn("zd_dbv_max", &dbv_max, sizeof(dbv_max));
		if (dbv_max < 1209 || dbv_max > 3271) {
			dbv_max = 3271;
		}
		hakios_backlight_set_hook(zd_bl_send, 176, dbv_max, 1209);       /* (ZD_DBV_MIN, ZD_DBV_BOOT, below) */
	}  /* (used only with bl_backend=hook) */
	hakios_halt_restart_hook = zu_halt_restart;    /* (caiman's, as this file is) */
	hakios_reboot_begin_hook = zu_reboot_begin;
	if (!PE_parse_boot_argn("usbnet", &enabled, sizeof(enabled)) || enabled == 0) {
		return;
	}
	zu_phy_up();
	zu.dwc = ml_io_map(ZU_DWC3_PA, ZU_DWC3_SIZE);
	if (zu.dwc == 0) {
		printf("usbnet: the controller could not be mapped\n");
		return;
	}
	id = zu_rd(GSNPSID);
	printf("usbnet: DWC3 %#x: GCTL %#x DCFG %#x DCTL %#x DSTS %#x\n", id, zu_rd(GCTL), zu_rd(DCFG), zu_rd(DCTL), zu_rd(DSTS));
	if ((id & 0xffff0000) != 0x55330000 && (id & 0xffff0000) != 0x33310000 && (id & 0xffff0000) != 0x33320000) {
		printf("usbnet: that is not a DWC3 this driver knows: no USB network\n");
		return;
	}
	zu.dma_pa = zu_dma_choice();
	if (zu.dma_pa == 0) {
		printf("usbnet: no room for the buffers in the bootloader's window: no USB network\n");
		return;
	}
	zu.dma = (uint8_t *)ml_io_map_unmappable((vm_offset_t)zu.dma_pa, ZU_DMA_SIZE, VM_WIMG_DEFAULT);
	if (zu.dma == NULL) {
		printf("usbnet: the buffers could not be mapped\n");
		return;
	}
	bzero(zu.dma, ZU_DMA_SIZE);
	zu_sync(0, ZU_DMA_SIZE);
	zu.lock = lck_mtx_alloc_init(&zu_lck_grp, LCK_ATTR_NULL);
	zu.notify_next = -1;
	(void)PE_parse_boot_argn("usbnet_unit", &zu_unit, sizeof(zu_unit));
	if (zu_unit >= HAKIOS_NET_UNITS) {
		zu_unit = 0;
	}
	zu_link.unit = zu_unit;
	if (!hakios_net_attach(&zu_link)) {
		printf("usbnet: en%u is taken already: no USB network\n", zu_unit);
		return;
	}

	if (!zu_core_start()) {
		return;
	}
	if (kernel_thread_start(zu_thread, NULL, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	}
}

/*
 * kern.hakios.reboot: a restart asked for from a shell (over this cable: ssh root@169.254.7.2), with no button.
 *   sysctl -w kern.hakios.reboot=1     into the bootloader (fastboot), as `adb reboot bootloader`
 *   sysctl -w kern.hakios.reboot=2     a normal start again
 *   sysctl -w kern.hakios.reboot=3     power off (PSCI SYSTEM_OFF, as Android's on zuma; a normal start if that returns)
 * The data volume is synced first; then the reboot command Google's bootloader reads at its start (PMU + 0x810, as
 * Android's pixel-reboot driver on zuma and zumapro: 0xfc the bootloader, 0 a normal start), written through the PMU's
 * secure-register SMC (the PMU is at 0x15460000 on zumapro as on zuma: its power domains, pd-*@1546xxxx), then a warm
 * PSCI SYSTEM_RESET2, which keeps it (a cold reset did not, on the Pixel 8a), SYSTEM_RESET if that comes back.
 */
#include <sys/sysctl.h>
extern int sync_internal(void);

#define ZU_PMU_REBOOT_CMD       0x15460810UL
#define ZU_PMU_PS_HOLD          0x15463e9cUL     /* PAD_CTRL_PWR_HOLD: bit 8 holds the power on */
#define ZU_REBOOT_BOOTLOADER    0xfc
#define ZU_SMC_PMU_SEC_REG      0x82000504
#define ZU_PSCI_SYSTEM_RESET    0x84000009
#define ZU_PSCI_SYSTEM_RESET2   0xc4000012
#define ZU_PSCI_SYSTEM_OFF      0x84000008

static uint64_t
zu_smc(uint64_t function, uint64_t a1, uint64_t a2, uint64_t a3)
{
	register uint64_t x0 __asm__("x0") = function, x1 __asm__("x1") = a1, x2 __asm__("x2") = a2, x3 __asm__("x3") = a3;

	__asm__ volatile ("smc #0" : "+r" (x0), "+r" (x1), "+r" (x2), "+r" (x3) : :
	    "x4", "x5", "x6", "x7", "x8", "x9", "x10", "x11", "x12", "x13", "x14", "x15", "x16", "x17", "memory");
	return x0;
}

extern void hakios_var_save_on_return(void);   /* drivers/board/ufs.c */

/* 1: the bootloader, 2: a normal start, 3: power off (a normal start if the firmware will not). Returns only if all refused. */

static void
zu_power(int value)
{
	zl_clean();
	if (value == 3) {
		/*
		 * PS_HOLD low (PMU + 0x3e9c bit 8, the vendor DT's ps_hold_control_offset; upstream gs101's poweroff is the same
		 * register): the power chip lets go. PSCI SYSTEM_OFF did not power off here: the phone came up in fastboot
		 * ("enter-reason: BL1 requested"), unplugged too. On a charger the power chip may start it again.
		 */
		uint64_t hold = zu_smc(ZU_SMC_PMU_SEC_REG, ZU_PMU_PS_HOLD, 0, 0);

		/*
		 * (12-14) The reboot command cleared first: one left at 0xfc (from `hkreboot fastboot`) stays in the PMU, and the
		 * next power-on -- the power key, or a charger -- went to fastboot instead of iOS.
		 */
		zu_smc(ZU_SMC_PMU_SEC_REG, ZU_PMU_REBOOT_CMD, 1, 0);
		printf("reboot: power off: reboot command %#llx, PS_HOLD %#llx -> low\n",
		    zu_smc(ZU_SMC_PMU_SEC_REG, ZU_PMU_REBOOT_CMD, 0, 0), hold);
		delay(200000);
		zu_smc(ZU_SMC_PMU_SEC_REG, ZU_PMU_PS_HOLD, 1, hold & ~0x100ULL);
		delay(3000000);
		printf("reboot: still on after PS_HOLD (now %#llx): a normal start instead\n", zu_smc(ZU_SMC_PMU_SEC_REG, ZU_PMU_PS_HOLD, 0, 0));
		value = 2;
	}
	zu_smc(ZU_SMC_PMU_SEC_REG, ZU_PMU_REBOOT_CMD, 1, value == 1 ? ZU_REBOOT_BOOTLOADER : 0);
	printf("reboot: reboot command now %#llx; warm reset\n", zu_smc(ZU_SMC_PMU_SEC_REG, ZU_PMU_REBOOT_CMD, 0, 0));
	delay(200000);
	zu_smc(ZU_PSCI_SYSTEM_RESET2, 0, 0, 0);
	zu_smc(ZU_PSCI_SYSTEM_RESET, 0, 0, 0);
}

/*
 * (2026-12-11) iOS's Power Off and Restart (launchd -> reboot(2) -> halt_all_cpus(), osfmk/arm64/machine_routines.c): the
 * kernel has synced the volumes by then, so straight to the firmware, as kern.hakios.reboot=3 / 2 do.
 */
extern void (*hakios_halt_restart_hook)(boolean_t reboot);

/*
 * The shutdown's deadline: from reboot_kernel()'s start (bsd/kern/kern_shutdown.c), 20 s for the processes to end and the
 * volumes to be synced and unmounted; after that the restart or power off is done anyway (the data volume is journaled).
 * Twice a restart from iOS froze the phone on the way, before halt_all_cpus().
 */
#include <kern/thread_call.h>
#include <sys/reboot.h>
extern void (*hakios_reboot_begin_hook)(int howto);
static thread_call_t zu_shutdown_call;

static void
zu_shutdown_late(thread_call_param_t p0, __unused thread_call_param_t p1)
{
	int howto = (int)(uintptr_t)p0;

	printf("reboot: the shutdown did not end in 20 s: %s now\n", (howto & RB_HALT) ? "power off" : "restart");
	zu_power((howto & RB_HALT) ? 3 : 2);
}

static void
zu_reboot_begin(int howto)
{
	uint64_t deadline;

	printf("reboot: shutdown started (howto %#x): firmware %s in 20 s at the latest\n", howto,
	    (howto & RB_HALT) ? "power off" : "restart");
	zr_save("shutdown");
	zu_shutdown_call = thread_call_allocate_with_options(zu_shutdown_late, (thread_call_param_t)(uintptr_t)howto,
	    THREAD_CALL_PRIORITY_KERNEL_HIGH, THREAD_CALL_OPTIONS_ONCE);
	if (zu_shutdown_call != NULL) {
		clock_interval_to_deadline(20, NSEC_PER_SEC, &deadline);
		thread_call_enter_delayed(zu_shutdown_call, deadline);
	}
}

static void
zu_halt_restart(boolean_t reboot)
{
	printf("reboot: iOS asked for %s\n", reboot ? "a restart" : "power off");
	zu_power(reboot ? 2 : 3);
}

static int
zu_reboot_sysctl SYSCTL_HANDLER_ARGS
{
#pragma unused(arg1, arg2)
	int value = 0, error = sysctl_handle_int(oidp, &value, 0, req);

	if (error || req->newptr == USER_ADDR_NULL) {
		return error;
	}
	if (value != 1 && value != 2 && value != 3) {
		return EINVAL;
	}
	if (proc_suser(req->p) != 0) {
		return EPERM;
	}
	printf("reboot: asked for %s: the data volume synced first\n", value == 1 ? "the bootloader" : value == 3 ? "power off" : "a normal start");
	/* /private/var is a memory filesystem: packed into the flash by the watcher (init/var_store.c) before anything else,
	 * or what changed since its last save is gone (bounded by var_save_ms; a save takes about a minute here) */
	zr_save("hkreboot");
	hakios_var_save_on_return();
	sync_internal();
	zu_power(value);
	return EIO;
}

SYSCTL_DECL(_kern_hakios);
SYSCTL_PROC(_kern_hakios, OID_AUTO, reboot, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_ANYBODY | CTLFLAG_LOCKED, NULL, 0,
    zu_reboot_sysctl, "I", "write 1: restart into the bootloader (fastboot); 2: a normal restart; 3: power off");

/* kern.hakios.fbshot: the panel, every 3rd pixel (MiniIOMobileFramebuffer.cpp hakios_fb_shot); read by hkshot */
extern uint32_t hakios_fb_shot(uint8_t *out, uint32_t room, uint32_t step);

static int
zu_fbshot_sysctl SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	uint32_t room = 8 + 1440 * 3200 / 9 * 4 + 4096, n;
	uint8_t *buf;
	int error;

	if (req->oldptr == USER_ADDR_NULL) {
		return SYSCTL_OUT(req, NULL, room);
	}
	buf = (uint8_t *)kalloc_data(room, Z_WAITOK);
	if (buf == NULL) {
		return ENOMEM;
	}
	n = hakios_fb_shot(buf, room, 3);
	error = n != 0 ? SYSCTL_OUT(req, buf, n) : ENXIO;
	kfree_data(buf, room);
	return error;
}

static int
zr_sysctl SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	char out[160];
	int64_t epoch = 0;
	uint8_t t[7] = {}, ctrl = 0;
	clock_sec_t sec;
	clock_usec_t usec;
	bool ok = zr_read(&epoch, t, &ctrl);

	clock_get_calendar_microtime(&sec, &usec);
	snprintf(out, sizeof(out), "rtc %s %lld, calendar %lu (ctrl %#x, regs %02x %02x %02x %02x %02x %02x %02x)", ok ? "reads" : "FAILED",
	    (long long)epoch, (unsigned long)sec, ctrl, t[0], t[1], t[2], t[3], t[4], t[5], t[6]);
	if (req->newptr != USER_ADDR_NULL) {
		char in[8] = {};
		size_t n = req->newlen < sizeof(in) - 1 ? req->newlen : sizeof(in) - 1;
		int error = SYSCTL_IN(req, in, n);

		if (error) {
			return error;
		}
		if (proc_suser(current_proc()) != 0) {
			return EPERM;
		}
		if (in[0] != '1' && in[0] != 1) {
			return EINVAL;
		}
		zr_save("asked");
		return 0;
	}
	return SYSCTL_OUT(req, out, strlen(out) + 1);
}

SYSCTL_PROC(_kern_hakios, OID_AUTO, rtc, CTLTYPE_STRING | CTLFLAG_RW | CTLFLAG_ANYBODY | CTLFLAG_LOCKED, NULL, 0,
    zr_sysctl, "A", "the PMIC's real-time clock; root writes 1 to set it from the calendar");

SYSCTL_PROC(_kern_hakios, OID_AUTO, fbshot, CTLTYPE_OPAQUE | CTLFLAG_RD | CTLFLAG_ANYBODY | CTLFLAG_LOCKED, NULL, 0,
    zu_fbshot_sysctl, "S", "the panel as shown: width, height (u32), then BGRA rows of every 3rd pixel");

/*
 * The clocks ACPM keeps (its DVFS protocol, the channel of the device tree's cal_if node: 0 on zuma): what each domain runs at, and
 * a request for one. Four words: the domain's index, a rate in kHz (FREQ_REQ) or 0 (FREQ_GET), the command (0 FREQ_REQ, 1 FREQ_GET),
 * 0; a GET's answer is word 3, or word 1 when that is 0. Domains: 0 MIF (memory), 1 INT, 2 CPUCL0 (A520), 3 CPUCL1 (A720), 4 CPUCL2 (X4),
 * 5 DSU. Nothing here runs by itself: kern.hakios.cpufreq reads, kern.hakios.cpufreq_req (index << 28 | kHz) asks, both by hand.
 */
#define ZU_DVFS_CHANNEL 0

static LCK_GRP_DECLARE(zu_dvfs_grp, "hakios-dvfs");
static LCK_MTX_DECLARE(zu_dvfs_lock, &zu_dvfs_grp);

static int
zu_dvfs_xfer(uint32_t cmd[4])
{
	const uint32_t domain = cmd[0]; /* the answer overwrites the words */
	const bool ask = cmd[2] == 0;
	int r;

	lck_mtx_lock(&zu_dvfs_lock);
	if (ask) {
		hakios_crumb('clk>', cmd[0], cmd[1]);
	}
	r = akita_acpm_xfer(ZU_DVFS_CHANNEL, cmd);
	if (ask) {
		hakios_crumb('clk<', domain, (uint32_t)r);
	}
	lck_mtx_unlock(&zu_dvfs_lock);
	return r;
}

static uint32_t
zu_dvfs_get(unsigned idx)
{
	uint32_t cmd[4] = { idx, 0, 1, 0 };

	if (zu_dvfs_xfer(cmd) != 0) {
		return 0;
	}
	return cmd[3] ? cmd[3] : cmd[1];
}

static int
zu_cpufreq_sysctl SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	static const char *const names[] = { "mif", "int", "cl0", "cl1", "cl2", "dsu" };
	char out[384];
	int n = 0;

	for (unsigned i = 0; i < 6; i++) {
		n += snprintf(out + n, sizeof(out) - (size_t)n, "%s%s %u", i ? " " : "", names[i], zu_dvfs_get(i));
	}
	/* (the other domains by number: on zuma the GPU's is expected among them, after the DSU) */
	for (unsigned i = 6; i < 15; i++) {
		n += snprintf(out + n, sizeof(out) - (size_t)n, " d%u %u", i, zu_dvfs_get(i));
	}
	return SYSCTL_OUT(req, out, (size_t)n + 1);
}

SYSCTL_PROC(_kern_hakios, OID_AUTO, cpufreq, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_ANYBODY | CTLFLAG_LOCKED, NULL, 0,
    zu_cpufreq_sysctl, "A", "ACPM's clock of each DVFS domain in kHz: mif int cl0 cl1 cl2 dsu, then d6..d14");

static int
zu_cpufreq_req_sysctl SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	int value = 0, error = sysctl_handle_int(oidp, &value, 0, req);
	uint32_t cmd[4];
	unsigned idx;
	int r;

	if (error != 0 || req->newptr == USER_ADDR_NULL) {
		return error;
	}
	if (proc_suser(current_proc()) != 0) {
		return EPERM;
	}
	idx = ((uint32_t)value >> 28) & 0xf;
	if (idx > 14 || ((uint32_t)value & 0x0fffffff) == 0) {
		return EINVAL;
	}
	cmd[0] = idx; cmd[1] = (uint32_t)value & 0x0fffffff; cmd[2] = 0; cmd[3] = 0;
	r = zu_dvfs_xfer(cmd);
	printf("cpufreq: domain %u asked for %u kHz: %s (now %u kHz)\n", idx, (uint32_t)value & 0x0fffffff,
	    r == 0 ? "answered" : r == ETIMEDOUT ? "no answer (as Linux expects for the CPU domains)" : "refused", zu_dvfs_get(idx));
	return 0;
}

SYSCTL_PROC(_kern_hakios, OID_AUTO, cpufreq_req, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_ANYBODY | CTLFLAG_LOCKED, NULL, 0,
    zu_cpufreq_req_sysctl, "I", "root: ask ACPM for a clock, (domain << 28) | kHz");

/*
 * The CPU governor (kern.hakios.cpugov, on from rc.jobs through `hkreboot clocks`): every 100 ms, how busy each of our cores was
 * (ml_cpu_idle_time), and per cluster the busiest core decides: 70 % or more, the cluster goes straight to the top of its ladder (the UI
 * wants it now); 40 % or more, one step up; under 20 % for a second, one step down. The ladders are rows ACPM takes (it picks the voltage); their tops are the
 * moderate clocks of before, held under zu_gov_cap (the temperature's limit, below) until something watches the heat.
 * Cores: 1-3 are A520 (cluster CPUCL0, core 0 is the loader's), 4-6 A720 (CPUCL1), 7 the X4 (CPUCL2).
 */
extern bool ml_cpu_idle_time(int cpu_id, uint64_t *idle);

#define ZU_GOV_LEVELS 5
/*
 * Row 4 is the touch boost's alone (below): the A720s' and the X4's top clocks, which ACPM takes (2026-12-12). With them a frame of
 * CoreAnimation's glass took 9 ms of the render server's encoding instead of 22 (an app opening, 338 such frames drawn instead of 243),
 * and a minute of them held took the X4 to 72 C; the governor's own rows stop at row 3 (zu_gov_cap).
 */
static const uint32_t zu_gov_ladder[3][ZU_GOV_LEVELS] = {
	{ 820000, 1100000, 1450000, 1849000, 1849000 },          /* CPUCL0, A520 */
	{ 600000, 1065000, 1500000, 1800000, 2600000 },          /* CPUCL1, A720 */
	{ 700000, 1164000, 1600000, 2000000, 3105000 },          /* CPUCL2, X4 */
};
/* The row a touch boost takes: the top row at thermal stage 0, the governor's cap from stage 1 (zu_thermal_step). */
static unsigned zu_gov_boost_row = 3;
static int zu_gov_on;
static bool zu_gov_started;
static unsigned zu_gov_level[3] = { ZU_GOV_LEVELS, ZU_GOV_LEVELS, ZU_GOV_LEVELS }, zu_gov_cap[3] = { 3, 3, 3 };   /* (unknown at first: the first request always goes) */
static unsigned zu_gov_busy[3], zu_gov_quiet[3];
static uint64_t zu_gov_changes;

/*
 * Touch boost: a finger on the panel (zuma_touch.c, every report) puts CPUCL1, CPUCL2 and the memory clock at their tops at
 * once and holds them there for touch_boost_ms after the last report (boot-arg, default 1000; 0 off). 300 ms gave paging swipes nothing (2026-12-12), but a
 * swipe up to the home screen animates for about half a second after the finger lifts, and with the clocks held up its frames
 * took 65 ms instead of 98 (2026-12-12, mali-timeline). Without it the first
 * frames of a swipe were drawn at the clocks of an idle phone, the governor seeing the load only a tick later: the
 * slowest frames came at a swipe's start (2026-12-12).
 */
/* (from kern/sched_prim.h, not reachable from bsd/) */
extern wait_result_t assert_wait_timeout(event_t event, wait_interrupt_t interruptible, uint32_t interval, uint32_t scale_factor);
extern wait_result_t thread_block(thread_continue_t continuation);
extern kern_return_t thread_wakeup_prim(event_t event, boolean_t one_thread, wait_result_t result);
static volatile uint64_t zu_boost_until;
static int zu_boost_event;
static uint32_t zu_boost_ms = 1000;
static bool zu_boost_read;
void hakios_zuma_touch_boost(void);

void
hakios_zuma_touch_boost(void)
{
	uint64_t now = mach_absolute_time(), hold;
	bool waking;

	if (!zu_boost_read) {
		(void)PE_parse_boot_argn("touch_boost_ms", &zu_boost_ms, sizeof(zu_boost_ms));
		zu_boost_read = true;
	}
	if (zu_boost_ms == 0 || !zu_gov_on) {
		return;
	}
	nanoseconds_to_absolutetime((uint64_t)zu_boost_ms * NSEC_PER_MSEC, &hold);
	waking = now >= zu_boost_until;
	if (waking) {
		hakios_crumb('tuch', 0, 0);
	}
	zu_boost_until = now + hold;
	if (waking) {
		(void)thread_wakeup_prim((event_t)&zu_boost_event, FALSE, THREAD_AWAKENED);
	}
}

static void
zu_gov_set(unsigned cl, unsigned level)
{
	uint32_t cmd[4] = { cl + 2, zu_gov_ladder[cl][level], 0, 0 };

	if (level != zu_gov_level[cl]) {
		zu_gov_level[cl] = level;
		zu_gov_changes++;
		(void)zu_dvfs_xfer(cmd);
	}
}

/*
 * The memory clock (domain 0), for the governor and the touch boost; 0: leave it.
 * kern.hakios.boost_order: 1, a touch boost out of idle raises the memory clock first and then the clusters a row at a
 * time; 0, the clusters straight to the boost's row with the memory still at its idle clock, as it was until 2026-12-15:
 * the phone froze within 130 ms of a finger coming down on an idle screen. kern.hakios.boost_test=1 boosts as a finger does.
 */
static uint32_t zu_mif_now;
static int zu_boost_order = 1;

static void
zu_mif_set(uint32_t khz)
{
	uint32_t cmd[4] = { 0, khz, 0, 0 };

	if (khz != 0 && khz != zu_mif_now && zu_dvfs_xfer(cmd) == 0) {
		zu_mif_now = khz;
	}
}

static int
zu_boost_test_sysctl SYSCTL_HANDLER_ARGS
{
#pragma unused(arg1, arg2)
	int value = 0, error = sysctl_handle_int(oidp, &value, 0, req);

	if (error == 0 && req->newptr != USER_ADDR_NULL) {
		hakios_zuma_touch_boost();
	}
	return error;
}

SYSCTL_INT(_kern_hakios, OID_AUTO, boost_order, CTLFLAG_RW | CTLFLAG_LOCKED, &zu_boost_order, 0,
    "1: a touch boost raises the memory clock first, then the CPUs a step at a time");
SYSCTL_PROC(_kern_hakios, OID_AUTO, boost_test, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, NULL, 0, zu_boost_test_sysctl, "I",
    "write: boost the clocks as a touch does");

/*
 * The temperatures ACPM's TMU service keeps (the device tree's acpm_tmu node: channel 9). A request is four words: word 0 ACPM's own
 * (its sequence), word 1 the type (2 READ_TEMP) in byte 0 and the zone in byte 2; the reply's word 1 has the result in byte 1 and the
 * temperature, whole degrees C, in byte 3. Zones: 0 BIG (the X4), 1 MID (the A720s), 2 LITTLE, 3 G3D (the GPU).
 * The caps follow the hottest CPU zone: 80 C or more one row down, 90 C or more two (Google's own trips for BIG start at 70 and
 * stop the phone at 115), back up under 72 C. A zone that answers 0 is not believed (the TMU not running): no cap from it.
 */
#define ZU_TMU_CHANNEL 9
static unsigned zu_temp[4];
static uint64_t zu_tmu_reads, zu_tmu_fails;

static unsigned
zu_tmu_read(unsigned zone)
{
	uint32_t cmd[4] = { 0, 2u | (zone << 16), 0, 0 };

	zu_tmu_reads++;
	if (akita_acpm_xfer(ZU_TMU_CHANNEL, cmd) != 0 || (int8_t)((cmd[1] >> 8) & 0xff) < 0) {
		zu_tmu_fails++;
		return 0;
	}
	return (cmd[1] >> 24) & 0xff;
}

extern int hakios_battery_temperature(void);
static uint32_t zu_gpu_khz_top = 900000, zu_gpu_khz_now, zu_gpu_khz_cap = 900000;

/*
 * The GPU's clock by its load (12-14). It sat at its top, 900 MHz, whenever the phone was cool, idle or not: the chips at
 * 51-55 C on a still home screen, the battery at 46-51 C and charging held back for the heat. Its busy time
 * (akita_mali_busy_abs: work submitted and not yet seen done, which can only overstate) is read every 100 ms: 60 % or
 * more, or a touch's boost, the top at once; 30 % or more, one row up; under 15 % for a second, one row down. The heat's
 * cap (zu_thermal_step) bounds it. Boot-arg gpu_gov=0: held at the top as before.
 */
uint64_t akita_mali_busy_abs(void);
uint64_t hakios_cpufreq_hint_at(void);
static const uint32_t zu_gpu_rows[4] = { 300000, 500000, 700000, 900000 };
static unsigned zu_gpu_row = 3, zu_gpu_quiet;

static int zu_gpu_gov_on = -1;          /* kern.hakios.gpu_gov: 1 by the load, 0 held at the top (boot-arg gpu_gov) */
static unsigned zu_gpu_pct;             /* the GPU's busy share over the last 100 ms (kern.hakios.gpu_busy) */
SYSCTL_INT(_kern_hakios, OID_AUTO, gpu_gov, CTLFLAG_RW | CTLFLAG_LOCKED, &zu_gpu_gov_on, 0,
    "the GPU's clock: 1 by its load, 0 at the top");
SYSCTL_UINT(_kern_hakios, OID_AUTO, gpu_busy, CTLFLAG_RD | CTLFLAG_LOCKED, &zu_gpu_pct, 0,
    "the GPU's busy share over the last 100 ms, percent");

static void
zu_gpu_gov(bool sample, bool boosted)
{
#define on zu_gpu_gov_on
	static uint64_t busy_then, at_then;
	uint32_t want;

	if (on < 0) {
		int v = 1;

		PE_parse_boot_argn("gpu_gov", &v, sizeof(v));
		on = v != 0;
	}
	if (zu_gpu_khz_top == 0) {
		return;
	}
	if (on && sample) {
		uint64_t busy = akita_mali_busy_abs(), at = mach_absolute_time();
		unsigned pct = at > at_then && at_then != 0 ? (unsigned)(100 * (busy - busy_then) / (at - at_then)) : 100;

		busy_then = busy;
		at_then = at;
		zu_gpu_pct = pct;
		/*
		 * (12-14: the busy time read 0 % through swipes -- the queues are fed from user space, past the kernel's count --
		 * and the GPU held at 300 MHz gave 29-57 frames a second where 900 gave 52-121.) The interface's movement decides:
		 * a frame shown or a touch in the last 300 ms, the top at once; none for a second, one row down.
		 */
		uint64_t hint = hakios_cpufreq_hint_at(), span;

		nanoseconds_to_absolutetime(300 * NSEC_PER_MSEC, &span);
		if (boosted || pct >= 60 || (hint != 0 && at - hint < span)) {
			zu_gpu_quiet = 0;
			zu_gpu_row = 3;
		} else if (++zu_gpu_quiet >= 10) {
			zu_gpu_quiet = 0;
			zu_gpu_row = zu_gpu_row > 0 ? zu_gpu_row - 1 : 0;
		}
	}
	want = on ? (zu_gpu_row == 3 ? zu_gpu_khz_top : zu_gpu_rows[zu_gpu_row]) : zu_gpu_khz_top;
	if (want > zu_gpu_khz_top) {
		want = zu_gpu_khz_top;
	}
	if (zu_gpu_khz_cap != 0 && want > zu_gpu_khz_cap) {
		want = zu_gpu_khz_cap;
	}
	if (want != zu_gpu_khz_now) {
		uint32_t cmd[4] = { 8, want, 0, 0 };

		if (zu_dvfs_xfer(cmd) == 0) {
			zu_gpu_khz_now = want;
		}
	}
#undef on
}
static unsigned zu_th_stage, zu_th_cool, zu_th_crit, zu_th_up;
static int zu_th_batt;

/*
 * Heat (2026-12-13): a stage from the hottest of the TMU's four zones (the GPU's included); the battery (the fuel gauge's)
 * only as an emergency brake. (The first version throttled on a battery of 39-43 C, which a phone in ordinary use and
 * charging sits at: stage 3 with the chips at 50 C, the UI lagging. Android's first CPU trips are about 75 C.)
 *   stage 0  zones < 75 C, battery < 47 C   CPU clusters up to row 3, the GPU at its top (d8_khz, 900 MHz)
 *   stage 1  zones >= 75 C or battery >= 47 C  every cluster's cap one row down, the GPU about 700 MHz
 *   stage 2  zones >= 82 C or battery >= 48 C  two rows down, the GPU about 500 MHz
 *   stage 3  zones >= 88 C or battery >= 49 C  the lowest row, the GPU about 300 MHz
 * Hotter after 2 readings in a row; cooler one stage after 5 s under 70 C and a battery under 46 C (a battery at 45 C held stage 3). At stage 0 the touch boost is the full row.
 * Cool without cost stays: the charge current drops from a 40 C battery (zc_policy).
 * And at 100 C or a battery of 52 C for 5 readings in a row the phone is switched off.
 */
static void
zu_thermal_step(void)
{
	unsigned hottest = 0, want, cap;
	int batt = hakios_battery_temperature();

	for (unsigned z = 0; z < 4; z++) {
		zu_temp[z] = zu_tmu_read(z);
		if (zu_temp[z] > hottest && zu_temp[z] < 150) {
			hottest = zu_temp[z];
		}
	}
	if (batt < -40 || batt > 120) {
		batt = -273;
	}
	zu_th_batt = batt;
	if (hottest == 0 && batt == -273) {
		return;
	}
	want = (hottest >= 88 || batt >= 49) ? 3 : (hottest >= 82 || batt >= 48) ? 2 : (hottest >= 75 || batt >= 47) ? 1 : 0;
	if (want <= zu_th_stage) {
		zu_th_up = 0;
	}
	if (want > zu_th_stage && ++zu_th_up < 2) {
		/* (one reading alone does not raise it: a boot's 1 s spike to 89 C held stage 3 for good, 12-13) */
	} else if (want > zu_th_stage) {
		zu_th_up = 0;
		zu_th_stage = want;
		zu_th_cool = 0;
		printf("thermal: %u C at the hottest zone, battery %d C: stage %u (hotter)\n", hottest, batt, zu_th_stage);
	} else if (zu_th_stage > 0 && hottest < (zu_th_stage == 3 ? 83u : zu_th_stage == 2 ? 77u : 70u) &&
	    batt < (zu_th_stage == 3 ? 48 : zu_th_stage == 2 ? 47 : 46)) {
		/*
		 * (12-14) a stage lets go a little under where it begins (2 C of the battery, 5-6 C of the chip), one stage at a
		 * time: all of them waiting for a battery under 46 C held stage 3 (600 MHz) at 46 C, the phone idle and slow.
		 */
		if (++zu_th_cool >= 5) {
			zu_th_cool = 0;
			zu_th_stage--;
			printf("thermal: %u C at the hottest zone, battery %d C: stage %u (cooler)\n", hottest, batt, zu_th_stage);
		}
	} else {
		zu_th_cool = 0;
	}
	cap = 3 - zu_th_stage;
	zu_gov_cap[0] = zu_gov_cap[1] = zu_gov_cap[2] = cap;
	zu_gov_boost_row = zu_th_stage > 0 ? cap : ZU_GOV_LEVELS - 1;
	{
		static const uint32_t gpu_khz[4] = { 0, 700000, 500000, 300000 };

		/* the most the GPU may run at for the heat; the GPU's governor (zu_gpu_gov) picks within it */
		zu_gpu_khz_cap = zu_th_stage == 0 ? zu_gpu_khz_top : gpu_khz[zu_th_stage];
		zu_gpu_gov(false, false);
	}
	if (hottest >= 100 || batt >= 52) {
		if (++zu_th_crit >= 5) {
			printf("thermal: %u C, battery %d C for 5 s: POWER OFF\n", hottest, batt);
			zu_power(3);
		}
	} else {
		zu_th_crit = 0;
	}
}

static void
zu_gov_thread(void *arg __unused, wait_result_t wr __unused)
{
	unsigned tick = 0;
	const ml_topology_info_t *topology = ml_get_topology_info();
	uint64_t idle_before[MAX_CPUS] = { 0 }, then = mach_absolute_time();

	for (;;) {
		unsigned busiest[3] = { 0, 0, 0 };
		uint64_t now;

		const bool boosted_before = mach_absolute_time() < zu_boost_until;
		bool boosted;

		/* (every 100 ms, or at once when a touch begins a boost) */
		assert_wait_timeout((event_t)&zu_boost_event, THREAD_UNINT, 100, NSEC_PER_MSEC);
		(void)thread_block(THREAD_CONTINUE_NULL);
		boosted = mach_absolute_time() < zu_boost_until;
		if (!boosted_before && boosted) {
			if (zu_boost_order != 0) {
				zu_mif_set(zu_th_stage >= 2 ? 0 : zu_th_stage == 1 ? 1352000 : 2028000);
				for (unsigned row = 1; row <= zu_gov_boost_row && row < ZU_GOV_LEVELS; row++) {
					for (unsigned cl = 1; cl < 3; cl++) {
						if (zu_gov_level[cl] < row || zu_gov_level[cl] >= ZU_GOV_LEVELS) {
							zu_gov_set(cl, row);
							delay(100);
						}
					}
				}
			}
			for (unsigned cl = 1; cl < 3; cl++) {
				zu_gov_quiet[cl] = 0;
				zu_gov_set(cl, zu_gov_boost_row);
			}
		}
		if (tick++ % 10 == 0) {
			zu_thermal_step();      /* (once a second, or a little more often while touched) */
		}
		zu_gpu_gov(true, boosted);
		now = mach_absolute_time();
		for (unsigned i = 0; i < topology->num_cpus && i < MAX_CPUS; i++) {
			const unsigned core = (topology->cpus[i].phys_id >> 8) & 0xff, cl = core <= 3 ? 0 : core <= 6 ? 1 : 2;
			uint64_t idle = 0, busy;

			if (!ml_cpu_idle_time((int)i, &idle)) {
				continue;
			}
			busy = (now - then) > (idle - idle_before[i]) ? (now - then) - (idle - idle_before[i]) : 0;
			idle_before[i] = idle;
			if (now > then && 100 * busy / (now - then) > busiest[cl]) {
				busiest[cl] = (unsigned)(100 * busy / (now - then));
			}
		}
		then = now;
		for (unsigned cl = 0; cl < 3; cl++) {
			zu_gov_busy[cl] = busiest[cl];
			if (!zu_gov_on || (boosted && cl >= 1)) {
				zu_gov_quiet[cl] = 0;
				zu_gov_set(cl, boosted && cl >= 1 ? zu_gov_boost_row : zu_gov_cap[cl]);
				continue;
			}
			/*
			 * 70 % or more: the top at once. 40 % or more: one step up every 100 ms (2026-12-12: with only the 70 % jump, a cluster
			 * that a quiet moment had stepped down to the bottom stayed there at 50-65 % busy -- 600 and 700 MHz under the UI after
			 * 20 minutes, the phone "slower the longer it is on"). Under 20 % for a second: one step down.
			 */
			if (busiest[cl] >= 70) {
				zu_gov_quiet[cl] = 0;
				zu_gov_set(cl, zu_gov_cap[cl]);
			} else if (busiest[cl] >= 40) {
				zu_gov_quiet[cl] = 0;
				if (zu_gov_level[cl] < zu_gov_cap[cl]) {
					zu_gov_set(cl, zu_gov_level[cl] + 1);
				}
			} else if (busiest[cl] < 20 && ++zu_gov_quiet[cl] >= 10) {
				zu_gov_quiet[cl] = 0;
				if (zu_gov_level[cl] > 0 && zu_gov_level[cl] < ZU_GOV_LEVELS) {
					zu_gov_set(cl, zu_gov_level[cl] - 1);
				}
			} else if (busiest[cl] >= 20) {
				zu_gov_quiet[cl] = 0;
			}
			if (zu_gov_level[cl] > zu_gov_cap[cl]) {
				zu_gov_set(cl, zu_gov_cap[cl]);
			}
		}
		/*
		 * The memory clock (ACPM domain 0, MIF): the bootloader leaves it at the top, 2028 MHz, all the time. Idle on the home
		 * screen it costs 65 mA or more over 1352 MHz and below (2026-12-12). Any cluster 30 % busy: the top at once; every one
		 * under 15 % for 2 s: mif_idle_khz (boot-arg, default 845000; 0 leaves the memory clock alone).
		 */
		{
			static uint32_t mif_idle = 1;
			static unsigned mif_quiet;
			const bool busy = boosted || busiest[0] >= 30 || busiest[1] >= 30 || busiest[2] >= 30;
			const bool quiet = busiest[0] < 15 && busiest[1] < 15 && busiest[2] < 15;
			uint32_t want = 0;

			if (mif_idle == 1) {
				mif_idle = 845000;
				(void) PE_parse_boot_argn("mif_idle_khz", &mif_idle, sizeof(mif_idle));
			}
			if (mif_idle != 0) {
				if (!zu_gov_on || busy) {
					mif_quiet = 0;
					/* hot (zu_thermal_step's stage): the memory clock held lower too */
					want = zu_th_stage >= 2 ? mif_idle : zu_th_stage == 1 ? 1352000 : 2028000;
				} else if (quiet && ++mif_quiet >= 20) {
					want = mif_idle;
				} else if (!quiet) {
					mif_quiet = 0;
				}
				zu_mif_set(want);
			}
		}
	}
}

static int zd_panel_120(void);

/* The governor and its heat guard: started at boot (zu_gov_boot), or by the first write of kern.hakios.cpugov. */
static void
zu_gov_start(void)
{
	thread_t thread;

	if (!zu_gov_started && kernel_thread_start(zu_gov_thread, NULL, &thread) == KERN_SUCCESS) {
		uint32_t d7 = 600000;

		zu_gov_started = true;
		thread_deallocate(thread);
		printf("cpugov: started (%s)\n", zu_gov_on ? "following the load" : "held at the top");
		/*
		 * ACPM's domain 7 (by its place after the DSU, the GPU's L2 / memory side): the bootloader leaves it at 150 MHz,
		 * and SpringBoard's swipes ran at 35 frames a second however fast the cores; at 600 MHz they run at 55-57, the
		 * panel's 60 nearly (2026-12-11; 800-1200 MHz gave nothing more). Boot-arg d7_khz (0: left as the bootloader set it).
		 */
		(void) PE_parse_boot_argn("d7_khz", &d7, sizeof(d7));
		if (d7 != 0) {
			uint32_t cmd[4] = { 7, d7, 0, 0 };
			int r = zu_dvfs_xfer(cmd);

			printf("cpugov: domain 7 asked for %u kHz: %s (now %u kHz)\n", d7, r == 0 ? "answered" : "no answer", zu_dvfs_get(7));
		}
		{
			/*
			 * ACPM's domain 8, the GPU's own clock (its shader cores): the bootloader leaves it at 160 MHz, its lowest row, and
			 * a frame of the home screen took 4.6-6.3 ms of GPU there, 3 ms at 900 MHz, the top row (2026-12-12). Boot-arg
			 * d8_khz (0: left as the bootloader set it).
			 */
			uint32_t d8 = 900000;

			(void) PE_parse_boot_argn("d8_khz", &d8, sizeof(d8));
			zu_gpu_khz_top = d8;
			zu_gpu_khz_now = d8;
			zu_gpu_khz_cap = d8;
			if (d8 != 0) {
				uint32_t cmd[4] = { 8, d8, 0, 0 };
				int r = zu_dvfs_xfer(cmd);

				printf("cpugov: domain 8 asked for %u kHz: %s (now %u kHz)\n", d8, r == 0 ? "answered" : "no answer", zu_dvfs_get(8));
			}
		}
		{
			uint32_t hz = 0;

			if (PE_parse_boot_argn("panel_hz", &hz, sizeof(hz)) && hz == 120) {
				(void) zd_panel_120();
			}
		}
	}
}

/* 30 s into the boot the governor (and so the heat guard) runs whether or not anything asked for it: following the load. */
static void
zu_gov_boot(void *arg __unused, wait_result_t wr __unused)
{
	delay_for_interval(30, NSEC_PER_SEC);
	if (!zu_gov_started) {
		zu_gov_on = 1;
		zu_gov_start();
	}
}

static int
zu_cpugov_sysctl SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	int value = zu_gov_on, error = sysctl_handle_int(oidp, &value, 0, req);

	if (error != 0 || req->newptr == USER_ADDR_NULL) {
		return error;
	}
	if (proc_suser(current_proc()) != 0) {
		return EPERM;
	}
	zu_gov_on = value != 0;
	zu_gov_start();
	return 0;
}

SYSCTL_PROC(_kern_hakios, OID_AUTO, cpugov, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_ANYBODY | CTLFLAG_LOCKED, NULL, 0,
    zu_cpugov_sysctl, "I", "root: 1 the clocks follow the load (idle low, busy high), 0 held at the top of their ladders");

static int
zu_cpugov_stat_sysctl SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	char out[200];
	int n = snprintf(out, sizeof(out), "%s; cl0 %u%% %u kHz, cl1 %u%% %u kHz, cl2 %u%% %u kHz; caps %u %u %u; %llu changes",
	    zu_gov_on ? "following the load" : "held", zu_gov_busy[0], (zu_gov_level[0] < ZU_GOV_LEVELS ? zu_gov_ladder[0][zu_gov_level[0]] : 0), zu_gov_busy[1],
	    (zu_gov_level[1] < ZU_GOV_LEVELS ? zu_gov_ladder[1][zu_gov_level[1]] : 0), zu_gov_busy[2], (zu_gov_level[2] < ZU_GOV_LEVELS ? zu_gov_ladder[2][zu_gov_level[2]] : 0), zu_gov_cap[0], zu_gov_cap[1], zu_gov_cap[2],
	    zu_gov_changes);
	return SYSCTL_OUT(req, out, (size_t)n + 1);
}

SYSCTL_PROC(_kern_hakios, OID_AUTO, cpugov_stat, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_ANYBODY | CTLFLAG_LOCKED, NULL, 0,
    zu_cpugov_stat_sysctl, "A", "the governor: how busy each cluster's busiest core was, its clock, the caps");

static int
zu_temps_sysctl SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	char out[160];
	int n;

	if (!zu_gov_started) {
		for (unsigned z = 0; z < 4; z++) {
			zu_temp[z] = zu_tmu_read(z);
		}
	}
	n = snprintf(out, sizeof(out), "big %u mid %u little %u gpu %u (C); battery %d; stage %u; %llu reads, %llu failed", zu_temp[0],
	    zu_temp[1], zu_temp[2], zu_temp[3], zu_th_batt, zu_th_stage, zu_tmu_reads, zu_tmu_fails);
	return SYSCTL_OUT(req, out, (size_t)n + 1);
}

SYSCTL_PROC(_kern_hakios, OID_AUTO, temps, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_ANYBODY | CTLFLAG_LOCKED, NULL, 0,
    zu_temps_sysctl, "A", "ACPM's TMU: the BIG, MID, LITTLE and GPU zones in degrees C (0: no answer)");


/*
 * (HakiOS caiman, 2026-12-10) kern.hakios.dpu_peek: root writes a physical address in the display block (DECON, DPP and
 * their DMA, 0x19400000 to 0x199fffff, 4-byte aligned), a read gives the 32-bit register there. Read-only to the hardware:
 * for finding which DPP channel scans out the firmware's framebuffer and how its DECON is set up (page flipping).
 */
#define ZU_DPU_PA       0x19400000u
#define ZU_DPU_SIZE     0x00600000u
static vm_offset_t zu_dpu_va;
static uint32_t zu_dpu_addr;

static int
zu_dpu_peek_sysctl SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	int value = 0, error;

	if (zu_dpu_addr != 0) {
		if (zu_dpu_va == 0) {
			zu_dpu_va = ml_io_map(ZU_DPU_PA, ZU_DPU_SIZE);
		}
		value = zu_dpu_va != 0 ? (int)*(volatile uint32_t *)(zu_dpu_va + (zu_dpu_addr - ZU_DPU_PA)) : 0;
	}
	error = sysctl_handle_int(oidp, &value, 0, req);
	if (error != 0 || req->newptr == USER_ADDR_NULL) {
		return error;
	}
	if (proc_suser(current_proc()) != 0) {
		return EPERM;
	}
	if ((uint32_t)value < ZU_DPU_PA || (uint32_t)value >= ZU_DPU_PA + ZU_DPU_SIZE || ((uint32_t)value & 3) != 0) {
		return EINVAL;
	}
	zu_dpu_addr = (uint32_t)value;
	return 0;
}

SYSCTL_PROC(_kern_hakios, OID_AUTO, dpu_peek, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_ANYBODY | CTLFLAG_LOCKED, NULL, 0,
    zu_dpu_peek_sysctl, "I", "root: write a display-block physical address, read the register there");


/*
 * (HakiOS caiman, 2026-12-10) kern.hakios.peek_reg: root writes one listed physical register address, a read gives that
 * 32-bit register. Read only, one word at a time: reading a whole page crashed (SError) -- holes in a block are not readable.
 * For the battery's I2C bus: PERIC0's sysreg, the USI mode word of hsi2c_6 (usi-offset 0x14).
 */
static const uint32_t zu_peek_regs[] = {
	0x10821014u,                                            /* PERIC0 sysreg: hsi2c_6's USI mode */
	/* CMU_PERIC0 (0x10800000), USI6's clocks (zumapro, as linux-omarchy-mobile's clk-zumapro.c lists them) */
	0x108006a0u,                                            /* mout_peric0_usi6_user */
	0x10801824u,                                            /* dout_peric0_usi6 */
	0x10802098u, 0x1080209cu, 0x108020e4u,                  /* gout usi6 ipclk, pclk, rstnsync (bit 21: on) */
};
static uint32_t zu_peek_at;
static uint32_t zu_peek_page[4];
static vm_offset_t zu_peek_va[4];

static int
zu_peek_reg_sysctl SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	int value = 0, error;

	if (zu_peek_at != 0) {
		/* each page mapped once and kept, like dpu_peek: ml_io_unmap of such a mapping panics (write_pte_fast) */
		uint32_t page = zu_peek_at & ~0xfffu;
		unsigned i;

		for (i = 0; i < 4 && zu_peek_page[i] != 0 && zu_peek_page[i] != page; i++) {
		}
		if (i < 4 && zu_peek_page[i] == 0) {
			zu_peek_va[i] = ml_io_map(page, 4096);
			if (zu_peek_va[i] != 0) {
				zu_peek_page[i] = page;
			}
		}
		if (i < 4 && zu_peek_page[i] == page) {
			value = (int)*(volatile uint32_t *)(zu_peek_va[i] + (zu_peek_at & 0xfffu));
		}
	}
	error = sysctl_handle_int(oidp, &value, 0, req);
	if (error != 0 || req->newptr == USER_ADDR_NULL) {
		return error;
	}
	if (proc_suser(current_proc()) != 0) {
		return EPERM;
	}
	for (unsigned i = 0; i < sizeof(zu_peek_regs) / sizeof(zu_peek_regs[0]); i++) {
		if ((uint32_t)value == zu_peek_regs[i]) {
			zu_peek_at = (uint32_t)value;
			return 0;
		}
	}
	return EINVAL;
}

SYSCTL_PROC(_kern_hakios, OID_AUTO, peek_reg, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_ANYBODY | CTLFLAG_LOCKED, NULL, 0,
    zu_peek_reg_sysctl, "I", "root: write a listed register address, read that 32-bit register");

/*
 * (HakiOS caiman, 2026-12-11) DSI commands to the panel through DSIM0 (0x19440000, the device tree's drmdsim@19440000), for the
 * panel's refresh rate (its CM4 driver in Google's caimito panel modules: unlock F0 5A 5A, the rate 60 <n>, F7 0F, lock F0 A5 A5).
 * Registers by name from Google's display/samsung cal headers: PKTHDR 0x58 (ID [7:0], DATA0 [15:8], DATA1 [23:16]), PAYLOAD 0x5c,
 * FIFOCTRL 0x68 (bit 11 header FIFO full, bit 10 header FIFO empty, bit 9 payload full, bit 8 payload empty), CMD_CONFIG 0x80
 * (bit 16 PKT_GO_EN, bit 17 PKT_GO_RDY), INTSRC 0x50.
 * kern.hakios.dsim: the registers 0x00..0x11c. kern.hakios.dsi_send: root, hex bytes ("F0 5A 5A"): one byte a DCS short write
 * without parameter (0x05), two a short write with one (0x15), more a long write (0x39).
 */
#define ZD_DSIM0                0x19440000u
#define ZD_PKTHDR               0x58
#define ZD_PAYLOAD              0x5c
#define ZD_FIFOCTRL             0x68
#define ZD_CMD_CONFIG           0x80
#define ZD_PH_FULL              (1u << 11)
#define ZD_PH_EMPTY             (1u << 10)
#define ZD_PL_FULL              (1u << 9)
#define ZD_PKT_GO_EN            (1u << 16)
#define ZD_PKT_GO_RDY           (1u << 17)
static vm_offset_t zd_va;
static LCK_GRP_DECLARE(zd_grp, "hakios-dsim");
static LCK_MTX_DECLARE(zd_lock, &zd_grp);
static char zd_last[160] = "nothing sent";

static inline uint32_t zd_rd(uint32_t off) { return *(volatile uint32_t *)(zd_va + off); }
static inline void zd_wr(uint32_t off, uint32_t v) { *(volatile uint32_t *)(zd_va + off) = v; }

#define ZD_DECON0               0x19470000u
static vm_offset_t zd_decon;

static bool
zd_map(void)
{
	if (zd_va == 0) {
		zd_va = ml_io_map(ZD_DSIM0, 0x1000);
	}
	if (zd_decon == 0) {
		zd_decon = ml_io_map(ZD_DECON0, 0x1000);
	}
	return zd_va != 0 && zd_decon != 0;
}

static bool
zd_wait_clear(uint32_t off, uint32_t bit, unsigned usecs)
{
	for (unsigned i = 0; i < usecs / 10; i++) {
		if ((zd_rd(off) & bit) == 0) {
			return true;
		}
		delay(10);
	}
	return (zd_rd(off) & bit) == 0;
}

/* one DCS write; 0 when the header FIFO emptied after it */
static int
zd_send(const uint8_t *b, unsigned n)
{
	uint32_t header;

	if (n == 0 || n > 64 || !zd_map()) {
		return EINVAL;
	}
	if (!zd_wait_clear(ZD_FIFOCTRL, ZD_PH_FULL, 20000)) {
		return EBUSY;
	}
	if (n == 1) {
		header = 0x05u | ((uint32_t)b[0] << 8);
	} else if (n == 2) {
		header = 0x15u | ((uint32_t)b[0] << 8) | ((uint32_t)b[1] << 16);
	} else {
		for (unsigned i = 0; i < n; i += 4) {
			uint32_t w = 0;

			for (unsigned j = 0; j < 4 && i + j < n; j++) {
				w |= (uint32_t)b[i + j] << (8 * j);
			}
			if (!zd_wait_clear(ZD_FIFOCTRL, ZD_PL_FULL, 20000)) {
				return EBUSY;
			}
			zd_wr(ZD_PAYLOAD, w);
		}
		header = 0x39u | ((n & 0xffu) << 8) | (((n >> 8) & 0xffu) << 16);
	}
	zd_wr(ZD_PKTHDR, header);
	if (zd_rd(ZD_CMD_CONFIG) & ZD_PKT_GO_EN) {
		zd_wr(ZD_CMD_CONFIG, zd_rd(ZD_CMD_CONFIG) | ZD_PKT_GO_RDY);
	}
	/* sent once the header FIFO is empty again */
	for (unsigned i = 0; i < 5000; i++) {             /* 50 ms */
		if (zd_rd(ZD_FIFOCTRL) & ZD_PH_EMPTY) {
			return 0;
		}
		delay(10);
	}
	return ETIMEDOUT;
}

/*
 * The panel (CM4, Pixel 9 Pro) to 120 Hz: the sequence its Google driver sends for high-speed operation, manual frame rate,
 * 120 Hz, fixed TE (cm4_set_panel_feat: TE, op rate, early exit, DBI, frequency, update). The bootloader leaves it at 60 Hz;
 * DECON0 is triggered by the panel's TE, so its frames follow (119-120 a second, 2026-12-11). Boot-arg panel_hz=120 (default 0).
 */
static int
zd_panel_120(void)
{
	static const uint8_t seq[][10] = {
		{ 3, 0xf0, 0x5a, 0x5a }, { 2, 0xb9, 0x51 }, { 4, 0xb0, 0x00, 0x08, 0xb9 },
		{ 9, 0xb9, 0x0b, 0x1e, 0x00, 0x1f, 0x0b, 0x1e, 0x00, 0x1f }, { 4, 0xb0, 0x00, 0x02, 0xb9 }, { 2, 0xb9, 0x00 },
		{ 2, 0xf2, 0x01 }, { 2, 0x60, 0x00 }, { 4, 0xb0, 0x00, 0x01, 0xbd }, { 2, 0xbd, 0x01 }, { 4, 0xb0, 0x00, 0x67, 0x69 },
		{ 2, 0x69, 0x3c }, { 2, 0xbd, 0x21 }, { 2, 0x60, 0x00 }, { 2, 0xf7, 0x0f }, { 3, 0xf0, 0xa5, 0xa5 },
	};
	int e = 0;

	lck_mtx_lock(&zd_lock);
	for (unsigned i = 0; i < sizeof(seq) / sizeof(seq[0]) && e == 0; i++) {
		e = zd_send(&seq[i][1], seq[i][0]);
	}
	snprintf(zd_last, sizeof(zd_last), "panel to 120 Hz: %d", e);
	lck_mtx_unlock(&zd_lock);
	printf("dsi: %s\n", zd_last);
	return e;
}

/*
 * The panel's brightness for drivers/board/backlight.c (backend hook, boot-args backlight=2 bl_backend=hook): the CM4's
 * DBV through DCS 0x51, two bytes, most significant first, in its normal range 176..3271 (2..1250 nits; 3272..4095 is
 * HBM and is never asked for); dark is "all pixels off" (0x22) and lit again with "normal mode" (0x13), as Google's
 * panel-gs-cm4.c does instead of DBV 0. The bootloader leaves 1209 (140 nits), which is what the panel goes back to.
 */
#define ZD_DBV_MIN      176
#define ZD_DBV_MAX      3271
#define ZD_DBV_BOOT     1209

static bool
zd_bl_send(uint32_t raw)
{
	static bool dark;
	uint8_t c[3];
	int e = 0;

	lck_mtx_lock(&zd_lock);
	if (raw == 0) {
		if (!dark) {
			c[0] = 0x22;
			e = zd_send(c, 1);
			dark = e == 0;
		}
	} else {
		raw = raw < ZD_DBV_MIN ? ZD_DBV_MIN : raw > ZD_DBV_MAX ? ZD_DBV_MAX : raw;
		if (dark) {
			c[0] = 0x13;
			e = zd_send(c, 1);
			dark = e != 0;
		}
		if (e == 0) {
			c[0] = 0x51;
			c[1] = (uint8_t)(raw >> 8);
			c[2] = (uint8_t)raw;
			e = zd_send(c, 3);
		}
	}
	lck_mtx_unlock(&zd_lock);
	return e == 0;
}

static int
zd_panel_sysctl SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	int value = 0, error = sysctl_handle_int(oidp, &value, 0, req);

	if (error != 0 || req->newptr == USER_ADDR_NULL) {
		return error;
	}
	if (proc_suser(current_proc()) != 0) {
		return EPERM;
	}
	return value == 120 ? zd_panel_120() : EINVAL;
}

SYSCTL_PROC(_kern_hakios, OID_AUTO, panel_hz, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_ANYBODY | CTLFLAG_LOCKED, NULL, 0,
    zd_panel_sysctl, "I", "root: 120 puts the panel at 120 Hz");

static int
zd_dump_sysctl SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	char out[1400];
	int n = 0;

	if (!zd_map()) {
		return ENXIO;
	}
	for (uint32_t off = 0; off <= 0x11c; off += 4) {
		n += snprintf(out + n, sizeof(out) - (size_t)n, "%03x:%08x%s", off, zd_rd(off), (off & 0x1c) == 0x1c ? "\n" : " ");
	}
	/* DECON0: GLOBAL_CON 0x20, TRIG_CON 0x30 (HW_TRIG_SKIP [23:16], HW_TRIG_EN bit 0), TRIG_TIMER 0x34, HW_TE_CNT 0x38, frame count 0x04 */
	n += snprintf(out + n, sizeof(out) - (size_t)n, "decon0: frames %u global %08x trig %08x timer %08x te_cnt %08x\n",
	    *(volatile uint32_t *)(zd_decon + 0x04), *(volatile uint32_t *)(zd_decon + 0x20), *(volatile uint32_t *)(zd_decon + 0x30),
	    *(volatile uint32_t *)(zd_decon + 0x34), *(volatile uint32_t *)(zd_decon + 0x38));
	n += snprintf(out + n, sizeof(out) - (size_t)n, "last: %s\n", zd_last);
	return SYSCTL_OUT(req, out, (size_t)n + 1);
}

SYSCTL_PROC(_kern_hakios, OID_AUTO, dsim, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED, NULL, 0,
    zd_dump_sysctl, "A", "DSIM0's registers 0x000..0x11c and the last DSI command sent");

static int
zd_send_sysctl SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	char text[200] = "";
	uint8_t b[64];
	unsigned n = 0;
	int error = sysctl_handle_string(oidp, text, sizeof(text), req), e;
	const char *p = text;

	if (error != 0 || req->newptr == USER_ADDR_NULL) {
		return error;
	}
	if (proc_suser(current_proc()) != 0) {
		return EPERM;
	}
	while (*p != '\0' && n < sizeof(b)) {
		unsigned v = 0, digits = 0;

		while (*p == ' ' || *p == ',') {
			p++;
		}
		while (digits < 2 && ((*p >= '0' && *p <= '9') || (*p >= 'a' && *p <= 'f') || (*p >= 'A' && *p <= 'F'))) {
			v = v * 16 + (unsigned)(*p <= '9' ? *p - '0' : (*p | 0x20) - 'a' + 10);
			p++;
			digits++;
		}
		if (digits == 0) {
			break;
		}
		b[n++] = (uint8_t)v;
	}
	if (n == 0) {
		return EINVAL;
	}
	lck_mtx_lock(&zd_lock);
	e = zd_send(b, n);
	snprintf(zd_last, sizeof(zd_last), "%s (%u bytes): %d, fifoctrl %#x", text, n, e, zd_va ? zd_rd(ZD_FIFOCTRL) : 0);
	lck_mtx_unlock(&zd_lock);
	printf("dsi: %s\n", zd_last);
	return e;
}

SYSCTL_PROC(_kern_hakios, OID_AUTO, dsi_send, CTLTYPE_STRING | CTLFLAG_RW | CTLFLAG_ANYBODY | CTLFLAG_LOCKED, NULL, 0,
    zd_send_sysctl, "A", "root: a DCS write to the panel through DSIM0, hex bytes");

/* kern.hakios.dsim_write: root, "OFFSET VALUE" in hex, only DSIM0's command-mode TE registers (CMD_TE_CTRL0 0x84, CTRL1 0x88:
 * TIME_TE_PROTECT_ON [31:16], TIME_TE_TOUT [15:0], worked out by the firmware for a 60 Hz panel) */
static int
zd_write_sysctl SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	char text[64] = "";
	int error = sysctl_handle_string(oidp, text, sizeof(text), req);
	uint64_t off = 0, value = 0;
	const char *p = text;

	if (error != 0 || req->newptr == USER_ADDR_NULL) {
		return error;
	}
	if (proc_suser(current_proc()) != 0) {
		return EPERM;
	}
	for (int which = 0; which < 2; which++) {
		uint64_t v = 0;
		unsigned digits = 0;

		while (*p == ' ') {
			p++;
		}
		if (p[0] == '0' && (p[1] == 'x' || p[1] == 'X')) {
			p += 2;
		}
		while ((*p >= '0' && *p <= '9') || (*p >= 'a' && *p <= 'f') || (*p >= 'A' && *p <= 'F')) {
			v = v * 16 + (uint64_t)(*p <= '9' ? *p - '0' : (*p | 0x20) - 'a' + 10);
			p++;
			digits++;
		}
		if (digits == 0) {
			return EINVAL;
		}
		*(which ? &value : &off) = v;
	}
	/* 0x84, 0x88: DSIM0's TE registers; 0xd30: DECON0's TRIG_CON (then a global shadow update, SHD_REG_UP_REQ 0x50) */
	if ((off != 0x84 && off != 0x88 && off != 0xd30) || !zd_map()) {
		return EINVAL;
	}
	lck_mtx_lock(&zd_lock);
	if (off == 0xd30) {
		*(volatile uint32_t *)(zd_decon + 0x30) = (uint32_t)value;
		*(volatile uint32_t *)(zd_decon + 0x50) = (1u << 31) | (1u << 20);
		delay(40000);
		printf("dsi: DECON0 TRIG_CON <- %#llx, reads %#x\n", value, *(volatile uint32_t *)(zd_decon + 0x30));
	} else {
		zd_wr((uint32_t)off, (uint32_t)value);
		printf("dsi: DSIM0 %#llx <- %#llx, reads %#x\n", off, value, zd_rd((uint32_t)off));
	}
	lck_mtx_unlock(&zd_lock);
	return 0;
}

SYSCTL_PROC(_kern_hakios, OID_AUTO, dsim_write, CTLTYPE_STRING | CTLFLAG_RW | CTLFLAG_ANYBODY | CTLFLAG_LOCKED, NULL, 0,
    zd_write_sysctl, "A", "root: write DSIM0's TE control register, 84 or 88 then the value, in hex");

/*
 * (HakiOS caiman, 2026-12-10) The display's recording (boot-arg rec_secs=, MiniIOMobileFramebuffer record()) read out over SSH,
 * as caiman has no loader "bench" to hand it over: root writes an offset to kern.hakios.rec_off (which also stops the recording,
 * so that what is read stands still), kern.hakios.rec gives up to 4 MiB of it from there. hkshot rec reads all of it.
 */
extern uint64_t loader_recording[3];    /* { physical address, bytes, kernel address } */
int hakios_rec_frozen;
static uint64_t zu_rec_off;

static int
zu_rec_off_sysctl SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	int value = (int)zu_rec_off, error = sysctl_handle_int(oidp, &value, 0, req);

	if (error != 0 || req->newptr == USER_ADDR_NULL) {
		return error;
	}
	if (proc_suser(current_proc()) != 0) {
		return EPERM;
	}
	if (value < 0) {
		/* -1: read out; the recording goes on */
		hakios_rec_frozen = 0;
		zu_rec_off = 0;
		return 0;
	}
	hakios_rec_frozen = 1;
	zu_rec_off = (uint64_t)value;
	return 0;
}

SYSCTL_PROC(_kern_hakios, OID_AUTO, rec_off, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_ANYBODY | CTLFLAG_LOCKED, NULL, 0,
    zu_rec_off_sysctl, "I", "root: where in the display's recording kern.hakios.rec reads from (stops the recording)");

static int
zu_rec_sysctl SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	/* (its length from its header: "RWREC003", u32 width, height, frames, oldest, u64 began; frames of u64 + width*height*3) */
	const uint32_t *h = (const uint32_t *)(uintptr_t)loader_recording[2];
	const uint64_t total = h == NULL ? 0 : 32 + (uint64_t)h[4] * (8 + (uint64_t)h[2] * h[3] * 3);
	uint64_t n;

	if (loader_recording[2] == 0 || zu_rec_off >= total) {
		return SYSCTL_OUT(req, "", 0);
	}
	n = total - zu_rec_off;
	n = n > (4u << 20) ? (4u << 20) : n;
	return SYSCTL_OUT(req, (const void *)(uintptr_t)(loader_recording[2] + zu_rec_off), (size_t)n);
}

SYSCTL_PROC(_kern_hakios, OID_AUTO, rec, CTLTYPE_OPAQUE | CTLFLAG_RD | CTLFLAG_ANYBODY | CTLFLAG_LOCKED, NULL, 0,
    zu_rec_sysctl, "S", "the display's recording, up to 4 MiB from kern.hakios.rec_off");


/*
 * (HakiOS caiman, 2026-12-10) The battery: the MAX77779's fuel gauge (I2C 0x36) on hsi2c_6 (0x108d0000, USI6 of PERIC0), read
 * here and handed to the power source iOS reads (battery.c hakios_battery_report -> iokit BoardBattery.cpp). Boot-arg zbatt=1.
 *
 * Android's bootloader leaves the bus ready: USI6 in I2C mode (sysreg 0x10821014 = 4), its clocks on (CMU_PERIC0 gates
 * 0x2098/0x209c/0x20e4 bit 21), the pins (gpp12-0/1 function 3), and the controller's timing for its speed. Nothing of that is
 * changed here except the controller's own transfer registers: the Exynos HSI2C's auto mode, polled (no interrupt is enabled
 * at the GIC), every wait bounded, a software reset (timing put back as it was) after a failed transfer. The register layout is
 * the Exynos HSI2C's as Linux's i2c-exynos5.c documents it; the gauge's registers are ModelGauge m5's (MAX1720x layout, as a
 * dump of all 256 showed: 0x08..0x0a are the max/min pairs): RepSOC 0x06 in 1/256 %, VCell 0x1a in 78.125 uV, Temp 0x1b in
 * 1/256 C, Current 0x1c (AvgCurrent 0x1d) in 1.5625 uV over the 2 mOhm sense resistor, FullCapRep 0x10 and DesignCap 0x18 in
 * 5 uVh over it. RepCap (0x05) read 0xff00, so the charge is RepSOC of FullCapRep. Read only: the gauge is never written.
 */
#define ZB_I2C_PA               0x108d0000u
#define ZB_GAUGE                0x36u
#define ZB_RSENSE_MOHM          2

#define ZB_CTL                  0x00
#define ZB_FIFO_CTL             0x04
#define ZB_TRAILIG_CTL          0x08
#define ZB_INT_ENABLE           0x20
#define ZB_INT_STATUS           0x24
#define ZB_FIFO_STATUS          0x30
#define ZB_TX_DATA              0x34
#define ZB_RX_DATA              0x38
#define ZB_CONF                 0x40
#define ZB_AUTO_CONF            0x44
#define ZB_TRANS_STATUS         0x50
#define ZB_TIMING_HS1           0x54
#define ZB_ADDR                 0x70
#define ZB_USI_CON              0xc4
#define ZB_USI_OPTION           0xc8

#define ZB_CTL_FUNC_I2C         (1u << 0)
#define ZB_CTL_MASTER           (1u << 3)
#define ZB_CTL_RXCHON           (1u << 6)
#define ZB_CTL_TXCHON           (1u << 7)
#define ZB_CTL_SW_RST           (1u << 31)
#define ZB_FIFO_RX_EN           (1u << 0)
#define ZB_FIFO_TX_EN           (1u << 1)
#define ZB_INT_TRANS_DONE       (1u << 7)
#define ZB_INT_ERRORS           (0xfu << 8)     /* abort, no ack, no device, timeout */
#define ZB_RX_EMPTY             (1u << 24)
#define ZB_RX_LVL(x)            (((x) >> 16) & 0x7f)
#define ZB_TX_EMPTY             (1u << 8)
#define ZB_CONF_AUTO            (1u << 31)
#define ZB_AUTO_READ            (1u << 16)
#define ZB_AUTO_STOP            (1u << 17)
#define ZB_AUTO_RUN             (1u << 31)
#define ZB_MASTER_BUSY          (1u << 17)

static vm_offset_t zb_va;
static uint32_t zb_saved[1 + 7];                /* CONF, TIMING_HS1..TIMING_SLA (0x54..0x6c) as the bootloader left them */
static uint32_t zb_trailing;
static uint64_t zb_reads, zb_failures, zb_resets;
static char zb_last[256] = "not started";
static char zb_first[256];
static char zb_dump[1400];           /* the gauge's registers 0x00..0xff once, at the start (kern.hakios.zbatt_dump) */

static inline uint32_t zb_rd(uint32_t off) { return *(volatile uint32_t *)(zb_va + off); }
static inline void zb_wr(uint32_t off, uint32_t v) { *(volatile uint32_t *)(zb_va + off) = v; }

/* until (reg & mask) == want, at most usecs; true if it came */
static bool
zb_wait(uint32_t off, uint32_t mask, uint32_t want, unsigned usecs)
{
	for (unsigned i = 0; i < usecs / 10; i++) {
		if ((zb_rd(off) & mask) == want) {
			return true;
		}
		delay(10);
	}
	return (zb_rd(off) & mask) == want;
}

static void
zb_reset(void)
{
	zb_resets++;
	zb_wr(ZB_CTL, zb_rd(ZB_CTL) | ZB_CTL_SW_RST);
	delay(10);
	zb_wr(ZB_CTL, zb_rd(ZB_CTL) & ~ZB_CTL_SW_RST);
	zb_wr(ZB_CONF, zb_saved[0] | ZB_CONF_AUTO);
	for (unsigned i = 0; i < 7; i++) {
		zb_wr(ZB_TIMING_HS1 + 4 * i, zb_saved[1 + i]);
	}
	zb_wr(ZB_TRAILIG_CTL, zb_trailing);
	zb_wr(ZB_INT_ENABLE, 0);
	zb_wr(ZB_CTL, ZB_CTL_MASTER | ZB_CTL_FUNC_I2C);
}

/* the end of one auto-mode transfer: TRANS_DONE, or (if that bit does not show unenabled) the FIFO and the master gone quiet */
static int
zb_done(bool reading, unsigned want_rx)
{
	for (unsigned i = 0; i < 2000; i++) {             /* 20 ms */
		uint32_t is = zb_rd(ZB_INT_STATUS), fs = zb_rd(ZB_FIFO_STATUS);

		if (is & ZB_INT_ERRORS) {
			return (int)(is & ZB_INT_ERRORS);
		}
		if (is & ZB_INT_TRANS_DONE) {
			return 0;
		}
		if (i >= 100 && (reading ? ZB_RX_LVL(fs) >= want_rx : (fs & ZB_TX_EMPTY) != 0) &&
		    (zb_rd(ZB_TRANS_STATUS) & ZB_MASTER_BUSY) == 0) {
			return 0;
		}
		delay(10);
	}
	return -1;
}

/* the gauge's 16-bit register reg (little endian): a write of reg without stop, then a 2-byte read with stop */
static int
zb_readn(uint8_t slave, uint8_t reg, uint8_t *b, unsigned n)
{
	uint32_t ctl = (zb_rd(ZB_CTL) & ~(ZB_CTL_RXCHON | ZB_CTL_TXCHON)) | ZB_CTL_MASTER | ZB_CTL_FUNC_I2C;
	int e;

	if (!zb_wait(ZB_TRANS_STATUS, ZB_MASTER_BUSY, 0, 5000)) {
		return -2;
	}
	for (unsigned i = 0; i < 64 && !(zb_rd(ZB_FIFO_STATUS) & ZB_RX_EMPTY); i++) {
		(void)zb_rd(ZB_RX_DATA);
	}
	zb_wr(ZB_INT_STATUS, zb_rd(ZB_INT_STATUS));
	zb_wr(ZB_ADDR, ((uint32_t)slave & 0x3ff) << 10);
	zb_wr(ZB_FIFO_CTL, ZB_FIFO_RX_EN | ZB_FIFO_TX_EN | (1u << 4) | (1u << 16));

	zb_wr(ZB_CTL, ctl | ZB_CTL_TXCHON);
	zb_wr(ZB_AUTO_CONF, 1);
	zb_wr(ZB_TX_DATA, reg);
	zb_wr(ZB_AUTO_CONF, 1 | ZB_AUTO_RUN);
	if ((e = zb_done(false, 0)) != 0) {
		return e;
	}

	zb_wr(ZB_INT_STATUS, zb_rd(ZB_INT_STATUS));
	zb_wr(ZB_CTL, ctl | ZB_CTL_RXCHON);
	zb_wr(ZB_AUTO_CONF, n | ZB_AUTO_READ | ZB_AUTO_STOP);
	zb_wr(ZB_AUTO_CONF, n | ZB_AUTO_READ | ZB_AUTO_STOP | ZB_AUTO_RUN);
	if ((e = zb_done(true, n)) != 0) {
		return e;
	}
	if (ZB_RX_LVL(zb_rd(ZB_FIFO_STATUS)) < n) {
		return -3;
	}
	for (unsigned i = 0; i < n; i++) {
		b[i] = (uint8_t)zb_rd(ZB_RX_DATA);
	}
	zb_reads++;
	return 0;
}

static int
zb_read16(uint8_t reg, uint16_t *out)
{
	uint8_t b[2];
	int e = zb_readn(ZB_GAUGE, reg, b, 2);

	if (e == 0) {
		*out = (uint16_t)(b[0] | (b[1] << 8));
	}
	return e;
}

/* one byte written to an 8-bit register of another chip on the bus: reg and the value, with stop */
static int
zb_write8(uint8_t slave, uint8_t reg, uint8_t value)
{
	uint32_t ctl = (zb_rd(ZB_CTL) & ~(ZB_CTL_RXCHON | ZB_CTL_TXCHON)) | ZB_CTL_MASTER | ZB_CTL_FUNC_I2C;

	if (!zb_wait(ZB_TRANS_STATUS, ZB_MASTER_BUSY, 0, 5000)) {
		return -2;
	}
	zb_wr(ZB_INT_STATUS, zb_rd(ZB_INT_STATUS));
	zb_wr(ZB_ADDR, ((uint32_t)slave & 0x3ff) << 10);
	zb_wr(ZB_FIFO_CTL, ZB_FIFO_RX_EN | ZB_FIFO_TX_EN | (1u << 4) | (1u << 16));
	zb_wr(ZB_CTL, ctl | ZB_CTL_TXCHON);
	zb_wr(ZB_AUTO_CONF, 2 | ZB_AUTO_STOP);
	zb_wr(ZB_TX_DATA, reg);
	zb_wr(ZB_TX_DATA, value);
	zb_wr(ZB_AUTO_CONF, 2 | ZB_AUTO_STOP | ZB_AUTO_RUN);
	return zb_done(false, 0);
}

static LCK_GRP_DECLARE(zb_grp, "hakios-hsi2c6");
static LCK_MTX_DECLARE(zb_lock, &zb_grp);

static int zb_get_locked(uint8_t reg, uint16_t *out);

static int
zb_get(uint8_t reg, uint16_t *out)
{
	int e;

	lck_mtx_lock(&zb_lock);
	e = zb_get_locked(reg, out);
	lck_mtx_unlock(&zb_lock);
	return e;
}

static int
zb_get_locked(uint8_t reg, uint16_t *out)
{
	int e = zb_read16(reg, out);

	if (e != 0) {
		zb_failures++;
		zb_reset();
		e = zb_read16(reg, out);
		if (e != 0) {
			zb_failures++;
			zb_reset();
		}
	}
	return e;
}

static int zc_policy(int32_t temp_hundredths);
static int32_t zc_vbus_last = -1;      /* the port controller's VBUS at the last look: 1 on, 0 off, -1 unknown */

static void
zb_thread(__unused void *parameter, __unused wait_result_t result)
{
	delay_for_interval(30000, NSEC_PER_MSEC);
	zb_va = ml_io_map(ZB_I2C_PA, 4096);
	if (zb_va == 0) {
		snprintf(zb_last, sizeof(zb_last), "hsi2c_6 could not be mapped");
		return;
	}
	zb_saved[0] = zb_rd(ZB_CONF) & ~ZB_CONF_AUTO;
	for (unsigned i = 0; i < 7; i++) {
		zb_saved[1 + i] = zb_rd(ZB_TIMING_HS1 + 4 * i);
	}
	zb_trailing = zb_rd(ZB_TRAILIG_CTL);
	snprintf(zb_first, sizeof(zb_first), "CTL %#x FIFO_CTL %#x CONF %#x TRANS %#x INT %#x FS1-3 %#x %#x %#x SLA %#x USI_CON %#x OPT %#x",
	    zb_rd(ZB_CTL), zb_rd(ZB_FIFO_CTL), zb_rd(ZB_CONF), zb_rd(ZB_TRANS_STATUS), zb_rd(ZB_INT_STATUS),
	    zb_saved[4], zb_saved[5], zb_saved[6], zb_saved[7], zb_rd(ZB_USI_CON), zb_rd(ZB_USI_OPTION));
	printf("zbatt: hsi2c_6 as the bootloader left it: %s\n", zb_first);
	if (zb_rd(ZB_USI_CON) & 1) {
		zb_wr(ZB_USI_CON, zb_rd(ZB_USI_CON) & ~1u);    /* out of the USI's reset */
	}
	zb_reset();
	{
		size_t at = 0;

		for (unsigned r = 0; r < 0x100 && at + 8 < sizeof(zb_dump); r++) {
			uint16_t v = 0;

			if ((r & 15) == 0) {
				at += (size_t)snprintf(zb_dump + at, sizeof(zb_dump) - at, "%s%02x:", r ? "\n" : "", r);
			}
			if (zb_get((uint8_t)r, &v) == 0) {
				at += (size_t)snprintf(zb_dump + at, sizeof(zb_dump) - at, " %04x", v);
			} else {
				at += (size_t)snprintf(zb_dump + at, sizeof(zb_dump) - at, " ----");
			}
		}
	}

	for (unsigned tick = 0;; tick++) {
		uint16_t soc = 0, temp = 0, vcell = 0, cur = 0, avg = 0, full = 0, design = 0, mix = 0, av = 0;
		int e = zb_get(0x06, &soc);

		if (e == 0) e = zb_get(0x1a, &vcell);
		if (e == 0) e = zb_get(0x1c, &cur);
		if (e == 0) e = zb_get(0x1d, &avg);
		if (e == 0) e = zb_get(0x1b, &temp);
		if (e == 0) e = zb_get(0x0d, &mix);
		if (e == 0) e = zb_get(0x0e, &av);
		if (e == 0) e = zb_get(0x10, &full);
		if (e == 0) e = zb_get(0x18, &design);
		if (e != 0) {
			snprintf(zb_last, sizeof(zb_last), "read failed (%d: -1 timeout, -2 busy, -3 short, else INT bits) INT %#x TRANS %#x FIFO %#x; %llu reads %llu failures",
			    e, zb_rd(ZB_INT_STATUS), zb_rd(ZB_TRANS_STATUS), zb_rd(ZB_FIFO_STATUS), zb_reads, zb_failures);
			if (tick % 6 == 0) {
				printf("zbatt: %s\n", zb_last);
			}
		} else {
			struct hakios_battery_state b;
			int32_t current_ua = (int32_t)(int16_t)cur * 1562 / ZB_RSENSE_MOHM;   /* 1.5625 uV / Rsense, in uA */

			memset(&b, 0, sizeof(b));
			b.size = sizeof(b);
			/*
			 * AvSOC (0x0e), not RepSOC (0x06): side by side with the bootloader's fg-soc (12.94 %), RepSOC read 0.92 %,
			 * MixSOC 13.51 %, AvSOC 11.56 %. AvSOC is the filtered one (no jumps with load), and errs low.
			 */
			{
				/*
				 * What iOS is shown follows AvSOC, but steadily: on the battery it never goes up, on the charger never
				 * down, and it moves at most what the measured current can account for in 10 s (at least 0.02 %), so a
				 * gauge step or a load's sag is spread out instead of shown as several 1 % ticks in a row. Boot-arg
				 * zsmooth=0: AvSOC as it is.
				 */
				static int32_t shown = -1;
				static int smooth = -1;
				int32_t target = (int32_t)av * 100 / 256;
				int32_t step, vb = zc_vbus_last;

				if (smooth < 0 && !PE_parse_boot_argn("zsmooth", &smooth, sizeof(smooth))) {
					smooth = 1;
				}
				if (!smooth || shown < 0 || full == 0) {
					shown = target;
				} else {
					int32_t full_uah = (int32_t)full * 5000 / ZB_RSENSE_MOHM;
					int64_t ua = current_ua < 0 ? -(int64_t)current_ua : current_ua;
					/* hundredths of a percent the current moves in 10 s: uA * 10 s / 3600 / full uAh * 10000, twice over */
					step = (int32_t)(ua * 2 * 10 * 10000 / 3600 / (full_uah > 0 ? full_uah : 4500000));
					if (step < 2) step = 2;
					if (target < shown && vb != 1) {
						shown -= (shown - target) < step ? (shown - target) : step;
					} else if (target > shown && (vb == 1 || current_ua > 20000)) {
						shown += (target - shown) < step ? (target - shown) : step;
					}
				}
				b.percent_hundredths = shown;
			}
			b.voltage_uv = (int32_t)((uint32_t)vcell * 78125u / 1000u);
			b.current_ua = current_ua;
			b.temperature_hundredths = (int32_t)(int16_t)temp * 100 / 256;
			b.present = 1;
			b.external = current_ua > 20000;
			b.status = current_ua > 20000 ? 1 : 2;  /* POWER_SUPPLY_STATUS_CHARGING : DISCHARGING */
			b.full_uah = (int32_t)full * 5000 / ZB_RSENSE_MOHM;
			b.design_uah = (int32_t)design * 5000 / ZB_RSENSE_MOHM;
			b.charge_uah = (int32_t)((int64_t)b.full_uah * av / 25600);
			b.minutes_to_empty = b.minutes_to_full = -1;
			(void)avg;
			snprintf(zb_last, sizeof(zb_last), "%d.%02d%% %d mV %d mA %d.%02d C charge %d/%d mAh design %d mAh (raw rep %#x mix %#x av %#x v %#x i %#x avg %#x t %#x) %llu reads %llu failures %llu resets",
			    b.percent_hundredths / 100, b.percent_hundredths % 100, b.voltage_uv / 1000, current_ua / 1000,
			    b.temperature_hundredths / 100, (b.temperature_hundredths < 0 ? -b.temperature_hundredths : b.temperature_hundredths) % 100,
			    b.charge_uah / 1000, b.full_uah / 1000, b.design_uah / 1000, soc, mix, av, vcell, cur, avg, temp, zb_reads, zb_failures, zb_resets);
			if (tick % 12 == 0) {
				printf("zbatt: %s\n", zb_last);
			}
			{
				int vbus = zc_policy(b.temperature_hundredths);

				if (vbus >= 0) {
					b.external = vbus;      /* the port controller's VBUS, not a guess from the current */
				}
			}
			hakios_battery_report(&b);
		}
		delay_for_interval(10000, NSEC_PER_MSEC);
	}
}

static int
zb_sysctl SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	char text[540];

	snprintf(text, sizeof(text), "%s | at start: %s", zb_last, zb_first);
	return SYSCTL_OUT(req, text, strlen(text) + 1);
}

static int
zb_dump_sysctl SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	return SYSCTL_OUT(req, zb_dump, strlen(zb_dump) + 1);
}

SYSCTL_PROC(_kern_hakios, OID_AUTO, zbatt_dump, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_ANYBODY | CTLFLAG_LOCKED, NULL, 0,
    zb_dump_sysctl, "A", "the fuel gauge's registers 0x00..0xff, read once at the start");

/*
 * The MAX77779's charger (I2C 0x69 on the same bus as its gauge; registers from Google's bms module headers, by name):
 * CHG_INT 0xb0 .. CHG_CNFG_17 0xcd. kern.hakios.zchg shows them all (CHG_INT_OK 0xb6, CHG_DETAILS_00..02 0xb7..0xb9,
 * CHG_CNFG_00 0xbc: MODE [3:0], 5 = charger and buck on). kern.hakios.zchg_write: root, (reg << 8) | value, 0xb0..0xcd.
 */
#define ZC_CHARGER              0x69u
static int
zc_read(uint8_t reg, uint8_t *v)
{
	int e;

	if (zb_va == 0) {
		return ENXIO;
	}
	lck_mtx_lock(&zb_lock);
	e = zb_readn(ZC_CHARGER, reg, v, 1);
	if (e != 0) {
		zb_reset();
		e = zb_readn(ZC_CHARGER, reg, v, 1);
		if (e != 0) {
			zb_reset();
		}
	}
	lck_mtx_unlock(&zb_lock);
	return e;
}

static int
zc_write(uint8_t reg, uint8_t v)
{
	int e;

	if (zb_va == 0) {
		return ENXIO;
	}
	lck_mtx_lock(&zb_lock);
	e = zb_write8(ZC_CHARGER, reg, v);
	if (e != 0) {
		zb_reset();
	}
	lck_mtx_unlock(&zb_lock);
	return e;
}

static int
zc_sysctl SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	char out[512];
	int n = 0;

	for (unsigned r = 0xb0; r <= 0xcd; r++) {
		uint8_t v = 0;
		int e = zc_read((uint8_t)r, &v);

		if (e != 0) {
			n += snprintf(out + n, sizeof(out) - (size_t)n, "%02x:E%d ", r, e);
		} else {
			n += snprintf(out + n, sizeof(out) - (size_t)n, "%02x:%02x ", r, v);
		}
	}
	return SYSCTL_OUT(req, out, (size_t)n + 1);
}

/*
 * Charging by what the cable offers. The MAX77779's port controller (TCPCI, slave 0x25, product 0x7779) says what the source
 * advertises on CC (CC_STATUS 0x1d, as a sink: 1 default USB, 2 1.5 A, 3 3.0 A) and whether VBUS is there (POWER_STATUS 0x1e
 * bit 2). The input limit follows the advertisement (CHG_CNFG_09 0xc5 CHGIN_ILIM [6:0], 100 mA + 25 mA a step from 3: 0x13
 * 500 mA, 0x3b 1.5 A, 0x77 3.0 A); the battery's charge current (CHG_CNFG_02 0xbe CHGCC, 100 mA + 50 mA a step from 2) goes to
 * 2 A only between 10 and 40 C, else back to the bootloader's 0x1d (1.45 A). No USB PD: 5 V only. Boot-arg zcharge=0: left alone.
 */
#define ZC_TCPC                 0x25u
static char zc_state[160] = "not looked";
static uint8_t zc_ilim_set, zc_cc_set;

static int
zc_policy(int32_t temp_hundredths)
{
	static int enabled = -1;
	uint8_t st[2] = {}, ilim, cc, now_ilim = 0, now_cc = 0;
	int e, adv;

	if (enabled < 0) {
		uint32_t on = 1;

		PE_parse_boot_argn("zcharge", &on, sizeof(on));
		enabled = on != 0;
	}
	lck_mtx_lock(&zb_lock);
	e = zb_readn(ZC_TCPC, 0x1d, st, 2);
	if (e != 0) {
		zb_reset();
	}
	lck_mtx_unlock(&zb_lock);
	if (e != 0) {
		snprintf(zc_state, sizeof(zc_state), "port controller did not answer (%d)", e);
		return -1;
	}
	/* as a sink (ConnectResult bit 4 = Rd), the CC line that is connected says the source's current */
	adv = (st[0] & 3) > ((st[0] >> 2) & 3) ? (st[0] & 3) : ((st[0] >> 2) & 3);
	if (!(st[0] & 0x10) || !(st[1] & 0x04)) {
		adv = 0;
	}
	ilim = adv == 3 ? 0x77 : adv == 2 ? 0x3b : 0x13;
	/*
	 * 2 A between 10 and 40 C, 1 A to 43 C, 0.5 A to 45 C, then 0.1 A (heat: the cell's warm range, charged slower, not
	 * stopped -- 12-14: 0.1 A from 43 C, with the phone itself drawing 0.5-1 A, was a battery emptying on the charger: a
	 * battery at 43-46 C is where it sits in use); below 10 C the bootloader's 1.45 A
	 */
	cc = temp_hundredths > 4500 ? 0x02 : temp_hundredths > 4300 ? 0x0a : temp_hundredths > 4000 ? 0x14 :
	    temp_hundredths >= 1000 ? 0x28 : 0x1d;
	(void)zc_read(0xc5, &now_ilim);
	(void)zc_read(0xbe, &now_cc);
	if (enabled && adv != 0) {
		if ((now_ilim & 0x7f) != ilim) {
			(void)zc_write(0xc5, (uint8_t)((now_ilim & 0x80) | ilim));
			printf("zcharge: source advertises %s: input limit %#x -> %#x\n", adv == 3 ? "3.0 A" : adv == 2 ? "1.5 A" : "default USB",
			    now_ilim & 0x7f, ilim);
		}
		if (now_cc != cc) {
			(void)zc_write(0xbe, cc);
			printf("zcharge: battery %d.%02d C: charge current %#x -> %#x\n", temp_hundredths / 100, temp_hundredths % 100 < 0 ? 0 : temp_hundredths % 100, now_cc, cc);
		}
		zc_ilim_set = ilim;
		zc_cc_set = cc;
	}
	snprintf(zc_state, sizeof(zc_state), "CC_STATUS %#x POWER_STATUS %#x: %s, VBUS %s; input limit %#x, charge current %#x%s",
	    st[0], st[1], adv == 3 ? "3.0 A source" : adv == 2 ? "1.5 A source" : adv == 1 ? "default USB source" : "no source",
	    (st[1] & 4) ? "on" : "off", ilim, cc, enabled ? "" : " (zcharge=0: not applied)");
	/*
	 * A cable swapped between two looks (12-14: from a wall charger to the PC in under 10 s) leaves VBUS on at both, and the
	 * PC saw no device until a reboot. The port controller latches a change of its power status (TCPCI ALERT 0x10, bit 1,
	 * cleared by writing it): a change with VBUS on now is the cable back, however briefly it was out.
	 */
	{
		uint8_t alert[2] = {};
		bool changed = false;

		lck_mtx_lock(&zb_lock);
		if (zb_readn(ZC_TCPC, 0x10, alert, 2) == 0 && (alert[0] & 0x02)) {
			changed = true;
			(void)zb_write8(ZC_TCPC, 0x10, 0x02);
		}
		lck_mtx_unlock(&zb_lock);
		if (changed && zc_vbus_last == 1 && (st[1] & 4)) {
			printf("zcharge: the cable was out and back between two looks: USB started again\n");
			zu_replug = 1;
		}
	}
	if (zc_vbus_last == 0 && (st[1] & 4)) {
		zu_replug = 1;     /* the cable back: zu_thread starts the USB side again */
	}
	zc_vbus_last = (st[1] & 4) ? 1 : 0;
	return (st[1] & 4) ? 1 : 0;
}

static int
zcs_sysctl SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	return SYSCTL_OUT(req, zc_state, strlen(zc_state) + 1);
}

SYSCTL_PROC(_kern_hakios, OID_AUTO, zcharge, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_ANYBODY | CTLFLAG_LOCKED, NULL, 0,
    zcs_sysctl, "A", "what the cable offers and the charger's limits");

SYSCTL_PROC(_kern_hakios, OID_AUTO, zchg, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_ANYBODY | CTLFLAG_LOCKED, NULL, 0,
    zc_sysctl, "A", "the MAX77779 charger's registers 0xb0..0xcd (reg:value)");

/* kern.hakios.zi2c: root writes "SLAVE REG N" (hex, N <= 32) and reads back what that chip on hsi2c_6 answered (reads only) */
static char zi_last[200] = "nothing asked";

static int
zi_sysctl SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	if (req->newptr != USER_ADDR_NULL) {
		char in[32] = {};
		const char *p = in;
		unsigned long v[3] = { 0, 0, 1 };
		size_t len = req->newlen < sizeof(in) - 1 ? req->newlen : sizeof(in) - 1;
		uint8_t b[32];
		int e, n = 0;

		if ((e = SYSCTL_IN(req, in, len)) != 0) {
			return e;
		}
		if (proc_suser(current_proc()) != 0) {
			return EPERM;
		}
		for (int i = 0; i < 3 && *p; i++) {
			char *end;
			while (*p == ' ') {
				p++;
			}
			v[i] = strtoul(p, &end, 16);
			p = end;
		}
		if (v[0] > 0x7f || v[1] > 0xff || v[2] == 0 || v[2] > 32 || zb_va == 0) {
			return EINVAL;
		}
		lck_mtx_lock(&zb_lock);
		e = zb_readn((uint8_t)v[0], (uint8_t)v[1], b, (unsigned)v[2]);
		if (e != 0) {
			zb_reset();
		}
		lck_mtx_unlock(&zb_lock);
		n = snprintf(zi_last, sizeof(zi_last), "%02lx@%02lx:", v[0], v[1]);
		if (e != 0) {
			snprintf(zi_last + n, sizeof(zi_last) - (size_t)n, " error %d", e);
		} else {
			for (unsigned long i = 0; i < v[2] && n < (int)sizeof(zi_last) - 4; i++) {
				n += snprintf(zi_last + n, sizeof(zi_last) - (size_t)n, " %02x", b[i]);
			}
		}
		return 0;
	}
	return SYSCTL_OUT(req, zi_last, strlen(zi_last) + 1);
}

SYSCTL_PROC(_kern_hakios, OID_AUTO, zi2c, CTLTYPE_STRING | CTLFLAG_RW | CTLFLAG_ANYBODY | CTLFLAG_LOCKED, NULL, 0,
    zi_sysctl, "A", "root: \"SLAVE REG N\" reads N bytes of a chip on hsi2c_6");

static int
zc_write_sysctl SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	int value = 0, error = sysctl_handle_int(oidp, &value, 0, req);
	uint8_t reg, v, back = 0;
	int e;

	if (error != 0 || req->newptr == USER_ADDR_NULL) {
		return error;
	}
	if (proc_suser(current_proc()) != 0) {
		return EPERM;
	}
	reg = (uint8_t)(value >> 8);
	v = (uint8_t)value;
	if (reg < 0xb0 || reg > 0xcd) {
		return EINVAL;
	}
	e = zc_write(reg, v);
	(void)zc_read(reg, &back);
	printf("zchg: 0x%02x <- 0x%02x: %d, reads 0x%02x\n", reg, v, e, back);
	return e == 0 ? 0 : EIO;
}

SYSCTL_PROC(_kern_hakios, OID_AUTO, zchg_write, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_ANYBODY | CTLFLAG_LOCKED, NULL, 0,
    zc_write_sysctl, "I", "root: write the charger's register, (reg << 8) | value");

SYSCTL_PROC(_kern_hakios, OID_AUTO, zbatt, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_ANYBODY | CTLFLAG_LOCKED, NULL, 0,
    zb_sysctl, "A", "the MAX77779 fuel gauge on hsi2c_6: the last reading, and the controller as the bootloader left it");

void
hakios_zuma_battery_init(void)
{
	uint32_t enabled = 0;
	thread_t thread;

	if (!PE_parse_boot_argn("zbatt", &enabled, sizeof(enabled)) || enabled == 0) {
		return;
	}
	if (kernel_thread_start(zb_thread, NULL, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	}
}

#include "zuma_log.c"
