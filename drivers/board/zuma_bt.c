/*
 * The Pixel 9 Pro's (caiman, zumapro) Bluetooth: the Broadcom half of the BCM4390 combo chip, HCI in H4 on a UART of
 * its own, handed to iOS's bluetoothd through the chip-independent bridge (board/bt_host.c). Included by buttons.c,
 * beside zuma_touch.c. Boot-arg zbt=N (not bt=: the Qualcomm drivers read that one and would touch Qualcomm blocks):
 *   zbt=1  a look: the clock gates, the USI mode and the pins read and said, nothing written
 *   zbt=2  the chip switched on, the UART opened at 115200, HCI_Reset and Broadcom's Read_Chip_Id
 *   zbt=3  and its firmware (fw/BCM_200.hcd of the small image), then 4 000 000 baud, its version said
 *   zbt=4  and the controller given to bluetoothd
 *   zbt_cmu=0  the APM clock gates left as found (default: held on, as Android's kernel has them while the port is open)
 *   zbt_afc=0  no RTS/CTS: RTS held asserted by hand, bytes sent whatever the chip's RTS says (default 1)
 *   zbt_le=L   the latch enable's level after the pulse (0, the default, as traced on zuma; 1; 2: no pulse, left as found)
 *   zbt_wl=1   the Wi-Fi half's WL_REG_ON (gph3-4, pinctrl@13040000) raised before Bluetooth's (default: not touched)
 *   zbt_on_ms=MS  the wait after BT_REG_ON before the UART is opened (default 26)
 *   zbt_sweep=1  (with zbt=2) every way of driving the latch tried in turn, each with a power cycle and an HCI_Reset
 *
 * Where each fact comes from:
 *   - the wiring, the stock caiman MP overlay (dtbo, "goog,nitrous"): the UART is serial_18, serial@155D0000 (the APM
 *     block's USI1, its USI mode in syscon@154204E0 at offset 4); BT_REG_ON gpn8-0 and device wake gpn9-0
 *     (pinctrl@15060000, banks 0x20 apart); bt-ble-dbo-le gpp24-3 (pinctrl@10C40000, its fourth bank); host wake gpa5-6
 *     (not used here: the UART is polled);
 *   - the firmware and the order it goes in, the phone's own Bluetooth HAL configuration
 *     (vendor/etc/bluetooth/firmware_config.json): BCM_200.hcd; Update_Baudrate 0xfc18 to 4 000 000, the fast
 *     download 0xfe72, Download_Minidriver 0xfc2e and 50 ms, the records, Launch_RAM and 250 ms;
 *   - the UART's registers, Linux's samsung_tty.c (ULCON .. UFRACVAL, USI_CON/USI_OPTION of USI v2);
 *   - what is not in a public source and was traced on a zuma phone with Android's kernel (the Pixel 8a port's notes):
 *     BT_REG_ON reaches the chip through a latch whose enable (gpp24-3) is pulsed after each change; the UART's clock
 *     is 200 MHz; USI_OPTION 2, UFCON 0x111, UCON 0xf3c5, UMCON 0x30 (RTS/CTS); the APM CMU's gates of this USI.
 */

#include <pexpert/device_tree.h>

void board_bt_set_state(int state);        /* kern.hakios.bt_state (bt_wcn6750.c), read by BlueTool's stand-in */
extern const uint8_t *hakios_image_file(const char *dir, const char *name, uint64_t *size, int *disk_out);

#define ZB_CMU_APM_PHYS         0x15400000UL
#define ZB_CMU_GATE_IPCLK       0x20f4
#define ZB_CMU_GATE_PCLK        0x20f8
#define ZB_CMU_GATE_RSTNSYNC    0x2148
#define ZB_CMU_GATE_ON          0x00300000u     /* the gate's manual mode, held on */
#define ZB_SYSREG_APM_PHYS      0x15420000UL
#define ZB_SYSREG_USI_MODE      0x4e4
#define ZB_USI_MODE_UART        0x1
#define ZB_GPIO_ALIVE2_PHYS     0x15060000UL    /* gpn0 .. gpn9 */
#define ZB_GPN8                 0x100
#define ZB_GPN9                 0x120
#define ZB_GPIO_PERIC1_PHYS     0x10c40000UL    /* gpp19 gpp20 gpp21 gpp24 ... */
#define ZB_GPP24                0x060
#define ZB_GPIO_HSI1_PHYS       0x13040000UL    /* gph3 gph4 */
#define ZB_GPH3                 0x000
#define ZB_PIN_CON              0x0
#define ZB_PIN_DAT              0x4
#define ZB_PIN_PUD              0x8
#define ZB_UART_PHYS            0x155d0000UL
#define ZB_ULCON                0x00
#define ZB_UCON                 0x04
#define ZB_UFCON                0x08
#define ZB_UMCON                0x0c
#define ZB_UTRSTAT              0x10
#define ZB_UERSTAT              0x14
#define ZB_UFSTAT               0x18
#define ZB_UMSTAT               0x1c
#define ZB_UTXH                 0x20
#define ZB_URXH                 0x24
#define ZB_UBRDIV               0x28
#define ZB_UFRACVAL             0x2c
#define ZB_UINTP                0x30
#define ZB_UINTM                0x38
#define ZB_USI_CON              0xc4
#define ZB_USI_OPTION           0xc8
#define ZB_TX_EMPTY             (1u << 2)
#define ZB_RX_COUNT(v)          (((v) & 0xffu) + (((v) & 0x100u) ? 256u : 0u))
#define ZB_TX_FULL              (1u << 24)
#define ZB_CLOCK_HZ             200000000u

