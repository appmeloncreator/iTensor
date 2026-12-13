#include <sys/errno.h>
/*
 * The Pixel 9 Pro's (caiman, zumapro) touch screen: a Synaptics S3908 on the SPI controller at 0x111d0000 (USI2 of
 * HSI0), as a source of touches for /dev/hakios-touch. Boot-arg touch_zuma=1 (with touchscreen=1). Included by
 * drivers.c (one file, no build list of its own).
 *
 * Two halves, each from a place where it was seen to work or written to a public spec:
 *   the bus: the Pixel 8a port's (Martinvlba/hakios-devices-akita, hakios.akita_touch.c; zuma, the same CMU_HSI0
 *       and USI2 at the same addresses, its touch works): the USI2 clock from the crystal through its mux, divider 1,
 *       its four gates held on (the bootloader leaves them to the hardware and the mux on a parent that is stopped:
 *       caiman-xnu's three probes timed out on exactly that), sysreg_hsi0's USI mode SPI, USI_CON out of reset,
 *       and the s3c64xx controller polled, 8-bit, mode 0, chip select by hand. Its check that the controller keeps a
 *       written value (it does only with its clock running) is said in the log.
 *   the chip: caiman-xnu's patch 0102 (tegu_touch_zuma.c, never run past the bus): TouchComm as Synaptics' public
 *       synaptics_tcm driver speaks it -- a message {0xa5, code, length LE16}, then its payload as a "continued read"
 *       {0xa5, 0x03, payload, 0x5a}; a command {code, length LE16, payload}; touch reports (0x11) decoded with the
 *       chip's own report configuration (command 0x25), else with the Pixel 7 Pro S3908's fixed layout. A chip that
 *       answers its payload with the header again (TouchComm 2) is read that way from then on.
 *
 * Wiring (the stock caiman MP overlay, as 0102 has it): attention gpn0-0 (pinctrl@15060000, DAT +4), active low;
 * reset gpp1-1 (pinctrl@10840000, bank 1: CON +0x20, DAT +0x24), active low. The chip's supplies (S2MPG14 LDO25M,
 * LDO4M) are behind ACPM, which this kernel does not drive on caiman: touch works if the bootloader left them on.
 *
 * Every step says what it found ("touch:" lines), and the driver gives up quietly on the first that fails: nothing
 * it touches is shared with what the phone needs to run. Boot-args: touch_flip= (1 mirror x, 2 mirror y, 4 swap).
 */

#define ZT_SPI_PHYS             0x111d0000UL
#define ZT_CMU_PHYS             0x11001000UL    /* CMU_HSI0 + 0x1000 */
#define ZT_CMU_MUX_USI2         0x01c
#define ZT_CMU_DIV_USI2         0x81c
#define ZT_CMU_GATE_RSTNSYNC    0x10bc
#define ZT_CMU_GATE_IPCLK       0x10fc
#define ZT_CMU_GATE_PCLK        0x1100
#define ZT_CMU_GATE_USI2        0x1120
#define ZT_CMU_GATE_ON          0x00300000u
#define ZT_SYSREG_PHYS          0x11021000UL
#define ZT_SYSREG_USI2_MODE     0x01c
#define ZT_PIN_ATTN_PHYS        0x15060000UL    /* gpn0: DAT +4, bit 0 */
#define ZT_PIN_RESET_PHYS       0x10840000UL    /* gpp1: CON +0x20, DAT +0x24, bit 1 */

#define ZT_CH_CFG       0x00
#define ZT_MODE_CFG     0x08
#define ZT_CS_REG       0x0c
#define ZT_INT_EN       0x10
#define ZT_STATUS       0x14
#define ZT_TX_DATA      0x18
#define ZT_RX_DATA      0x1c
#define ZT_PACKET_CNT   0x20
#define ZT_PENDING_CLR  0x24
#define ZT_SWAP_CFG     0x28
#define ZT_USI_CON      0xc4
#define ZT_USI_OPTION   0xc8
#define ZT_CH_TX        (1u << 0)
#define ZT_CH_RX        (1u << 1)
#define ZT_CH_SW_RST    (1u << 5)
#define ZT_CS_INACTIVE  (1u << 0)
#define ZT_PACKET_EN    (1u << 16)
#define ZT_RX_LVL(s)    (((s) >> 15) & 0x7f)
#define ZT_INFLIGHT     32

#define TCM_MARKER      0xa5
#define TCM_OK          0x01
#define TCM_CONTINUED   0x03
#define TCM_IDENTIFY    0x10
#define TCM_TOUCH       0x11
#define TCM_CMD_IDENTIFY        0x02
#define TCM_CMD_DISABLE_REPORT  0x06
/* Google's syna_gtd (the Pixel 9's driver): bus turnaround before a read that follows, header retries */
#define ZT_TAT_US               200
#define ZT_HEAD_TRIES           10
#define TCM_CMD_RUN_APP         0x14
#define TCM_CMD_APP_INFO        0x20
#define TCM_CMD_REPORT_CONFIG   0x25

#define ZT_SLOTS        10
#define ZT_MSG_MAX      512