static vm_offset_t zb_cmu, zb_sysreg, zb_alive2, zb_peric1, zb_uart;
static int32_t zb_sweep = 0;
/* set by zuma_pcie.c (included after this file) once Wi-Fi's firmware runs: the BT firmware needs it (its coex CPU) */
static volatile int zb_wifi_up;
static int32_t zb_level, zb_use_cmu = 1, zb_afc = 1, zb_le = 0, zb_wl = 0, zb_on_ms = 26, zb_delay_s = 15;
static uint32_t zb_hz = ZB_CLOCK_HZ, zb_fw_rate = 115200;
static uint8_t zb_rx[1100];                     /* bytes of a packet not yet whole */
static unsigned zb_rx_have;
static uint64_t zb_packets_in, zb_packets_out, zb_dropped;

static inline uint32_t zb_rd(vm_offset_t a) { return *(volatile uint32_t *)a; }
static inline void zb_wr(vm_offset_t a, uint32_t v) { *(volatile uint32_t *)a = v; }

static uint64_t
zb_ms(void)
{
	uint64_t ns;

	absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
	return ns / NSEC_PER_MSEC;
}

/* a pin as a function (1: output), its pull, its level (-1: left) */
static void
zb_pin(vm_offset_t bank, unsigned pin, uint32_t function, int pud, int level)
{
	if (level >= 0) {
		zb_wr(bank + ZB_PIN_DAT, (zb_rd(bank + ZB_PIN_DAT) & ~(1u << pin)) | ((uint32_t)level << pin));
	}
	if (pud >= 0) {
		zb_wr(bank + ZB_PIN_PUD, (zb_rd(bank + ZB_PIN_PUD) & ~(0xfu << (4 * pin))) | ((uint32_t)pud << (4 * pin)));
	}
	zb_wr(bank + ZB_PIN_CON, (zb_rd(bank + ZB_PIN_CON) & ~(0xfu << (4 * pin))) | (function << (4 * pin)));
}

static void
zb_say_state(const char *when)
{
	printf("zbt: %s: APM gates ip %#x p %#x rst %#x; USI mode %#x; gpn8 con %#x dat %#x; gpn9 con %#x dat %#x; "
	    "gpp24 con %#x dat %#x\n", when, zb_rd(zb_cmu + ZB_CMU_GATE_IPCLK), zb_rd(zb_cmu + ZB_CMU_GATE_PCLK),
	    zb_rd(zb_cmu + ZB_CMU_GATE_RSTNSYNC), zb_rd(zb_sysreg + ZB_SYSREG_USI_MODE), zb_rd(zb_alive2 + ZB_GPN8 + ZB_PIN_CON),
	    zb_rd(zb_alive2 + ZB_GPN8 + ZB_PIN_DAT), zb_rd(zb_alive2 + ZB_GPN9 + ZB_PIN_CON), zb_rd(zb_alive2 + ZB_GPN9 + ZB_PIN_DAT),
	    zb_rd(zb_peric1 + ZB_GPP24 + ZB_PIN_CON), zb_rd(zb_peric1 + ZB_GPP24 + ZB_PIN_DAT));
}

static void
zb_say_uart(const char *when)
{
	printf("zbt: %s: ULCON %#x UCON %#x UFCON %#x UMCON %#x UTRSTAT %#x UERSTAT %#x UFSTAT %#x UMSTAT %#x UBRDIV %#x "
	    "UFRACVAL %#x USI_CON %#x USI_OPTION %#x\n", when, zb_rd(zb_uart + ZB_ULCON), zb_rd(zb_uart + ZB_UCON),
	    zb_rd(zb_uart + ZB_UFCON), zb_rd(zb_uart + ZB_UMCON), zb_rd(zb_uart + ZB_UTRSTAT), zb_rd(zb_uart + ZB_UERSTAT),
	    zb_rd(zb_uart + ZB_UFSTAT), zb_rd(zb_uart + ZB_UMSTAT), zb_rd(zb_uart + ZB_UBRDIV), zb_rd(zb_uart + ZB_UFRACVAL),
	    zb_rd(zb_uart + ZB_USI_CON), zb_rd(zb_uart + ZB_USI_OPTION));
}