static vm_offset_t zt_spi, zt_cmu, zt_sysreg, zt_attn, zt_reset;
static uint32_t zt_proto = 1, zt_max_x, zt_max_y, zt_objects = ZT_SLOTS, zt_flip;
static uint8_t zt_cfg[256], zt_msg[ZT_MSG_MAX + 8], zt_buf[ZT_MSG_MAX];
static uint32_t zt_cfg_len, zt_timeouts;
static uint8_t zt_body_raw[8], zt_body_seen;

/* what the bring-up found, for the summary held on the screen (touch_hold=, seconds; 15 by default) */
static struct {
	const char *result;
	uint32_t gates_before[4], clocked, attn_before, attn_after, reset_con, head[4], head_ok, first_code;
	int first_len, info_len, cfg_len;
	char part[17];
} zt_summary = { .result = "not started" };
static bool zt_ready;
static struct { const char *what; uint32_t l4, l25, a4, a25; } zt_pw = { "not tried" };

static struct zt_slot {
	bool down;
	uint32_t x, y;
} zt_cur[ZT_SLOTS], zt_prev[ZT_SLOTS];

static inline uint32_t zt_rd(vm_offset_t a) { return *(volatile uint32_t *)a; }
static inline void zt_wr(vm_offset_t a, uint32_t v) { *(volatile uint32_t *)a = v; }

static void
zt_sleep_ms(uint32_t ms)
{
	delay_for_interval(ms, NSEC_PER_MSEC);
}

static uint64_t
zt_us(void)
{
	uint64_t ns;

	absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
	return ns / 1000;
}

static bool
zt_attn_low(void)
{
	return ((zt_rd(zt_attn + 4) >> 0) & 1) == 0;
}


/*
 * ---- the touch chip's supplies, through ACPM (Google's power firmware on the APM) ----
 *
 * The client is the Pixel 8a port's (hakios.akita_acpm.c, which reads the S2MPG14's clock with it on zuma; zumapro's
 * acpm_ipc has the same mailbox 0x15110000, SRAM 0x15700000 and initdata 0xa000), the requests its U-Boot's
 * $hakios_touch: PMIC IPC channel 2, the S2MPG14 (bus 0, type 1), LDO4M's control 0x2e and LDO25M's 0x43, bit 7 on.
 * Here both are read first, and only an answer that is a PMIC's (return 0) has its "on" bit set; the voltage the
 * bootloader left is kept (akita also sets LDO4M to 3.0 V: not done here).
 */
#define ZT_ACPM_MBOX            0x15110000UL
#define ZT_ACPM_SRAM            0x15700000UL
#define ZT_ACPM_SRAM_SIZE       0x58000UL
#define ZT_ACPM_INITDATA        0xa000
#define ZT_SHMEM_CHANS          0x08
#define ZT_SHMEM_NUM_CHANS      0x18
#define ZT_CHAN_RX_REAR         0x10
#define ZT_CHAN_RX_FRONT        0x14
#define ZT_CHAN_RX_BASE         0x18
#define ZT_CHAN_TX_REAR         0x28
#define ZT_CHAN_TX_FRONT        0x2c
#define ZT_CHAN_TX_BASE         0x30
#define ZT_CHAN_QLEN            0x34
#define ZT_CHAN_MLEN            0x38
#define ZT_CHAN_SIZE            0x48
#define ZT_SEQ_SHIFT            16
#define ZT_SEQ_MASK             (0x3fu << ZT_SEQ_SHIFT)
#define ZT_PMIC_IPC             2
#define ZT_PMIC_TYPE            1
#define ZT_PMIC_READ            0
#define ZT_PMIC_UPDATE          2
#define ZT_LDO4M_CTRL           0x2e
#define ZT_LDO25M_CTRL          0x43

static vm_offset_t zt_sram, zt_mbox;
static uint32_t zt_seq;

static bool
zt_in_sram(uint32_t off, uint32_t size)
{
	return off < ZT_ACPM_SRAM_SIZE && size <= ZT_ACPM_SRAM_SIZE - off;
}

static int
zt_acpm_xfer(unsigned channel, uint32_t cmd[4])
{
	vm_offset_t head, ch, tx_base, rx_base;
	uint32_t n, qlen, mlen, front, next, rear, rfront, mine;

	if (!zt_sram) {
		zt_sram = ml_io_map(ZT_ACPM_SRAM, ZT_ACPM_SRAM_SIZE);
		zt_mbox = ml_io_map(ZT_ACPM_MBOX, 0x1000);
	}
	if (!zt_sram || !zt_mbox) {
		return ENXIO;
	}
	head = zt_sram + ZT_ACPM_INITDATA;
	n = zt_rd(head + ZT_SHMEM_NUM_CHANS);
	if (channel >= n || n > 64 || !zt_in_sram(zt_rd(head + ZT_SHMEM_CHANS) + channel * ZT_CHAN_SIZE, ZT_CHAN_SIZE)) {
		return EINVAL;
	}
	ch = zt_sram + zt_rd(head + ZT_SHMEM_CHANS) + channel * ZT_CHAN_SIZE;
	qlen = zt_rd(ch + ZT_CHAN_QLEN);
	mlen = zt_rd(ch + ZT_CHAN_MLEN);
	if (qlen == 0 || qlen > 1024 || mlen < 16 || mlen > 256 || !zt_in_sram(zt_rd(ch + ZT_CHAN_RX_BASE), qlen * mlen) ||
	    !zt_in_sram(zt_rd(ch + ZT_CHAN_TX_BASE), qlen * mlen)) {
		return EDOM;
	}
	tx_base = zt_sram + zt_rd(ch + ZT_CHAN_RX_BASE);
	rx_base = zt_sram + zt_rd(ch + ZT_CHAN_TX_BASE);
	zt_wr(zt_sram + zt_rd(ch + ZT_CHAN_TX_REAR), zt_rd(zt_sram + zt_rd(ch + ZT_CHAN_TX_FRONT)));
	zt_seq = zt_seq % 63 + 1;
	mine = zt_seq;
	cmd[0] = (cmd[0] & ~ZT_SEQ_MASK) | (mine << ZT_SEQ_SHIFT);
	front = zt_rd(zt_sram + zt_rd(ch + ZT_CHAN_RX_FRONT)) % qlen;
	next = (front + 1) % qlen;
	for (unsigned waited = 0; zt_rd(zt_sram + zt_rd(ch + ZT_CHAN_RX_REAR)) == next; waited += 20) {
		if (waited > 100000) {
			return EBUSY;
		}
		delay(20);
	}
	for (unsigned i = 0; i < 4; i++) {
		zt_wr(tx_base + mlen * front + 4 * i, cmd[i]);
	}
	__builtin_arm_dsb(0xf);
	zt_wr(zt_sram + zt_rd(ch + ZT_CHAN_RX_FRONT), next);
	__builtin_arm_dsb(0xf);
	zt_wr(zt_mbox + 0x40, 1u << channel);
	for (unsigned waited = 0;; waited += 20) {
		rear = zt_rd(zt_sram + zt_rd(ch + ZT_CHAN_TX_REAR)) % qlen;
		rfront = zt_rd(zt_sram + zt_rd(ch + ZT_CHAN_TX_FRONT)) % qlen;
		while (rear != rfront) {
			vm_offset_t m = rx_base + mlen * rear;

			rear = (rear + 1) % qlen;
			if (((zt_rd(m) & ZT_SEQ_MASK) >> ZT_SEQ_SHIFT) == mine) {
				for (unsigned i = 0; i < 4; i++) {
					cmd[i] = zt_rd(m + 4 * i);
				}
				zt_wr(zt_sram + zt_rd(ch + ZT_CHAN_TX_REAR), rear);
				return 0;
			}
		}
		zt_wr(zt_sram + zt_rd(ch + ZT_CHAN_TX_REAR), rear);
		if (waited > 100000) {
			return ETIMEDOUT;
		}
		delay(20);
	}
}

int akita_acpm_xfer(unsigned channel, uint32_t cmd[4]);
void hakios_zuma_touch_boost(void);

/* the GPU's bring-up (zuma_mali.c) asks ACPM through this client too */
int
akita_acpm_xfer(unsigned channel, uint32_t cmd[4])
{
	return zt_acpm_xfer(channel, cmd);
}

/* one S2MPG14 register through ACPM: read (mask 0) or update; true when the PMIC answered 0 */
static bool
zt_pmic(uint8_t func, uint8_t reg, uint8_t value, uint8_t mask, uint8_t *out)
{
	uint32_t cmd[4] = { 0u << 12 | ZT_PMIC_TYPE << 8 | reg, func | (uint32_t)value << 8 | (uint32_t)mask << 16, 0, 0 };

	if (zt_acpm_xfer(ZT_PMIC_IPC, cmd) != 0 || (cmd[1] >> 24) != 0) {
		return false;
	}
	if (out) {
		*out = (uint8_t)(cmd[1] >> 8);
	}
	return true;
}

static void
zt_power_on(void)
{
	uint8_t l4 = 0, l25 = 0, a4 = 0, a25 = 0;

	if (!zt_pmic(ZT_PMIC_READ, ZT_LDO4M_CTRL, 0, 0, &l4) || !zt_pmic(ZT_PMIC_READ, ZT_LDO25M_CTRL, 0, 0, &l25)) {
		printf("touch: the power firmware did not answer a read of the PMIC: supplies left as they are\n");
		zt_pw.what = "PMIC read FAILED (left alone)";
		return;
	}
	if ((l4 & 0x80) && (l25 & 0x80)) {
		printf("touch: supplies on already (LDO4M %#x, LDO25M %#x)\n", l4, l25);
		zt_pw.what = "on already";
		zt_pw.l4 = zt_pw.a4 = l4;
		zt_pw.l25 = zt_pw.a25 = l25;
		return;
	}
	(void)zt_pmic(ZT_PMIC_UPDATE, ZT_LDO4M_CTRL, 0x80, 0x80, NULL);
	(void)zt_pmic(ZT_PMIC_UPDATE, ZT_LDO25M_CTRL, 0x80, 0x80, NULL);
	zt_sleep_ms(20);
	(void)zt_pmic(ZT_PMIC_READ, ZT_LDO4M_CTRL, 0, 0, &a4);
	(void)zt_pmic(ZT_PMIC_READ, ZT_LDO25M_CTRL, 0, 0, &a25);
	zt_pw.what = "switched on";
	zt_pw.l4 = l4;
	zt_pw.a4 = a4;
	zt_pw.l25 = l25;
	zt_pw.a25 = a25;
	printf("touch: supplies switched on: LDO4M %#x -> %#x, LDO25M %#x -> %#x\n", l4, a4, l25, a25);
}