/* BT_REG_ON, then the latch's enable pulsed so that the chip sees it */
static void
zb_power(int on)
{
	zb_pin(zb_alive2 + ZB_GPN8, 0, 1, 0, on);
	delay(20);
	if (zb_le == 2) {
		return;
	}
	zb_pin(zb_peric1 + ZB_GPP24, 3, 1, 0, 0);
	delay(10);
	zb_pin(zb_peric1 + ZB_GPP24, 3, 1, 0, 1);
	delay(10);
	zb_pin(zb_peric1 + ZB_GPP24, 3, 1, 0, zb_le ? 1 : 0);
}

/*
 * BT_REG_ON driven one of the ways the latch might want it: ORDER 0 the pin, then the enable pulsed (as traced on zuma);
 * 1 the enable raised, the pin, the enable lowered; 2 the enable held high throughout. WIDTH_US each step's length.
 */
static void
zb_power_way(int on, int order, uint32_t width_us)
{
	vm_offset_t le = zb_peric1 + ZB_GPP24;

	switch (order) {
	case 0:
		zb_pin(zb_alive2 + ZB_GPN8, 0, 1, 0, on);
		delay(width_us);
		zb_pin(le, 3, 1, 0, 0);
		delay(width_us);
		zb_pin(le, 3, 1, 0, 1);
		delay(width_us);
		zb_pin(le, 3, 1, 0, 0);
		break;
	case 1:
		zb_pin(le, 3, 1, 0, 1);
		delay(width_us);
		zb_pin(zb_alive2 + ZB_GPN8, 0, 1, 0, on);
		delay(width_us);
		zb_pin(le, 3, 1, 0, 0);
		break;
	default:
		zb_pin(le, 3, 1, 0, 1);
		delay(width_us);
		zb_pin(zb_alive2 + ZB_GPN8, 0, 1, 0, on);
		break;
	}
}

static void
zb_rate(uint32_t baud)
{
	uint32_t quot = (zb_hz + baud / 2) / baud;     /* in sixteenths of the divisor */

	for (int i = 0; i < 100 && !(zb_rd(zb_uart + ZB_UTRSTAT) & ZB_TX_EMPTY); i++) {
		delay_for_interval(1, NSEC_PER_MSEC);
	}
	zb_wr(zb_uart + ZB_UBRDIV, quot / 16 - 1);
	zb_wr(zb_uart + ZB_UFRACVAL, quot % 16);
}

static void
zb_uart_open(uint32_t baud)
{
	if (zb_use_cmu) {
		zb_wr(zb_cmu + ZB_CMU_GATE_PCLK, ZB_CMU_GATE_ON);
		zb_wr(zb_cmu + ZB_CMU_GATE_RSTNSYNC, ZB_CMU_GATE_ON);
		zb_wr(zb_cmu + ZB_CMU_GATE_IPCLK, ZB_CMU_GATE_ON);
		delay_for_interval(1, NSEC_PER_MSEC);
	}
	zb_wr(zb_sysreg + ZB_SYSREG_USI_MODE, ZB_USI_MODE_UART);
	zb_wr(zb_uart + ZB_USI_CON, 1);                 /* the USI held in reset, then let go */
	delay(10);
	zb_wr(zb_uart + ZB_USI_CON, 0);
	zb_wr(zb_uart + ZB_USI_OPTION, 2);
	zb_wr(zb_uart + ZB_UMCON, 0x20);
	zb_wr(zb_uart + ZB_UINTM, 0xf);                 /* polled: no interrupts */
	zb_wr(zb_uart + ZB_UFCON, 0x117);               /* the FIFOs on and emptied */
	delay_for_interval(1, NSEC_PER_MSEC);
	zb_wr(zb_uart + ZB_UFCON, 0x111);
	zb_wr(zb_uart + ZB_UCON, 0xf3c5);
	zb_wr(zb_uart + ZB_ULCON, 0x3);                 /* 8N1 */
	zb_rate(baud);
	zb_wr(zb_uart + ZB_UMCON, zb_afc ? 0x30 : 0x01);     /* RTS/CTS by the hardware, or RTS asserted by hand */
	zb_wr(zb_uart + ZB_UINTP, 0xf);
}