/* ---- the bus (the Pixel 8a port's) ---- */

static bool
zt_spi_init(void)
{
	uint32_t v, g[4];

	g[0] = zt_rd(zt_cmu + ZT_CMU_GATE_PCLK);
	g[1] = zt_rd(zt_cmu + ZT_CMU_GATE_RSTNSYNC);
	g[2] = zt_rd(zt_cmu + ZT_CMU_GATE_USI2);
	g[3] = zt_rd(zt_cmu + ZT_CMU_GATE_IPCLK);
	memcpy(zt_summary.gates_before, g, sizeof(g));
	zt_wr(zt_cmu + ZT_CMU_GATE_PCLK, ZT_CMU_GATE_ON);
	zt_wr(zt_cmu + ZT_CMU_GATE_RSTNSYNC, ZT_CMU_GATE_ON);
	zt_wr(zt_cmu + ZT_CMU_GATE_USI2, ZT_CMU_GATE_ON);
	zt_wr(zt_cmu + ZT_CMU_MUX_USI2, 1);
	zt_wr(zt_cmu + ZT_CMU_DIV_USI2, 0);
	zt_wr(zt_cmu + ZT_CMU_GATE_IPCLK, ZT_CMU_GATE_ON);
	printf("touch: USI2 clock: gates %#x %#x %#x %#x -> on, mux %#x div %#x\n", g[0], g[1], g[2], g[3],
	    zt_rd(zt_cmu + ZT_CMU_MUX_USI2), zt_rd(zt_cmu + ZT_CMU_DIV_USI2));

	zt_wr(zt_sysreg + ZT_SYSREG_USI2_MODE, 2);     /* SPI */
	zt_wr(zt_spi + ZT_USI_CON, zt_rd(zt_spi + ZT_USI_CON) & ~1u);
	delay_for_interval(10, NSEC_PER_USEC);
	v = zt_rd(zt_spi + ZT_USI_OPTION);
	zt_wr(zt_spi + ZT_USI_OPTION, (v & ~(1u << 2)) | (1u << 1));    /* CLKREQ on, CLKSTOP off */

	zt_wr(zt_spi + ZT_CH_CFG, ZT_CH_SW_RST);
	delay_for_interval(10, NSEC_PER_USEC);
	zt_wr(zt_spi + ZT_CH_CFG, 0);
	zt_wr(zt_spi + ZT_MODE_CFG, 0);
	zt_wr(zt_spi + ZT_CS_REG, ZT_CS_INACTIVE);
	zt_wr(zt_spi + ZT_INT_EN, 0);
	zt_wr(zt_spi + ZT_SWAP_CFG, 0);
	zt_wr(zt_spi + ZT_PENDING_CLR, 0x1f);
	zt_wr(zt_spi + ZT_PENDING_CLR, 0);
	/* the controller keeps what is written only with its bus clock running */
	zt_wr(zt_spi + ZT_MODE_CFG, 0x55u << 5);
	v = zt_rd(zt_spi + ZT_MODE_CFG);
	zt_wr(zt_spi + ZT_MODE_CFG, 0);
	printf("touch: SPI controller %s (USI mode %#x, USI_CON %#x)\n", v == 0x55u << 5 ? "clocked: it keeps what is written" :
	    "NOT clocked: it keeps nothing", zt_rd(zt_sysreg + ZT_SYSREG_USI2_MODE), zt_rd(zt_spi + ZT_USI_CON));
	zt_summary.clocked = v == 0x55u << 5;
	return v == 0x55u << 5;
}

static bool
zt_xfer(const uint8_t *tx, uint8_t *rx, uint32_t n)
{
	uint32_t sent = 0, got = 0;
	uint64_t start = zt_us();

	zt_wr(zt_spi + ZT_CH_CFG, ZT_CH_SW_RST);
	zt_wr(zt_spi + ZT_CH_CFG, 0);
	zt_wr(zt_spi + ZT_PACKET_CNT, (n & 0xffff) | ZT_PACKET_EN);
	zt_wr(zt_spi + ZT_CH_CFG, ZT_CH_TX | ZT_CH_RX);
	zt_wr(zt_spi + ZT_CS_REG, 0);
	while (got < n) {
		while (sent < n && sent - got < ZT_INFLIGHT) {
			zt_wr(zt_spi + ZT_TX_DATA, tx ? tx[sent] : 0xff);
			sent++;
		}
		for (uint32_t k = ZT_RX_LVL(zt_rd(zt_spi + ZT_STATUS)); k > 0 && got < n; k--) {
			uint8_t b = (uint8_t)zt_rd(zt_spi + ZT_RX_DATA);

			if (rx) {
				rx[got] = b;
			}
			got++;
		}
		if (zt_us() - start > 20000) {
			break;
		}
	}
	zt_wr(zt_spi + ZT_CS_REG, ZT_CS_INACTIVE);
	zt_wr(zt_spi + ZT_CH_CFG, 0);
	zt_wr(zt_spi + ZT_PACKET_CNT, 0);
	if (got < n && zt_timeouts++ < 4) {
		printf("touch: SPI timeout, %u of %u bytes (status %#x)\n", got, n, zt_rd(zt_spi + ZT_STATUS));
	}
	return got == n;
}