static bool
zb_send_bytes(const uint8_t *bytes, unsigned length)
{
	uint64_t t0 = zb_ms();

	for (unsigned i = 0; i < length; i++) {
		while (zb_rd(zb_uart + ZB_UFSTAT) & ZB_TX_FULL) {
			if (zb_ms() - t0 > 1000) {
				printf("zbt: the send FIFO stays full (UFSTAT %#x UMSTAT %#x): the chip holds CTS\n",
				    zb_rd(zb_uart + ZB_UFSTAT), zb_rd(zb_uart + ZB_UMSTAT));
				return false;
			}
		}
		zb_wr(zb_uart + ZB_UTXH, bytes[i]);
	}
	return true;
}

/* the whole length of the H4 packet ZB_RX begins: 0 while its header is not complete, ~0u for a type that is none */
static unsigned
zb_packet_length(void)
{
	if (zb_rx_have == 0) {
		return 0;
	}
	switch (zb_rx[0]) {
	case 0x04:              /* event: code, length */
		return zb_rx_have < 3 ? 0 : 3u + zb_rx[2];
	case 0x02:              /* ACL: handle (2), length (2) */
		return zb_rx_have < 5 ? 0 : 5u + (zb_rx[3] | (unsigned)zb_rx[4] << 8);
	case 0x03:              /* SCO: handle (2), length (1) */
		return zb_rx_have < 4 ? 0 : 4u + zb_rx[3];
	case 0x05:              /* ISO: handle (2), length (14 bits) */
		return zb_rx_have < 5 ? 0 : 5u + ((zb_rx[3] | (unsigned)zb_rx[4] << 8) & 0x3fffu);
	default:
		return ~0u;
	}
}

/*
 * One whole H4 packet from the chip into H4 (ROOM bytes), waiting WAIT_MS at most: its length, 0 when none is whole yet
 * (what came is kept for the next call), -1 for bytes that begin no packet or one too long (thrown away).
 */
static int
zb_receive(uint8_t *h4, unsigned room, unsigned wait_ms)
{
	uint64_t t0 = zb_ms();

	for (;;) {
		unsigned count = ZB_RX_COUNT(zb_rd(zb_uart + ZB_UFSTAT)), want;

		while (count-- > 0 && zb_rx_have < sizeof(zb_rx)) {
			zb_rx[zb_rx_have++] = (uint8_t)zb_rd(zb_uart + ZB_URXH);
			want = zb_packet_length();
			if (want != 0 && zb_rx_have >= want) {
				break;
			}
		}
		want = zb_packet_length();
		if (want == ~0u || want > sizeof(zb_rx) || want > room) {
			printf("zbt: %u bytes thrown away (first %#x, a packet of %u)\n", zb_rx_have, zb_rx[0], want);
			zb_rx_have = 0;
			zb_dropped++;
			return -1;
		}
		if (want != 0 && zb_rx_have >= want) {
			memcpy(h4, zb_rx, want);
			memmove(zb_rx, zb_rx + want, zb_rx_have - want);
			zb_rx_have -= want;
			zb_packets_in++;
			return (int)want;
		}
		if (zb_ms() - t0 >= wait_ms) {
			return 0;
		}
		if (ZB_RX_COUNT(zb_rd(zb_uart + ZB_UFSTAT)) == 0) {
			delay_for_interval(1, NSEC_PER_MSEC);
		}
	}
}

static int
zb_send(const uint8_t *h4, unsigned length)
{
	zb_packets_out++;
	return zb_send_bytes(h4, length) ? 0 : EIO;
}

/* a command, and its Command Complete (or Command Status) with status 0 within MS; other packets are said and dropped */
static bool
zb_command(const char *name, const uint8_t *command, unsigned length, unsigned ms, uint8_t *answer, unsigned *answer_length)
{
	uint8_t packet[300];
	uint64_t t0 = zb_ms();

	if (!zb_send_bytes(command, length)) {
		return false;
	}
	while (zb_ms() - t0 < ms) {
		int n = zb_receive(packet, sizeof(packet), (unsigned)(ms - (zb_ms() - t0)));

		if (n <= 0) {
			continue;
		}
		if (n >= 7 && packet[0] == 0x04 && packet[1] == 0x0e && packet[4] == command[1] && packet[5] == command[2]) {
			if (answer != NULL && answer_length != NULL) {
				*answer_length = (unsigned)n < *answer_length ? (unsigned)n : *answer_length;
				memcpy(answer, packet, *answer_length);
			}
			if (packet[6] != 0) {
				printf("zbt: %s: status %#x\n", name, packet[6]);
			}
			return packet[6] == 0;
		}
		if (n >= 7 && packet[0] == 0x04 && packet[1] == 0x0f && packet[5] == command[1] && packet[6] == command[2]) {
			printf("zbt: %s: command status %#x\n", name, packet[3]);
			return packet[3] == 0;
		}
		printf("zbt: %s: meanwhile a packet of %d bytes (%02x %02x %02x)\n", name, n, packet[0], packet[1], packet[2]);
	}
	printf("zbt: %s: no answer in %u ms (UFSTAT %#x UMSTAT %#x UERSTAT %#x)\n", name, ms, zb_rd(zb_uart + ZB_UFSTAT),
	    zb_rd(zb_uart + ZB_UMSTAT), zb_rd(zb_uart + ZB_UERSTAT));
	return false;
}