/* ---- TouchComm ---- */

/* one message from the chip: its payload's length (0 for none) and code, or -1 */
static int
zt_read(uint8_t *code, uint8_t *buf, uint32_t max)
{
	uint8_t head[4];
	uint32_t len, take, at, n;

	for (int t = 0;; t++) {
		if (!zt_xfer(NULL, head, 4)) {
			return -1;
		}
		if (head[0] == TCM_MARKER || t + 1 >= ZT_HEAD_TRIES) {
			break;
		}
		zt_sleep_ms(5);
	}
	if (!zt_summary.head_ok) {
		zt_summary.head_ok = 1;
		for (int i = 0; i < 4; i++) {
			zt_summary.head[i] = head[i];
		}
	}
	if (head[0] != TCM_MARKER) {
		return -1;
	}
	*code = head[1];
	len = head[2] | (uint32_t)head[3] << 8;
	if (len == 0) {
		return 0;
	}
	/*
	 * The payload, in whichever of the three layouts this family uses (on this phone the header came, {a5 ..}, and the
	 * v1 layout was not what followed): v1's continued read {a5, 03, payload, 5a}; the whole message again {a5, code,
	 * length, payload} (TouchComm 2); or the payload straight on, the read going on where the header's ended.
	 */
	take = len + 4;
	if (take > sizeof(zt_msg)) {
		take = sizeof(zt_msg);
	}
	delay_for_interval(ZT_TAT_US, NSEC_PER_USEC);
	if (!zt_xfer(NULL, zt_msg, take)) {
		return -1;
	}
	if (!zt_body_seen) {
		zt_body_seen = 1;
		memcpy(zt_body_raw, zt_msg, sizeof(zt_body_raw));
	}
	if (zt_msg[0] == TCM_MARKER && zt_msg[1] == TCM_CONTINUED) {
		at = 2;
		zt_proto = 1;
	} else if (zt_msg[0] == TCM_MARKER && zt_msg[1] == head[1]) {
		at = 4;
		zt_proto = 2;
	} else {
		at = 0;
		zt_proto = 3;
	}
	n = len < max ? len : max;
	if (n > take - at) {
		n = take - at;
	}
	memcpy(buf, zt_msg + at, n);
	return (int)n;
}

static void
zt_wait_attn(uint32_t ms)
{
	for (uint32_t i = 0; i < ms * 2 && !zt_attn_low(); i++) {
		delay_for_interval(500, NSEC_PER_USEC);
	}
}

static int
zt_command(uint8_t cmd, const uint8_t *payload, uint32_t n, uint8_t *resp, uint32_t max)
{
	uint8_t out[16];

	if (n > sizeof(out) - 3) {
		return -1;
	}
	out[0] = cmd;
	out[1] = (uint8_t)n;
	out[2] = (uint8_t)(n >> 8);
	for (uint32_t i = 0; i < n; i++) {
		out[3 + i] = payload[i];
	}
	if (!zt_xfer(out, NULL, 3 + n)) {
		return -1;
	}
	delay_for_interval(ZT_TAT_US, NSEC_PER_USEC);
	for (int tries = 0; tries < 40; tries++) {
		uint8_t code = 0;
		int got;

		zt_wait_attn(50);
		got = zt_read(&code, resp, max);
		if (got >= 0 && code == TCM_OK) {
			return got;
		}
		if (got >= 0 && code > TCM_OK && code < TCM_IDENTIFY && code != TCM_CONTINUED) {
			printf("touch: command %#x answered with status %#x\n", cmd, code);
			return -1;
		}
		if (got < 0 || code == 0) {
			zt_sleep_ms(2);
		}
	}
	printf("touch: command %#x: no answer\n", cmd);
	return -1;
}

/* ---- reports ---- */

static uint32_t
zt_bits(const uint8_t *r, uint32_t nbits, uint32_t off, uint32_t bits)
{
	uint32_t v = 0;

	for (uint32_t i = 0; i < bits && i < 32 && off + i < nbits; i++) {
		if ((r[(off + i) >> 3] >> ((off + i) & 7)) & 1) {
			v |= 1u << i;
		}
	}
	return v;
}

static bool
zt_is_touch(uint32_t c)
{
	return c == 1 || c == 2 || c == 3 || c == 5;   /* finger, glove, stylus, small */
}