static void
zb_drain(unsigned ms)
{
	uint8_t packet[300];
	uint64_t t0 = zb_ms();
	unsigned n = 0;

	while (zb_ms() - t0 < ms) {
		int got = zb_receive(packet, sizeof(packet), 5);

		if (got > 0) {
			n++;
			printf("zbt: unasked: %d bytes %02x %02x %02x %02x %02x %02x %02x\n", got, packet[0], packet[1], packet[2],
			    got > 3 ? packet[3] : 0, got > 4 ? packet[4] : 0, got > 5 ? packet[5] : 0, got > 6 ? packet[6] : 0);
		}
	}
	zb_rx_have = 0;
	while (ZB_RX_COUNT(zb_rd(zb_uart + ZB_UFSTAT)) != 0) {
		(void)zb_rd(zb_uart + ZB_URXH);
	}
	if (n != 0) {
		printf("zbt: %u packets came by themselves\n", n);
	}
}

static const uint8_t zb_reset[] = { 0x01, 0x03, 0x0c, 0x00 };
static bool zb_command(const char *name, const uint8_t *command, unsigned length, unsigned ms, uint8_t *answer, unsigned *answer_length);

/* zbt_sweep=1: each way of driving the latch, the chip cycled off and on, then asked HCI_Reset; said line by line */
static void
zb_sweep_ways(void)
{
	static const uint32_t widths[] = { 10, 2000, 20000 };

	zb_uart_open(115200);
	for (int order = 0; order < 3; order++) {
		for (unsigned w = 0; w < sizeof(widths) / sizeof(widths[0]); w++) {
			unsigned cts = 0;
			bool answered;

			zb_pin(zb_alive2 + ZB_GPN9, 0, 1, 0, 0);
			zb_power_way(0, order, widths[w]);
			delay_for_interval(150, NSEC_PER_MSEC);
			zb_power_way(1, order, widths[w]);
			zb_pin(zb_alive2 + ZB_GPN9, 0, 1, 0, 1);
			for (int i = 0; i < 300; i++) {
				cts += zb_rd(zb_uart + ZB_UMSTAT) & 1u;
				delay_for_interval(1, NSEC_PER_MSEC);
			}
			zb_rx_have = 0;
			answered = zb_command("HCI_Reset (sweep)", zb_reset, sizeof(zb_reset), 500, NULL, NULL);
			printf("zbt: sweep order %d width %u us: CTS %u of 300 ms, gpp24 dat %#x, HCI_Reset %s\n", order, widths[w], cts,
			    zb_rd(zb_peric1 + ZB_GPP24 + ZB_PIN_DAT), answered ? "ANSWERED" : "silent");
			if (answered) {
				return;
			}
		}
	}
	zb_power_way(0, 0, 10);
}