/* with the chip's report configuration (synaptics_tcm_touch.c's walk): 0 if it said where fingers are */
static int
zt_parse_config(const uint8_t *r, uint32_t len)
{
	uint32_t nbits = len * 8, off = 0, idx = 0, next = 0, obj = 0, done = 0;
	uint32_t active = 0, have_active = 0, active_only = 0, saw_x = 0;
	uint32_t cls[ZT_SLOTS] = { 0 }, xs[ZT_SLOTS] = { 0 }, ys[ZT_SLOTS] = { 0 };

	while (idx < zt_cfg_len) {
		uint32_t code = zt_cfg[idx++], bits, v;

		if (code == 0) {
			break;
		}
		if (code == 1 || code == 2) {           /* for each active / each object */
			obj = done = 0;
			next = idx;
			active_only = code == 1;
			if (active_only && have_active && active == 0) {
				while (idx < zt_cfg_len) {
					uint32_t c = zt_cfg[idx++];

					if (c == 3) {
						break;
					}
					if (c > 4) {
						idx++;
					}
				}
			}
			continue;
		}
		if (code == 3) {                        /* the loop's end */
			if (active_only) {
				done++;
				if ((have_active && done < active) || (!have_active && off < nbits)) {
					obj = done;
					idx = next;
				}
			} else if (++obj < zt_objects) {
				idx = next;
			}
			continue;
		}
		if (code == 4) {                        /* pad to a byte */
			off = (off + 7) & ~7u;
			continue;
		}
		if (idx >= zt_cfg_len) {
			break;
		}
		bits = zt_cfg[idx++];
		if (off + bits > nbits) {
			break;
		}
		v = zt_bits(r, nbits, off, bits);
		off += bits;
		switch (code) {
		case 6: obj = v; break;
		case 7: if (obj < ZT_SLOTS) cls[obj] = v; break;
		case 8: if (obj < ZT_SLOTS) { xs[obj] = v; saw_x = 1; } break;
		case 9: if (obj < ZT_SLOTS) ys[obj] = v; break;
		case 24: active = v; have_active = 1; break;
		default: break;
		}
	}
	if (!saw_x && !(have_active && active == 0)) {
		return -1;
	}
	for (uint32_t s = 0; s < ZT_SLOTS; s++) {
		zt_cur[s].down = zt_is_touch(cls[s]);
		zt_cur[s].x = xs[s];
		zt_cur[s].y = ys[s];
	}
	return 0;
}

/* the Pixel 7 Pro S3908's fixed layout: byte 10 the objects, 12 bytes each from 11 */
static void
zt_parse_fixed(const uint8_t *b, uint32_t n)
{
	if (n < 11) {
		return;
	}
	for (uint32_t i = 0; i < b[10] && 11 + 12 * i + 5 <= n; i++) {
		const uint8_t *o = b + 11 + 12 * i;
		uint32_t slot = o[0] & 0xf, c = o[0] >> 4;

		if (slot < ZT_SLOTS && zt_is_touch(c)) {
			zt_cur[slot].down = true;
			zt_cur[slot].x = o[1] | (uint32_t)o[2] << 8;
			zt_cur[slot].y = o[3] | (uint32_t)o[4] << 8;
		}
	}
}

/* the chip's coordinates to the display's 0..65535 */
static void
zt_scale(uint32_t *x, uint32_t *y)
{
	uint64_t cx = *x, cy = *y, mx = zt_max_x ? zt_max_x : 1279, my = zt_max_y ? zt_max_y : 2855;

	if (zt_flip & 4) {
		uint64_t t = cx; cx = cy; cy = t;
		t = mx; mx = my; my = t;
	}
	cx = cx >= mx ? 65535 : cx * 65535 / mx;
	cy = cy >= my ? 65535 : cy * 65535 / my;
	if (zt_flip & 1) {
		cx = 65535 - cx;
	}
	if (zt_flip & 2) {
		cy = 65535 - cy;
	}
	*x = (uint32_t)cx;
	*y = (uint32_t)cy;
}

static uint32_t zt_said, zt_unparsed;

static void
zt_deliver(void)
{
	for (uint32_t s = 0; s < ZT_SLOTS; s++) {
		if (zt_cur[s].down) {
			uint32_t x = zt_cur[s].x, y = zt_cur[s].y;

			zt_scale(&x, &y);
			if (!zt_prev[s].down && zt_said < 10) {
				zt_said++;
				printf("touch: finger %u down at chip %u,%u (of %u x %u)\n", s, zt_cur[s].x, zt_cur[s].y, zt_max_x,
				    zt_max_y);
			}
			if (!zt_prev[s].down) {
				hakios_touch_post(HAKIOS_TOUCH_DOWN, s, x, y);
			} else if (zt_prev[s].x != x || zt_prev[s].y != y) {
				hakios_touch_post(HAKIOS_TOUCH_MOVE, s, x, y);
			}
			zt_prev[s].down = true;
			zt_prev[s].x = x;
			zt_prev[s].y = y;
		} else if (zt_prev[s].down) {
			hakios_touch_post(HAKIOS_TOUCH_UP, s, zt_prev[s].x, zt_prev[s].y);
			zt_prev[s].down = false;
		}
	}
}