/* the chip on, answering HCI_Reset at 115200 */
static bool
zb_power_on(void)
{
	static const uint8_t chip_id[] = { 0x01, 0x79, 0xfc, 0x00 };
	uint8_t answer[32];
	unsigned length = sizeof(answer);

	zb_say_state("before power-on");
	if (zb_wl) {
		vm_offset_t hsi1 = ml_io_map(ZB_GPIO_HSI1_PHYS, 0x1000);

		if (hsi1) {
			printf("zbt: gph3 con %#x dat %#x before WL_REG_ON\n", zb_rd(hsi1 + ZB_GPH3 + ZB_PIN_CON), zb_rd(hsi1 + ZB_GPH3 + ZB_PIN_DAT));
			zb_pin(hsi1 + ZB_GPH3, 4, 1, 0, 1);
			delay_for_interval(100, NSEC_PER_MSEC);
		}
	}
	zb_pin(zb_alive2 + ZB_GPN9, 0, 1, 0, 0);
	zb_power(0);
	delay_for_interval(43, NSEC_PER_MSEC);
	zb_power(1);
	zb_pin(zb_alive2 + ZB_GPN9, 0, 1, 0, 1);       /* device wake: kept awake, the UART is polled */
	delay_for_interval((uint64_t)zb_on_ms, NSEC_PER_MSEC);
	zb_uart_open(115200);
	{
		/* the chip's RTS (our CTS, UMSTAT bit 0) watched for half a second: given once its ROM runs */
		unsigned given = 0, changes = 0, last = zb_rd(zb_uart + ZB_UMSTAT) & 1u;

		for (int i = 0; i < 500; i++) {
			unsigned now = zb_rd(zb_uart + ZB_UMSTAT) & 1u;

			given += now;
			changes += now != last;
			last = now;
			delay_for_interval(1, NSEC_PER_MSEC);
		}
		printf("zbt: CTS given %u of 500 ms, %u changes; RX %u bytes\n", given, changes, ZB_RX_COUNT(zb_rd(zb_uart + ZB_UFSTAT)));
	}
	zb_say_state("after power-on");
	zb_say_uart("UART open");
	zb_drain(20);
	for (int i = 0; i < 3; i++) {
		if (zb_command("HCI_Reset", zb_reset, sizeof(zb_reset), 1000, NULL, NULL)) {
			break;
		}
		if (i == 2) {
			printf("zbt: the chip does not answer HCI_Reset at 115200 (zbt_hz=%u)\n", zb_hz);
			return false;
		}
	}
	if (zb_command("Read_Chip_Id", chip_id, sizeof(chip_id), 500, answer, &length) && length >= 8) {
		printf("zbt: chip id %u (the HAL's configuration is for 123)\n", answer[7]);
	}
	return true;
}

/* BCM_200.hcd loaded and running, the chip answering again */
static bool
zb_firmware(void)
{
	static const uint8_t rate[] = { 0x01, 0x18, 0xfc, 0x06, 0x00, 0x00, 0x00, 0x09, 0x3d, 0x00 };
	static const uint8_t fast[] = { 0x01, 0x72, 0xfe, 0x02, 0x00, 0x01 };
	static const uint8_t minidriver[] = { 0x01, 0x2e, 0xfc, 0x00 };
	uint8_t packet[300];
	uint64_t size = 0, at = 0, t0;
	unsigned records = 0;
	char name[32] = "BCM_200.hcd";
	unsigned events = 0, errors = 0, first_error = 0;
	const uint8_t *hcd;

	(void)PE_parse_boot_argn("zbt_fw", name, sizeof(name));
	hcd = hakios_image_file("fw", name, &size, NULL);
	if (hcd == NULL || size < 3) {
		printf("zbt: no fw/%s in the small image\n", name);
		return false;
	}
	printf("zbt: firmware %s, %llu bytes\n", name, size);
	if (!zb_command("Update_Baudrate 4000000", rate, sizeof(rate), 500, NULL, NULL)) {
		return false;
	}
	zb_rate(4000000);
	delay_for_interval(5, NSEC_PER_MSEC);
	if (!zb_command("fast download on", fast, sizeof(fast), 500, NULL, NULL)) {
		printf("zbt: (the download goes on without it)\n");
	}
	if (!zb_command("Download_Minidriver", minidriver, sizeof(minidriver), 500, NULL, NULL)) {
		return false;
	}
	delay_for_interval(50, NSEC_PER_MSEC);
	t0 = zb_ms();
	while (at + 3 <= size) {
		unsigned length = 3u + hcd[at + 2];
		uint8_t command[3 + 255 + 1];

		if (at + length > size) {
			printf("zbt: BCM_200.hcd ends inside a record (at %llu)\n", at);
			return false;
		}
		command[0] = 0x01;
		memcpy(command + 1, hcd + at, length);
		if (!zb_send_bytes(command, length + 1)) {
			printf("zbt: the download stopped at record %u\n", records);
			return false;
		}
		/* (what the chip says meanwhile is read away, so that its own sending never holds it back) */
		for (int got; (got = zb_receive(packet, sizeof(packet), 0)) > 0;) {
			events++;
			if (got >= 7 && packet[1] == 0x0e && packet[6] != 0) {
				if (errors++ == 0) {
					first_error = (unsigned)records << 16 | packet[6];
				}
			}
		}
		at += length;
		records++;
	}
	printf("zbt: %s: %u records sent in %llu ms, the last Launch_RAM; %u events meanwhile, %u with an error (first: record %u, "
	    "status %#x)\n", name, records, zb_ms() - t0, events, errors, first_error >> 16, first_error & 0xff);
	delay_for_interval(250, NSEC_PER_MSEC);
	{
		/*
		 * With Wi-Fi's firmware running (zpcie=9) the BT firmware comes up after Launch_RAM at 115200 baud, RTS/CTS on,
		 * and first sends a stream of vendor events (04 ff ..., ~250 bytes each): they are counted, the first few said
		 * in full; HCI_Reset is sent whenever the stream pauses, for 10 s.
		 */
		uint8_t packet[300];
		uint64_t t0 = zb_ms(), last_packet = zb_ms(), last_reset = 0;
		unsigned vendor = 0, other = 0, resets = 0;

		zb_wr(zb_uart + ZB_UMCON, 0x30);
		zb_pin(zb_alive2 + ZB_GPN9, 0, 1, 0, 1);
		zb_rate(115200);
		printf("zbt: after Launch_RAM: 115200 baud, RTS/CTS on, CTS %s\n", (zb_rd(zb_uart + ZB_UMSTAT) & 1u) ? "given" : "NOT given");
		while (zb_ms() - t0 < 10000) {
			int n = zb_receive(packet, sizeof(packet), 20);

			if (n > 0) {
				last_packet = zb_ms();
				if (n >= 7 && packet[0] == 0x04 && packet[1] == 0x0e && packet[4] == 0x03 && packet[5] == 0x0c) {
					printf("zbt: HCI_Reset answered (status %#x) %llu ms after the launch, after %u vendor events and %u others\n",
					    packet[6], zb_ms() - t0, vendor, other);
					if (packet[6] == 0) {
						zb_fw_rate = 115200;
						return true;
					}
					continue;
				}
				if (packet[0] == 0x04 && packet[1] == 0xff) {
					vendor++;
				} else {
					other++;
				}
				if (vendor + other <= 6 || (packet[0] == 0x04 && packet[1] != 0xff)) {
					char text[49];
					int k;

					for (k = 0; k < 48 && k + 3 < n; k++) {
						uint8_t c = packet[k + 3];
						text[k] = (c >= 32 && c < 127) ? (char)c : '.';
					}
					text[k] = 0;
					printf("zbt: +%llu ms: %d bytes %02x %02x %02x | %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x | %s\n",
					    zb_ms() - t0, n, packet[0], packet[1], packet[2], packet[3], packet[4], packet[5], packet[6], packet[7],
					    packet[8], packet[9], packet[10], packet[11], packet[12], packet[13], packet[14], text);
				}
				continue;
			}
			/* a pause of 100 ms in the stream, the last reset 500 ms ago at least: HCI_Reset */
			if (zb_ms() - last_packet >= 100 && zb_ms() - last_reset >= 500) {
				last_reset = zb_ms();
				resets++;
				(void)zb_send_bytes(zb_reset, sizeof(zb_reset));
			}
		}
		printf("zbt: no HCI_Reset answer in 10 s at 115200: %u vendor events, %u others, %u resets sent; CTS %s, UERSTAT %#x\n",
		    vendor, other, resets, (zb_rd(zb_uart + ZB_UMSTAT) & 1u) ? "given" : "NOT given", zb_rd(zb_uart + ZB_UERSTAT));
		zb_wr(zb_uart + ZB_UMCON, zb_afc ? 0x30 : 0x01);
	}
	return false;
}

/* the rate the host talks at, the address, and what the firmware says it is */
static bool
zb_ready(void)
{
	static const uint8_t rate[] = { 0x01, 0x18, 0xfc, 0x06, 0x00, 0x00, 0x00, 0x09, 0x3d, 0x00 };
	static const uint8_t version[] = { 0x01, 0x01, 0x10, 0x00 };
	uint8_t address_command[10] = { 0x01, 0x01, 0xfc, 0x06 }, answer[32];
	unsigned length = sizeof(answer), size = 0;
	const void *value = NULL;
	DTEntry chosen;

	if (zb_fw_rate != 4000000) {
		if (!zb_command("Update_Baudrate 4000000 (the host's)", rate, sizeof(rate), 500, NULL, NULL)) {
			return false;
		}
		zb_rate(4000000);
		delay_for_interval(5, NSEC_PER_MSEC);
	}
	if (!zb_command("Read_Local_Version", version, sizeof(version), 500, answer, &length) || length < 15) {
		return false;
	}
	printf("zbt: the firmware runs: HCI %u revision %#x, LMP %u subversion %#x, manufacturer %u\n", answer[7],
	    answer[8] | answer[9] << 8, answer[10], answer[13] | answer[14] << 8, answer[11] | answer[12] << 8);
	/* the address bluetoothd is told (the registry's local-mac-address) is the controller's own too: Write_BD_ADDR,
	 * least significant byte first */
	if (SecureDTLookupEntry(NULL, "/chosen", &chosen) == kSuccess &&
	    SecureDTGetProperty(chosen, "mac-address-bluetooth0", &value, &size) == kSuccess && size >= 6) {
		const uint8_t *address = value;

		for (int i = 0; i < 6; i++) {
			address_command[4 + i] = address[5 - i];
		}
		(void)zb_command("Write_BD_ADDR", address_command, sizeof(address_command), 500, NULL, NULL);
	} else {
		printf("zbt: no /chosen mac-address-bluetooth0: the chip keeps its own address\n");
	}
	return true;
}