/* ---- bring-up and the thread ---- */

static bool
zt_bring_up(void)
{
	uint8_t code = 0;
	int n;
	uint32_t con;

	zt_summary.attn_before = !zt_attn_low();
	zt_summary.reset_con = zt_rd(zt_reset + 0x20);
	printf("touch: S3908 as found: attention %s, reset CON %#x DAT %#x\n", zt_attn_low() ? "low" : "high",
	    zt_rd(zt_reset + 0x20), zt_rd(zt_reset + 0x24));
	zt_power_on();
	if (!zt_spi_init()) {
		printf("touch: the SPI controller has no clock: no touch\n");
		zt_summary.result = "FAILED: the SPI bus has no clock";
		return false;
	}
	for (int attempt = 0; attempt < 3; attempt++) {
		/* reset: gpp1-1 an output, low 2 ms, high, 50 ms (synaptics,reset-active-ms / reset-delay-ms) */
		con = zt_rd(zt_reset + 0x20);
		zt_wr(zt_reset + 0x20, (con & ~(0xfu << 4)) | (1u << 4));
		zt_wr(zt_reset + 0x24, zt_rd(zt_reset + 0x24) & ~(1u << 1));
		zt_sleep_ms(2);
		zt_wr(zt_reset + 0x24, zt_rd(zt_reset + 0x24) | (1u << 1));
		zt_sleep_ms(attempt == 0 ? 50 : 200);
		zt_wait_attn(1000);
		zt_summary.attn_after = !zt_attn_low();
		printf("touch: after reset attention %s\n", zt_attn_low() ? "low (a message waits)" : "high");
		n = zt_read(&code, zt_buf, sizeof(zt_buf));
		if (n >= 0) {
			break;
		}
		printf("touch: the first message could not be read: asking the chip to identify itself\n");
		n = zt_command(TCM_CMD_IDENTIFY, NULL, 0, zt_buf, sizeof(zt_buf));
		if (n > 1) {
			code = TCM_IDENTIFY;
			break;
		}
	}
	if (n < 0) {
		printf("touch: the chip does not answer after three resets; watching it anyway\n");
		zt_summary.result = "FAILED: the chip does not answer";
		return true;
	}
	if (code == TCM_IDENTIFY) {
		char part[17];
		uint32_t k;

		for (k = 0; k < 16 && 2 + (int)k < n && zt_buf[2 + k]; k++) {
			part[k] = zt_buf[2 + k] >= 32 && zt_buf[2 + k] < 127 ? (char)zt_buf[2 + k] : '?';
		}
		part[k] = 0;
		memcpy(zt_summary.part, part, sizeof(part));
		printf("touch: identify: protocol %u, mode %#x, part \"%s\"\n", n > 0 ? zt_buf[0] : 0, n > 1 ? zt_buf[1] : 0,
		    part);
		if (n > 1 && zt_buf[1] != 0x01) {
			printf("touch: not in its application firmware: starting it\n");
			(void)zt_command(TCM_CMD_RUN_APP, NULL, 0, zt_buf, sizeof(zt_buf));
		}
	} else {
		printf("touch: first message %#x, %d bytes\n", code, n);
	}
	zt_summary.first_code = code;
	zt_summary.first_len = n;
	n = zt_command(TCM_CMD_APP_INFO, NULL, 0, zt_buf, sizeof(zt_buf));
	if (n >= 38) {
		zt_max_x = zt_buf[32] | (uint32_t)zt_buf[33] << 8;
		zt_max_y = zt_buf[34] | (uint32_t)zt_buf[35] << 8;
		zt_objects = zt_buf[36] | (uint32_t)zt_buf[37] << 8;
		if (zt_objects == 0 || zt_objects > 32) {
			zt_objects = ZT_SLOTS;
		}
	}
	zt_summary.info_len = n;
	printf("touch: app info %d bytes: up to %u x %u, %u objects\n", n, zt_max_x, zt_max_y, zt_objects);
	n = zt_command(TCM_CMD_REPORT_CONFIG, NULL, 0, zt_cfg, sizeof(zt_cfg));
	zt_cfg_len = n > 0 ? (uint32_t)n : 0;
	zt_summary.cfg_len = n;
	zt_summary.result = zt_summary.info_len >= 38 ? "the chip answered: touch should work" :
	    "PARTLY: the chip answered, its commands did not";
	printf("touch: report configuration %d bytes%s\n", n, zt_cfg_len ? "" : " (the fixed S3908 layout instead)");
	{
		uint8_t off = 0xc3;     /* the big per-frame report: only 0x11 is wanted */

		(void)zt_command(TCM_CMD_DISABLE_REPORT, &off, 1, zt_buf, sizeof(zt_buf));
	}
	return true;
}