static const struct board_bt_controller zb_controller = {
	.name = "BCM4390 (caiman)",
	.send = zb_send,
	.receive = zb_receive,
	.kick = NULL,
};

static void
zb_thread(__unused void *arg, __unused wait_result_t result)
{
	delay_for_interval((uint32_t)zb_delay_s, NSEC_PER_SEC);    /* the system up first (zbt_delay=S; after Wi-Fi's firmware when that runs) */
	{
		int32_t zpcie = 0;

		/* with Wi-Fi's firmware started by zuma_pcie.c (zpcie=9): after it, a minute at most */
		if (PE_parse_boot_argn("zpcie", &zpcie, sizeof(zpcie)) && zpcie >= 9) {
			for (int i = 0; i < 600 && !zb_wifi_up; i++) {
				delay_for_interval(100, NSEC_PER_MSEC);
			}
			printf("zbt: Wi-Fi's firmware %s\n", zb_wifi_up ? "runs: the BT firmware now" : "NOT up after a minute: going on");
		}
	}
	if (zb_level == 1) {
		zb_say_state("as found (zbt=1, nothing written)");
		return;
	}
	if (zb_sweep) {
		zb_say_state("before the sweep");
		zb_sweep_ways();
		return;
	}
	if (zb_level >= 4) {
		board_bt_set_state(1);
	}
	if (!zb_power_on()) {
		zb_power(0);
		board_bt_set_state(-1);
		return;
	}
	if (zb_level >= 3 && !zb_firmware()) {
		printf("zbt: the firmware did NOT start; the chip switched off\n");
		zb_power(0);
		board_bt_set_state(-1);
		return;
	}
	if (zb_level >= 3 && !zb_ready()) {
		printf("zbt: no answer at 4000000 after the firmware; the chip switched off\n");
		zb_power(0);
		board_bt_set_state(-1);
		return;
	}
	if (zb_level >= 4) {
		int error = board_bt_start(&zb_controller);

		printf("zbt: given to bluetoothd: %d\n", error);
		if (error != 0) {
			zb_power(0);
		}
		board_bt_set_state(error == 0 ? 2 : -1);
		return;
	}
	printf("zbt: done at level %d\n", zb_level);
}

void hakios_zuma_bt_init(void);

void
hakios_zuma_bt_init(void)
{
	thread_t thread;

	if (!PE_parse_boot_argn("zbt", &zb_level, sizeof(zb_level)) || zb_level <= 0) {
		return;
	}
	(void)PE_parse_boot_argn("zbt_cmu", &zb_use_cmu, sizeof(zb_use_cmu));
	(void)PE_parse_boot_argn("zbt_hz", &zb_hz, sizeof(zb_hz));
	(void)PE_parse_boot_argn("zbt_afc", &zb_afc, sizeof(zb_afc));
	(void)PE_parse_boot_argn("zbt_sweep", &zb_sweep, sizeof(zb_sweep));
	(void)PE_parse_boot_argn("zbt_le", &zb_le, sizeof(zb_le));
	(void)PE_parse_boot_argn("zbt_wl", &zb_wl, sizeof(zb_wl));
	(void)PE_parse_boot_argn("zbt_on_ms", &zb_on_ms, sizeof(zb_on_ms));
	(void)PE_parse_boot_argn("zbt_delay", &zb_delay_s, sizeof(zb_delay_s));
	zb_cmu = ml_io_map(ZB_CMU_APM_PHYS, 0x4000);
	zb_sysreg = ml_io_map(ZB_SYSREG_APM_PHYS, 0x1000);
	zb_alive2 = ml_io_map(ZB_GPIO_ALIVE2_PHYS, 0x1000);
	zb_peric1 = ml_io_map(ZB_GPIO_PERIC1_PHYS, 0x1000);
	zb_uart = ml_io_map(ZB_UART_PHYS, 0x1000);
	if (!zb_cmu || !zb_sysreg || !zb_alive2 || !zb_peric1 || !zb_uart) {
		printf("zbt: a block could not be mapped: no Bluetooth\n");
		return;
	}
	printf("zbt: Bluetooth (BCM4390 on serial@155D0000), zbt=%d\n", zb_level);
	if (kernel_thread_start(zb_thread, NULL, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	}
}