static void
zt_thread(__unused void *parameter, __unused wait_result_t result)
{
	uint32_t reports = 0, bad = 0, other = 0, in_row = 0;

	if (!zt_ready) {
		thread_terminate(current_thread());
	}
	printf("touch: watching for touches\n");
	for (;;) {
		uint8_t code = 0;
		int n;

		if (!zt_attn_low()) {
			in_row = 0;
			zt_sleep_ms(4);
			continue;
		}
		n = zt_read(&code, zt_buf, sizeof(zt_buf));
		if (n < 0) {
			if (bad++ < 5) {
				printf("touch: a message that could not be read (%u)\n", bad);
			}
			zt_sleep_ms(4);
			continue;
		}
		if (code == TCM_TOUCH) {
			bzero(zt_cur, sizeof(zt_cur));
			if (zt_cfg_len == 0) {
				zt_parse_fixed(zt_buf, (uint32_t)n);
			} else if (zt_parse_config(zt_buf, (uint32_t)n) != 0) {
				if (zt_unparsed++ < 5) {
					printf("touch: a report its layout does not explain (%d bytes): skipped\n", n);
				}
				continue;
			}
			zt_deliver();
			hakios_zuma_touch_boost();      /* (zuma_usb_net.c: the clocks up while a finger is on the panel) */
			if (reports++ == 0) {
				printf("touch: the first touch report, %d bytes\n", n);
			}
		} else if (code == TCM_IDENTIFY) {
			printf("touch: the chip reset itself\n");
		} else if (code != 0 && other++ < 10) {
			printf("touch: message %#x, %d bytes\n", code, n);
		}
		if (code == 0 || ++in_row > 64) {
			in_row = 0;
			zt_sleep_ms(8);
		}
	}
}

static void
zt_show_summary(void)
{
	uint32_t hold = 0;
	const uint32_t *g = zt_summary.gates_before;

	uint32_t only = 0;

	(void)PE_parse_boot_argn("touch_hold", &hold, sizeof(hold));
	(void)PE_parse_boot_argn("touch_only", &only, sizeof(only));
	if (hold == 0 && !only) {
		return;
	}
	for (int i = 0; i < 3; i++) {
		printf("\n");
	}
	printf("=============== TOUCH (Pixel 9 Pro, S3908) ===============\n");
	printf("TOUCH: %s\n", zt_summary.result);
	printf("TOUCH: power %s: LDO4M %#x -> %#x, LDO25M %#x -> %#x\n", zt_pw.what, zt_pw.l4, zt_pw.a4, zt_pw.l25,
	    zt_pw.a25);
	printf("TOUCH: bus clock %s; gates were %#x %#x %#x %#x\n", zt_summary.clocked ? "RUNNING" : "STOPPED", g[0], g[1], g[2],
	    g[3]);
	printf("TOUCH: attention %s before reset, %s after; reset pin CON %#x\n", zt_summary.attn_before ? "high" : "low",
	    zt_summary.attn_after ? "high" : "low", zt_summary.reset_con);
	printf("TOUCH: first 4 bytes from the chip: %02x %02x %02x %02x%s\n", zt_summary.head[0], zt_summary.head[1],
	    zt_summary.head[2], zt_summary.head[3], zt_summary.head_ok ? "" : " (no transfer)");
	printf("TOUCH: its payload began %02x %02x %02x %02x %02x %02x %02x %02x: layout %u\n", zt_body_raw[0], zt_body_raw[1],
	    zt_body_raw[2], zt_body_raw[3], zt_body_raw[4], zt_body_raw[5], zt_body_raw[6], zt_body_raw[7], zt_proto);
	printf("TOUCH: first message %#x (%d bytes), part \"%s\", app info %d, report config %d\n", zt_summary.first_code,
	    zt_summary.first_len, zt_summary.part, zt_summary.info_len, zt_summary.cfg_len);
	if (only) {
		printf("TOUCH: the boot stops here (touch_only=1): hold power + volume down for fastboot\n");
	} else {
		printf("TOUCH: (this stays %u s for a photo)\n", hold);
	}
	printf("==========================================================\n");
	for (int i = 0; i < 3; i++) {
		printf("\n");
	}
	if (only) {
		for (;;) {
			zt_sleep_ms(60000);
		}
	}
	if (hold > 120) {
		hold = 120;
	}
	zt_sleep_ms(hold * 1000);
}

void hakios_zuma_touch_init(void);

void
hakios_zuma_touch_init(void)
{
	thread_t thread;

	(void)PE_parse_boot_argn("touch_flip", &zt_flip, sizeof(zt_flip));
	zt_spi = ml_io_map(ZT_SPI_PHYS, 0x1000);
	zt_cmu = ml_io_map(ZT_CMU_PHYS, 0x2000);
	zt_sysreg = ml_io_map(ZT_SYSREG_PHYS, 0x1000);
	zt_attn = ml_io_map(ZT_PIN_ATTN_PHYS, 0x1000);
	zt_reset = ml_io_map(ZT_PIN_RESET_PHYS, 0x1000);
	if (!zt_spi || !zt_cmu || !zt_sysreg || !zt_attn || !zt_reset) {
		printf("touch: a block could not be mapped: no touch\n");
		return;
	}
	printf("touch: Synaptics S3908 on the SPI at %#lx (Pixel 9 Pro)\n", ZT_SPI_PHYS);
	zt_ready = zt_bring_up();
	zt_show_summary();
	if (zt_ready && kernel_thread_start(zt_thread, NULL, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	}
}
