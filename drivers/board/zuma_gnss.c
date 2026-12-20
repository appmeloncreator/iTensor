/*
 * The Pixel 9 Pro's GNSS receiver (the Pixel 8a port's driver): Samsung SLSI's "Kepler" (gps.cfg's K042), a chip of its own on zuma's spi@111E0000 (USI3
 * of HSI0), powered and code-loaded by the modem (hakios.akita_modem.c: gnss_boot_run, channel 240) and then spoken to
 * over SPI. It computes the fix itself: what it sends once a second holds the position, the time and the satellites, so
 * the phone needs no positioning engine -- only the link, the transport and the messages that start a session.
 *
 * Started by root, kern.hakios.gps_run=N, with the modem running (it starts the chip); by default nothing is touched. Steps:
 *   1  the pins (AP2GNSS gpp2-3, an output; GNSS2AP gpa5-4, an input) and the SPI controller (USI3's clock on the
 *      24.576 MHz crystal divided by 4 -- gnss_spidiv=N-1; undivided, as the touch screen's, the chip's frames came back
 *      with bits wrong and no CRC held (11-20) -- the USI block in SPI mode, Samsung's s3c64xx polled, 8-bit, mode 0)
 *   2  waits for the modem to have started the chip, then CHPP (Android's open Context Hub peripheral protocol,
 *      system/chre/chpp): the transport's reset, discovery (one service, "BETP"), time sync, the service opened
 *   3  gnssd's own start messages (gnss-start.bin in the modem's folder: { u32 ms to wait, u16 length, the service's payload }, taken out
 *      of a trace of gnssd, 11-20) sent as it sent them; then everything the chip says read, acknowledged, counted, and
 *      its fixes kept in kern.hakios.gps_* -- THE POSITION IS NEVER WRITTEN TO THE LOG
 *
 * The link (Google's drivers/soc/google/gnssif_spi): the chip raises GNSS2AP when it has something; the phone pulses
 * AP2GNSS for 100 us and reads 64-byte pieces while GNSS2AP stays high. To send, the phone raises AP2GNSS, waits for
 * GNSS2AP (the chip ready), clocks the whole message (padded to 4 bytes) full duplex -- what comes back is the chip's --
 * and lowers AP2GNSS. Android's driver uses 32-bit words with the bytes swapped back: on the wire the same as 8-bit.
 *
 * CHPP (as seen and as the open source has it): a frame is 68 43, { u8 flags (bit 0: more of this datagram follows),
 * u8 packet code (0x10 reset, 0x20 reset's ack; low nibble an error), u8 ack (the next sequence number expected),
 * u8 sequence, u16 length, u16 0 }, the payload, a CRC-32 (IEEE) of header and payload. An application payload starts
 * { u8 handle, u8 type (0 request, 1 response, 2 client notification, 3 service notification), u8 transaction,
 * u8 error, u16 command }. The receiver's service is handle 0x10: the phone's messages are notifications 2 / command 2,
 * the chip's 3 / 3, each carrying Samsung's messages { u8 class, u8 id, u16 2, ..., u16 header size (20 the phone's,
 * 16 the chip's), u16 length } + data, several in one datagram.
 *
 * The chip's fix, class 0x43 id 1 (160 bytes, once a second): u32 flags (bit 0: no fix), +8 u16 GPS week, +10 u32 time
 * of week (ms), +16 u32 satellites used, +20 u8 kind, +22 the UTC date and time (u16 year, u8 month, day, hour,
 * minute, u16 milliseconds of the minute), +48 i32 latitude, +52 i32 longitude (1e-7 degrees), +56 u32 an accuracy
 * (its unit to be confirmed). The rest is not yet read.
 */
#include <stdint.h>
#include <kern/clock.h>
#include <kern/kalloc.h>
#include <kern/sched_prim.h>
#include <kern/startup.h>
#include <kern/thread.h>
#include <kern/thread_call.h>
#include <libkern/libkern.h>
#include <libkern/OSAtomic.h>
#include <mach/mach_types.h>
#include <pexpert/pexpert.h>
#include <sys/proc.h>
#include <sys/sysctl.h>
#include <sys/systm.h>
#include <sys/board/loc.h>

extern vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
extern kern_return_t thread_terminate(thread_t thread);
extern uint8_t *zuma_modem_file(const char *name, uint64_t least, uint64_t *size);
extern int zuma_gnss_wanted;
extern int zuma_gnss_state;             /* zuma_modem.c: 2 once the modem has started the chip, -1 failed */

/* ---- the addresses ------------------------------------------------------------------------------------------------ */

#define SPI_PHYS                0x111e0000ULL   /* spi@111E0000, USI3 of HSI0 */
#define CMU_PHYS                0x11001000ULL   /* CMU_HSI0 (0x11000000) from its muxes on */
#define CMU_MUX_USI3            0x020           /* CLK_CON_MUX_MUX_CLK_HSI0_USI3: 1 = the crystal */
#define CMU_DIV_USI3            0x820
#define CMU_GATE_RSTNSYNC_USI3  0x10d0
#define CMU_GATE_IPCLK_USI3     0x1104
#define CMU_GATE_PCLK_USI3      0x1108
#define CMU_GATE_USI3           0x1124
#define CMU_GATE_ON             0x00300000      /* MANUAL and CG_VAL: held on */
#define SYSREG_PHYS             0x11021000ULL   /* sysreg_hsi0 */
#define SYSREG_USI3_MODE        0x020           /* samsung,usi-offset = <0x1020> */
#define USI_MODE_SPI            0x2
#define PIN_PERIC0_PHYS         0x10840000ULL   /* pinctrl@10840000: gpp2 at +0x40 */
#define PIN_FAR_ALIVE_PHYS      0x154e0000ULL   /* pinctrl@154E0000: gpa5 at +0 (its pin 1 is Wi-Fi's host wake) */
#define GPP2                    0x40
#define GPA5                    0x00
#define PIN_AP2GNSS             3               /* gpp2-3 */
#define PIN_GNSS2AP             4               /* gpa5-4 */

/* s3c64xx SPI */
#define CH_CFG                  0x00
#define MODE_CFG                0x08
#define CS_REG                  0x0c
#define INT_EN                  0x10
#define STATUS                  0x14
#define TX_DATA                 0x18
#define RX_DATA                 0x1c
#define PACKET_CNT              0x20
#define PENDING_CLR             0x24
#define SWAP_CFG                0x28
#define USI_CON                 0xc4
#define USI_OPTION              0xc8
#define CH_TXCH_ON              (1u << 0)
#define CH_RXCH_ON              (1u << 1)
#define CH_SW_RST               (1u << 5)
#define CH_CPOL_LOW             (1u << 3)
#define CS_INACTIVE             (1u << 0)
#define PACKET_CNT_EN           (1u << 16)
#define USI_CON_RESET           (1u << 0)
#define USI_OPTION_CLKREQ_ON    (1u << 1)
#define USI_OPTION_CLKSTOP_ON   (1u << 2)
#define RX_LVL(s)               (((s) >> 15) & 0x7f)
#define FIFO_INFLIGHT           32

static vm_offset_t spi, cmu, sysreg, pin_peric0, pin_far;
static uint32_t steps, spi_div = 3, spi_fb;      /* gnss_spidiv: USI3's divider less one; gnss_fb: the feedback clock's delay */

static inline uint32_t rd(vm_offset_t a) { return *(volatile uint32_t *)a; }
static inline void wr(vm_offset_t a, uint32_t v) { *(volatile uint32_t *)a = v; __asm__ volatile ("dsb sy" ::: "memory"); }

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
	return ns / 1000000;
}

static uint64_t
now_us(void)
{
	uint64_t ns;

	absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
	return ns / 1000;
}

/* ---- what iOS reads ------------------------------------------------------------------------------------------------ */

static int gnss_state;                  /* 0 off, 1 the link set up, 2 CHPP open, 3 the session started */
static int gnss_fixes, gnss_valid, gnss_sv, gnss_lat, gnss_lon, gnss_acc, gnss_flags, gnss_kind;
static int gnss_utc_date, gnss_utc_time;        /* yyyymmdd, hhmmssmmm (with the milliseconds) */
static int gnss_fix_seq;                /* counts every fix read (valid or not): a reader sees a new one by it */
#define NVM_SIZE        334             /* the chip's memory save (below: kern.hakios.gps_nvm) */
static uint8_t gnss_nvm[NVM_SIZE];
static int gnss_nvm_saves;              /* the chip's saves read since the start */
static bool gnss_nvm_given;             /* written from user space */

SYSCTL_DECL(_kern_hakios);
SYSCTL_INT(_kern_hakios, OID_AUTO, gps_state, CTLFLAG_RD | CTLFLAG_LOCKED, &gnss_state, 0,
    "the GNSS receiver: 0 off, 1 the link set up, 2 CHPP open, 3 the session started");
SYSCTL_INT(_kern_hakios, OID_AUTO, gps_fix_seq, CTLFLAG_RD | CTLFLAG_LOCKED, &gnss_fix_seq, 0, "fix reports read");
SYSCTL_INT(_kern_hakios, OID_AUTO, gps_valid, CTLFLAG_RD | CTLFLAG_LOCKED, &gnss_valid, 0, "1: the last report is a fix");
SYSCTL_INT(_kern_hakios, OID_AUTO, gps_sv, CTLFLAG_RD | CTLFLAG_LOCKED, &gnss_sv, 0, "satellites used");
SYSCTL_INT(_kern_hakios, OID_AUTO, gps_lat, CTLFLAG_RD | CTLFLAG_LOCKED, &gnss_lat, 0, "latitude, 1e-7 degrees");
SYSCTL_INT(_kern_hakios, OID_AUTO, gps_lon, CTLFLAG_RD | CTLFLAG_LOCKED, &gnss_lon, 0, "longitude, 1e-7 degrees");
SYSCTL_INT(_kern_hakios, OID_AUTO, gps_acc, CTLFLAG_RD | CTLFLAG_LOCKED, &gnss_acc, 0, "the report's accuracy field (unit: TBD)");
SYSCTL_INT(_kern_hakios, OID_AUTO, gps_flags, CTLFLAG_RD | CTLFLAG_LOCKED, &gnss_flags, 0, "the report's flags (bit 0: no fix)");
SYSCTL_INT(_kern_hakios, OID_AUTO, gps_utc_date, CTLFLAG_RD | CTLFLAG_LOCKED, &gnss_utc_date, 0, "the report's UTC date, yyyymmdd");
SYSCTL_INT(_kern_hakios, OID_AUTO, gps_utc_time, CTLFLAG_RD | CTLFLAG_LOCKED, &gnss_utc_time, 0, "the report's UTC time, hhmmssmmm");

/* ---- the pins, the clock, the controller --------------------------------------------------------------------------- */

static void
pin_mode(vm_offset_t bank, unsigned pin, uint32_t con, uint32_t pud)
{
	wr(bank + 0x0, (rd(bank + 0x0) & ~(0xfu << (4 * pin))) | con << (4 * pin));
	wr(bank + 0x8, (rd(bank + 0x8) & ~(0xfu << (4 * pin))) | pud << (4 * pin));
}

static void
ap2gnss(int v)
{
	vm_offset_t dat = pin_peric0 + GPP2 + 0x4;

	wr(dat, v ? rd(dat) | 1u << PIN_AP2GNSS : rd(dat) & ~(1u << PIN_AP2GNSS));
}

static int
gnss2ap(void)
{
	return (rd(pin_far + GPA5 + 0x4) >> PIN_GNSS2AP) & 1;
}

static bool
spi_setup(void)
{
	uint32_t v;

	printf("gnss: 1: as found: mux 0x%x, div 0x%x, gates 0x%x 0x%x 0x%x 0x%x, USI mode 0x%x\n", rd(cmu + CMU_MUX_USI3), rd(cmu + CMU_DIV_USI3),
	    rd(cmu + CMU_GATE_RSTNSYNC_USI3), rd(cmu + CMU_GATE_IPCLK_USI3), rd(cmu + CMU_GATE_PCLK_USI3), rd(cmu + CMU_GATE_USI3),
	    rd(sysreg + SYSREG_USI3_MODE));
	wr(cmu + CMU_GATE_PCLK_USI3, CMU_GATE_ON);
	wr(cmu + CMU_GATE_RSTNSYNC_USI3, CMU_GATE_ON);
	wr(cmu + CMU_GATE_USI3, CMU_GATE_ON);
	wr(cmu + CMU_MUX_USI3, 1);
	wr(cmu + CMU_DIV_USI3, spi_div & 0xf);
	wr(cmu + CMU_GATE_IPCLK_USI3, CMU_GATE_ON);
	wr(sysreg + SYSREG_USI3_MODE, USI_MODE_SPI);
	wr(spi + USI_CON, rd(spi + USI_CON) & ~USI_CON_RESET);
	delay_for_interval(10, NSEC_PER_USEC);
	v = rd(spi + USI_OPTION);
	wr(spi + USI_OPTION, (v & ~USI_OPTION_CLKSTOP_ON) | USI_OPTION_CLKREQ_ON);
	wr(spi + CH_CFG, CH_SW_RST);
	delay_for_interval(10, NSEC_PER_USEC);
	wr(spi + CH_CFG, 0);
	wr(spi + MODE_CFG, 0);
	wr(spi + CS_REG, CS_INACTIVE);
	wr(spi + INT_EN, 0);
	wr(spi + SWAP_CFG, 0);
	wr(spi + 0x2c, spi_fb & 3);             /* FB_CLK: when the input is sampled (the tree's feedback delay: 0) */
	wr(spi + PENDING_CLR, 0x1f);
	wr(spi + PENDING_CLR, 0);
	wr(spi + MODE_CFG, 0x55u << 5);
	v = rd(spi + MODE_CFG);
	wr(spi + MODE_CFG, 0);
	return v == 0x55u << 5;
}

/* what came back while sending: each word's last bit, which is the next word's, back in its place (the first's: 0, as in
 * a frame's start: its packet code) */
static void
word_bits_repair(uint8_t *b, uint32_t n)
{
	uint8_t before = 0;

	for (uint32_t i = 3; i < n; i += 4) {
		uint8_t got = b[i] & 1;

		b[i] = (uint8_t)((b[i] & 0xfe) | before);
		before = got;
	}
}

/* one transfer, chip select held; tx NULL: zeros out */
static bool
spi_transfer(const uint8_t *tx, uint8_t *rx, uint32_t length)
{
	/*
	 * (12-19) The chip changes to its next 32-bit word before the last bit of the one under way is sampled: in mode 0 the
	 * last bit of each word read is the next word's. With the clock's other polarity the sample comes half a clock
	 * earlier, and what is read is right -- but what is sent is not: so mode 0 to send (word_bits_repair puts the bits
	 * that come back meanwhile right), the other to read.
	 */
	const uint32_t spi_mode = tx != NULL ? 0 : CH_CPOL_LOW;
	uint32_t sent = 0, got = 0;
	uint64_t start = now_us();
	bool ok = true;

	wr(spi + CH_CFG, spi_mode | CH_SW_RST);
	wr(spi + CH_CFG, spi_mode);
	wr(spi + PACKET_CNT, (length & 0xffff) | PACKET_CNT_EN);
	wr(spi + CH_CFG, spi_mode | CH_TXCH_ON | CH_RXCH_ON);
	wr(spi + CS_REG, 0);
	while (got < length) {
		while (sent < length && sent - got < FIFO_INFLIGHT) {
			wr(spi + TX_DATA, tx ? tx[sent] : 0);
			sent++;
		}
		for (uint32_t n = RX_LVL(rd(spi + STATUS)); n > 0 && got < length; n--) {
			uint8_t b = (uint8_t)rd(spi + RX_DATA);

			if (rx) {
				rx[got] = b;
			}
			got++;
		}
		if (now_us() - start > 50000) {
			ok = false;
			break;
		}
	}
	wr(spi + CS_REG, CS_INACTIVE);
	wr(spi + CH_CFG, spi_mode);
	wr(spi + PACKET_CNT, 0);
	return ok;
}

/* ---- CHPP ------------------------------------------------------------------------------------------------------------ */

static uint32_t crc_table[256];

static uint32_t
crc32_ieee(const uint8_t *b, uint32_t n)
{
	uint32_t c = 0xffffffffu;

	if (crc_table[1] == 0) {
		for (uint32_t i = 0; i < 256; i++) {
			uint32_t x = i;

			for (int k = 0; k < 8; k++) {
				x = (x & 1) ? 0xedb88320u ^ (x >> 1) : x >> 1;
			}
			crc_table[i] = x;
		}
	}
	for (uint32_t i = 0; i < n; i++) {
		c = crc_table[(c ^ b[i]) & 0xff] ^ (c >> 8);
	}
	return ~c;
}

#define STREAM_SIZE     16384
#define DGRAM_SIZE      16384
static uint8_t *stream, *dgram, *txbuf, *rxbuf;
static uint32_t stream_len, dgram_len;
static uint8_t tx_seq, rx_next, chip_ack;
static bool ack_owed;
static uint32_t frames_in, frames_bad_seq, frames_out, resets_in, class_count[256];
static uint32_t app_responses;          /* responses to our requests (discovery, time sync, open) */

static void link_send(const uint8_t *frame, uint32_t len);

static void
chpp_frame_out(uint8_t flags, uint8_t code, uint8_t seq, const uint8_t *payload, uint32_t n)
{
	static uint8_t f[1400 + 16];
	uint32_t c;

	if (n > 1400) {
		return;
	}
	f[0] = 0x68;
	f[1] = 0x43;
	f[2] = flags;
	f[3] = code;
	f[4] = rx_next;
	f[5] = seq;
	f[6] = (uint8_t)n;
	f[7] = (uint8_t)(n >> 8);
	f[8] = f[9] = 0;
	if (n != 0) {
		memcpy(f + 10, payload, n);
	}
	c = crc32_ieee(f + 2, 8 + n);
	memcpy(f + 10 + n, &c, 4);
	frames_out++;
	ack_owed = false;
	link_send(f, 14 + n);
}

/* n / d as a double's bits (no floating point in the kernel): sign, exponent, 52 bits by long division; 0 for 0 */
static uint64_t
ratio_double(int64_t n, uint32_t d)
{
	uint64_t r = n < 0 ? 0 - (uint64_t)n : (uint64_t)n, den = d, mantissa = 0;
	int exponent = 1023;

	if (r == 0) {
		return 0;
	}
	for (; r >= 2 * den; den *= 2) {
		exponent++;
	}
	for (; r < den; r *= 2) {
		exponent--;
	}
	r -= den;
	for (int i = 0; i < 52; i++) {
		r *= 2;
		mantissa <<= 1;
		if (r >= den) {
			r -= den;
			mantissa |= 1;
		}
	}
	return (uint64_t)(n < 0) << 63 | (uint64_t)exponent << 52 | mantissa;
}

/* the same as a float's */
static uint32_t
ratio_float(int64_t n, uint32_t d)
{
	uint64_t b = ratio_double(n, d);

	return b == 0 ? 0 : (uint32_t)(b >> 63) << 31 | (uint32_t)((b >> 52 & 0x7ff) - 1023 + 127) << 23 | (uint32_t)(b >> 29 & 0x7fffff);
}

/* milliseconds since 1970 of a UTC date and time */
static int64_t
utc_ms_of(unsigned year, unsigned month, unsigned day, unsigned hour, unsigned minute, unsigned ms)
{
	unsigned y = year - (month <= 2), era = y / 400, yoe = y - era * 400, doy = (153 * (month > 2 ? month - 3 : month + 9) + 2) / 5 + day - 1;
	int64_t days = (int64_t)era * 146097 + yoe * 365 + yoe / 4 - yoe / 100 + doy - 719468;

	return (days * 1440 + hour * 60 + minute) * 60000 + ms;
}

static LCK_GRP_DECLARE(zuma_gnss_grp, "hakios-kepler");
static LCK_MTX_DECLARE(zuma_gnss_lock, &zuma_gnss_grp);
static struct hakios_gnss_fix zuma_fix;         /* the last report, for gpsd (mpss.c: kern.hakios.gnss) */
static uint64_t zuma_fix_at;
static volatile int session_wanted;             /* gpsd's session (kern.hakios.gnss_run) */
static volatile uint64_t session_until;         /* now_ms(): kept on until then after it ended */
static bool session_on;

/*
 * The report's fields (0x43 id 1: gnssd's SIRF_MSG_SSB_GNSS_NAV_DATA; packed): +48 latitude, +52 longitude, +56 the height
 * above the ellipsoid (cm), +64 u16 speed (cm/s), +66 u16 course (0.01 degree), +80 u32 the expected horizontal error
 * (cm), +84 u32 the vertical one, +95 u8 satellites in the solution. With the lock held.
 */
static void
fix_for_darwin(const uint8_t *b, uint32_t n)
{
	struct hakios_gnss_fix f = { .version = 2 };
	int32_t lat, lon, alt;
	uint32_t herr, verr;

	if (n < 96) {
		return;
	}
	memcpy(&lat, b + 48, 4);
	memcpy(&lon, b + 52, 4);
	memcpy(&alt, b + 56, 4);
	memcpy(&herr, b + 80, 4);
	memcpy(&verr, b + 84, 4);
	f.satellites = b[95];
	f.valid = gnss_valid && herr > 0 && herr < 10000000;
	f.session_status = f.valid ? 0 : 1;
	if (f.valid) {
		unsigned speed = b[64] | b[65] << 8, course = b[66] | b[67] << 8, year = b[22] | b[23] << 8;

		f.lat = ratio_double(lat, 10000000);
		f.lon = ratio_double(lon, 10000000);
		f.hacc = ratio_float(herr, 100);
		f.alt = ratio_float(alt, 100);
		f.vacc = ratio_float(verr, 100);
		f.speed = ratio_float(speed, 100);
		f.course = ratio_float(course % 36000, 100);
		f.has = HAKIOS_GNSS_HAS_ALT | HAKIOS_GNSS_HAS_SPEED | (verr > 0 && verr < 10000000 ? HAKIOS_GNSS_HAS_VACC : 0) |
		    (speed >= 50 ? HAKIOS_GNSS_HAS_COURSE : 0);     /* (standing still there is no course) */
		if (year >= 2024 && year < 2100 && b[24] >= 1 && b[24] <= 12 && b[25] >= 1 && b[25] <= 31) {
			f.utc_ms = utc_ms_of(year, b[24], b[25], b[26], b[27], b[28] | b[29] << 8);
			f.has |= HAKIOS_GNSS_HAS_UTC;
		}
	}
	zuma_fix = f;
	zuma_fix_at = now_ms();
}

/* for mpss.c's kern.hakios.gnss: 1 and the last report, 0: this receiver is not running */
int
zuma_gnss_fix_get(struct hakios_gnss_fix *fix)
{
	if (gnss_state != 3) {
		return 0;
	}
	lck_mtx_lock(&zuma_gnss_lock);
	*fix = zuma_fix;
	if (zuma_fix_at == 0 || now_ms() - zuma_fix_at > 5000) {
		*fix = (struct hakios_gnss_fix){ .version = 2, .session_status = 1 };
	}
	lck_mtx_unlock(&zuma_gnss_lock);
	return 1;
}

/* for mpss.c's kern.hakios.gnss_run: gpsd's session begun or ended */
void
zuma_gnss_session(int on)
{
	if (session_wanted && !on) {
		session_until = now_ms() + 60000;
	}
	session_wanted = on;
}

static void
fix_read(const uint8_t *b, uint32_t n)
{
	uint32_t flags, sv, acc;
	int32_t lat, lon;
	int was_valid = gnss_valid;

	if (n < 64) {
		return;
	}
	memcpy(&flags, b, 4);
	sv = n > 95 ? b[95] : 0;        /* (satellites in the solution) */
	memcpy(&lat, b + 48, 4);
	memcpy(&lon, b + 52, 4);
	memcpy(&acc, b + 56, 4);
	gnss_flags = (int)flags;
	gnss_kind = b[20];
	gnss_sv = (int)sv;
	gnss_acc = (int)acc;
	gnss_utc_date = (b[22] | b[23] << 8) * 10000 + b[24] * 100 + b[25];
	gnss_utc_time = b[26] * 10000000 + b[27] * 100000 + (b[28] | b[29] << 8);
	gnss_valid = (flags & 1) == 0 && sv >= 3 && (lat != 0 || lon != 0);
	if (gnss_valid) {
		gnss_lat = lat;
		gnss_lon = lon;
		gnss_fixes++;
	}
	gnss_fix_seq++;
	lck_mtx_lock(&zuma_gnss_lock);
	fix_for_darwin(b, n);
	lck_mtx_unlock(&zuma_gnss_lock);
	/* (the log gets the fix's quality only: never its position) */
	if (gnss_fix_seq <= 3 || gnss_valid != was_valid || gnss_fix_seq % 60 == 0) {
		int32_t u60, u80, u84;

		memcpy(&u60, b + 60, 4);
		memcpy(&u80, b + 80, 4);
		memcpy(&u84, b + 84, 4);
		printf("gnss: report %d: %s, flags 0x%x, kind %u, %u satellites, accuracy field %d (+60 %d, +80 %d, +84 %d), UTC %08d %09d\n",
		    gnss_fix_seq, gnss_valid ? "A FIX" : "no fix", flags, b[20], sv, (int32_t)acc, u60, u80, u84, gnss_utc_date,
		    gnss_utc_time);
	}
}

/*
 * Every kind of message counted (kern.hakios.gps_seen: class.id, the last one's size, how many). gps_dump=class | id << 8:
 * that kind's bytes in the log -- for the kinds that hold no position; 0x43 (the fix) is refused.
 */
static struct { uint8_t class, id; uint16_t size; uint32_t count; } seen[96];
static int gnss_dump;
SYSCTL_INT(_kern_hakios, OID_AUTO, gps_dump, CTLFLAG_RW | CTLFLAG_LOCKED, &gnss_dump, 0, "a kind of the chip's messages shown (class | id << 8)");

static void
seen_count(uint8_t class, uint8_t id, const uint8_t *b, uint32_t len)
{
	for (unsigned i = 0; i < sizeof(seen) / sizeof(seen[0]); i++) {
		if (seen[i].count == 0 || (seen[i].class == class && seen[i].id == id)) {
			seen[i].class = class;
			seen[i].id = id;
			seen[i].size = (uint16_t)len;
			seen[i].count++;
			break;
		}
	}
	if (gnss_dump != 0 && class != 0x43 && gnss_dump == (class | id << 8)) {
		char text[3 * 160 + 1] = "";

		for (uint32_t i = 0; i < len && i < 160; i++) {
			snprintf(text + 3 * i, 4, " %02x", b[i]);
		}
		printf("gnss: 0x%02x.%u, %u bytes:%s\n", class, id, len, text);
	}
}

static int
sysctl_gnss_seen SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	static char text[2048];
	size_t at = 0;

	text[0] = 0;
	for (unsigned i = 0; i < sizeof(seen) / sizeof(seen[0]) && seen[i].count != 0 && at + 32 < sizeof(text); i++) {
		at += (size_t)snprintf(text + at, sizeof(text) - at, "%02x.%u:%ux%u ", seen[i].class, seen[i].id, seen[i].size, seen[i].count);
	}
	return SYSCTL_OUT(req, text, strlen(text) + 1);
}
SYSCTL_PROC(_kern_hakios, OID_AUTO, gps_seen, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED, NULL, 0, sysctl_gnss_seen, "A",
    "the GNSS chip's messages: class.id:size x count");

static void
betp_in(const uint8_t *q, uint32_t n)
{
	uint32_t i = 0;

	while (i + 16 <= n && q[i + 2] == 2 && q[i + 3] == 0) {
		uint32_t hs = q[i + 12] | q[i + 13] << 8, len = q[i + 14] | q[i + 15] << 8;

		if (hs != 16 || i + 16 + len > n) {
			break;
		}
		if (class_count[q[i]]++ == 0) {
			printf("gnss: the chip's first message of class 0x%02x (id 0x%02x, %u bytes)\n", q[i], q[i + 1], len);
		}
		seen_count(q[i], q[i + 1], q + i + 16, len);
		if (q[i] == 0x43 && q[i + 1] == 0x01) {
			fix_read(q + i + 16, len);
		}
		if (q[i] == 0xad && q[i + 1] == 0x08 && len == NVM_SIZE) {
			memcpy(gnss_nvm, q + i + 16, NVM_SIZE);
			if (gnss_nvm_saves++ == 0) {
				printf("gnss: the chip's first memory save kept (kern.hakios.gps_nvm)\n");
			}
		}
		i += 16 + len;
	}
}

static void
chpp_frame_in(const uint8_t *h, const uint8_t *payload, uint32_t n)
{
	uint8_t flags = h[0], code = h[1], ack = h[2], seq = h[3];

	frames_in++;
	chip_ack = ack;
	if ((code & 0xf0) == 0x10) {
		resets_in++;
		if (resets_in <= 3) {
			printf("gnss: the chip asks for a transport reset (code 0x%02x)\n", code);
		}
		return;
	}
	if (n == 0) {
		return;
	}
	if (seq != rx_next) {
		frames_bad_seq++;
		ack_owed = true;        /* (a resend of one we have: our ack again) */
		return;
	}
	rx_next = seq + 1;
	ack_owed = true;
	if ((code & 0xf0) == 0x20) {
		return;                 /* the reset's ack (its payload: the chip's configuration) */
	}
	if (dgram_len + n <= DGRAM_SIZE) {
		memcpy(dgram + dgram_len, payload, n);
		dgram_len += n;
	}
	if (flags & 1) {
		return;
	}
	if (dgram_len >= 6 && dgram[0] == 0x10 && dgram[1] == 3) {
		betp_in(dgram + 6, dgram_len - 6);
	} else if (dgram_len >= 6) {
		app_responses++;
		printf("gnss: CHPP handle 0x%02x type %u command %u: %u bytes%s\n", dgram[0], dgram[1], dgram[4] | dgram[5] << 8,
		    dgram_len, dgram_len >= 26 && dgram[0] == 0x0f ? " (discovery: the service's name follows its id)" : "");
	}
	dgram_len = 0;
}

static uint32_t bad_said;

static void
stream_in(const uint8_t *b, uint32_t n)
{
	uint32_t i = 0;

	if (stream_len + n > STREAM_SIZE) {
		stream_len = 0;
	}
	memcpy(stream + stream_len, b, n);
	stream_len += n;
	while (i + 14 <= stream_len) {
		uint32_t len, c;

		if (stream[i] != 0x68 || stream[i + 1] != 0x43) {
			i++;
			continue;
		}
		len = stream[i + 6] | stream[i + 7] << 8;
		if (len > 1400) {
			i++;
			continue;
		}
		if (i + 14 + len > stream_len) {
			break;
		}
		memcpy(&c, stream + i + 10 + len, 4);
		if (c != crc32_ieee(stream + i + 2, 8 + len)) {
			if (gnss_state < 2 && len <= 16 && bad_said < 24) {     /* (before any session: the reset's answer only) */
				char text[3 * 30 + 1] = "";

				bad_said++;
				for (uint32_t k = 0; k < 14 + len; k++) {
					snprintf(text + 3 * k, 4, " %02x", stream[i + k]);
				}
				printf("gnss: a frame whose checksum does not hold (ours 0x%08x):%s\n", crc32_ieee(stream + i + 2, 8 + len), text);
			}
			i++;
			continue;
		}
		chpp_frame_in(stream + i + 2, stream + i + 10, len);
		i += 14 + len;
	}
	memmove(stream, stream + i, stream_len - i);
	stream_len -= i;
}

/* ---- the link ------------------------------------------------------------------------------------------------------ */

static uint32_t link_timeouts;

/* a message to the chip: AP2GNSS up, the chip's ready (GNSS2AP), the whole message full duplex, AP2GNSS down */
static void
link_send(const uint8_t *frame, uint32_t len)
{
	uint32_t padded = (len + 3) & ~3u;
	uint64_t until;

	if (padded > 4096) {
		return;
	}
	memcpy(txbuf, frame, len);
	bzero(txbuf + len, padded - len);
	ap2gnss(1);
	until = now_us() + 500000;
	while (!gnss2ap() && now_us() < until) {
		delay_for_interval(20, NSEC_PER_USEC);
	}
	if (!gnss2ap()) {
		if (link_timeouts++ < 5) {
			printf("gnss: the chip did not say it was ready (GNSS2AP low 500 ms after AP2GNSS)\n");
		}
		ap2gnss(0);
		return;
	}
	{
		uint64_t t0 = now_us();
		bool ok = spi_transfer(txbuf, rxbuf, padded);
		static uint32_t said;

		word_bits_repair(rxbuf, padded);

		ap2gnss(0);
		/* (the first exchanges said in full: what the chip clocks back while we send) */
		if (said < 4) {
			said++;
			printf("gnss: link: sent %u bytes in %llu us (%s); back: %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x "
			    "%02x %02x %02x %02x; GNSS2AP now %d\n", padded, now_us() - t0, ok ? "done" : "TIMED OUT", rxbuf[0], rxbuf[1],
			    rxbuf[2], rxbuf[3], rxbuf[4], rxbuf[5], rxbuf[6], rxbuf[7], rxbuf[8], rxbuf[9], rxbuf[10], rxbuf[11], rxbuf[12],
			    rxbuf[13], rxbuf[14], rxbuf[15], gnss2ap());
		}
	}
	stream_in(rxbuf, padded);
}

/* what the chip has: the pulse, then 64-byte pieces while GNSS2AP stays high (2 KB at most at a time) */
static void
link_receive(void)
{
	uint32_t got = 0;

	if (!gnss2ap()) {
		return;
	}
	ap2gnss(1);
	delay_for_interval(100, NSEC_PER_USEC);
	ap2gnss(0);
	do {
		(void)spi_transfer(NULL, rxbuf + got, 64);
		got += 64;
	} while (gnss2ap() && got + 64 <= 2048);
	{
		static uint32_t said;

		if (said < 4) {
			said++;
			printf("gnss: link: the chip asked; %u bytes read: %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x "
			    "%02x %02x\n", got, rxbuf[0], rxbuf[1], rxbuf[2], rxbuf[3], rxbuf[4], rxbuf[5], rxbuf[6], rxbuf[7], rxbuf[8],
			    rxbuf[9], rxbuf[10], rxbuf[11], rxbuf[12], rxbuf[13], rxbuf[14], rxbuf[15]);
		}
	}
	stream_in(rxbuf, got);
}

static void
link_poll(uint32_t ms)
{
	uint64_t until = now_ms() + ms;

	do {
		link_receive();
		if (ack_owed) {
			chpp_frame_out(0, 0, 0, NULL, 0);
		}
		if (now_ms() >= until) {
			break;
		}
		sleep_ms(gnss_state == 3 ? 10 : 2);
	} while (now_ms() < until);
}

/* a datagram (one frame: all ours fit the chip's 1280) sent until the chip acknowledges it, four tries */
static bool
chpp_send(const uint8_t *payload, uint32_t n, const char *what)
{
	uint8_t want = (uint8_t)(tx_seq + 1);

	for (int tries = 0; tries < 4; tries++) {
		chpp_frame_out(0, 0, tx_seq, payload, n);
		for (int k = 0; k < 40 && chip_ack != want; k++) {
			link_poll(25);
		}
		if (chip_ack == want) {
			tx_seq++;
			return true;
		}
	}
	printf("gnss: %s: not acknowledged (the chip's ack %u, ours %u)\n", what, chip_ack, tx_seq);
	tx_seq++;
	return false;
}

/* ---- the chip's memory and the time ---------------------------------------------------------------------------------- */

/*
 * The chip saves what it knows (class 0xad id 8, 334 bytes, every few seconds while it navigates: gnssd keeps it in
 * /data/vendor/gps/NVM9x) and is given it back at the start, in the same message. kern.hakios.gps_nvm holds the last
 * one it sent; written before step 3 (a daemon keeping it on the data volume), it replaces the captured one in the
 * start messages: the next start is then not a cold one.
 */

static int
sysctl_gnss_nvm SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	int error = SYSCTL_OUT(req, gnss_nvm, NVM_SIZE);

	if (error != 0 || req->newptr == USER_ADDR_NULL) {
		return error;
	}
	if (req->newlen != NVM_SIZE) {
		return EINVAL;
	}
	error = SYSCTL_IN(req, gnss_nvm, NVM_SIZE);
	if (error == 0) {
		gnss_nvm_given = true;
	}
	return error;
}
SYSCTL_PROC(_kern_hakios, OID_AUTO, gps_nvm, CTLTYPE_OPAQUE | CTLFLAG_RW | CTLFLAG_LOCKED, NULL, 0, sysctl_gnss_nvm, "S",
    "the GNSS chip's last memory save (334 bytes); written before its start: given back to it");
SYSCTL_INT(_kern_hakios, OID_AUTO, gps_nvm_saves, CTLFLAG_RD | CTLFLAG_LOCKED, &gnss_nvm_saves, 0, "the chip's memory saves read");

/*
 * One of our start messages brought up to date: the time (0xd7 2: +8 u16 GPS week, +10 and +14 the time of week in
 * microseconds, high and low u32 -- from the kernel's clock, the modem's network time or the RTC) and the chip's memory
 * (0xad 8: the save kept, when one was given). Messages: { class, id, u16 2, ..., +16 u16 20, +18 u16 length } + data.
 */
static void
start_message_update(uint8_t *q, uint32_t n)
{
	for (uint32_t i = 0; i + 20 <= n;) {
		uint8_t *m = q + i;
		uint32_t hs = m[16] | m[17] << 8, len = m[18] | m[19] << 8;

		if (m[2] != 2 || hs != 20 || i + 20 + len > n) {
			break;
		}
		if (m[0] == 0xd7 && m[1] == 0x02 && len >= 18) {
			clock_sec_t sec;
			clock_usec_t usec;
			uint64_t gps, tow;
			uint32_t hi, lo;
			uint16_t week;

			clock_get_calendar_microtime(&sec, &usec);
			if (sec > 1700000000) {         /* (a clock that is set: after 2023) */
				gps = (uint64_t)sec - 315964800ull + 18;        /* the GPS epoch, 18 leap seconds */
				week = (uint16_t)(gps / 604800);
				tow = (gps % 604800) * 1000000ull + usec;
				hi = (uint32_t)(tow >> 32);
				lo = (uint32_t)tow;
				memcpy(m + 20 + 8, &week, 2);
				memcpy(m + 20 + 10, &hi, 4);
				memcpy(m + 20 + 14, &lo, 4);
			}
		}
		if (m[0] == 0xad && m[1] == 0x08 && len == NVM_SIZE && gnss_nvm_given) {
			memcpy(m + 20, gnss_nvm, NVM_SIZE);
			printf("gnss: 3: the chip's memory given back (a save kept from before)\n");
		}
		i += 20 + len;
	}
}

static int gnss_send;           /* kern.hakios.gps_send=1, root: the file's messages sent (again) */
SYSCTL_INT(_kern_hakios, OID_AUTO, gps_send, CTLFLAG_RW | CTLFLAG_LOCKED, &gnss_send, 0, "1: gnss-start.bin read and sent again");

static void
script_send(void)
{
	static uint8_t payload[1400];
	uint8_t *script;
	uint64_t script_size = 0;

	script = zuma_modem_file("gnss-start.bin", 6, &script_size);
	if (script == NULL) {
		printf("gnss: 3: no gnss-start.bin in the modem's folder\n");
	} else {
		uint32_t sent = 0;

		for (uint64_t o = 0; o + 6 <= script_size;) {
			uint32_t wait;
			uint16_t n;

			memcpy(&wait, script + o, 4);
			memcpy(&n, script + o + 4, 2);
			if (o + 6 + n > script_size || 6u + n > sizeof(payload)) {
				break;
			}
			link_poll(wait > 3000 ? 3000 : wait);
			memcpy(payload, "\x10\x02\x00\x00\x02\x00", 6);
			memcpy(payload + 6, script + o + 6, n);
			start_message_update(payload + 6, n);
			(void)chpp_send(payload, 6u + n, "a start message");
			sent++;
			o += 6u + n;
		}
		printf("gnss: 3: %u start messages sent\n", sent);
		kfree_data(script, script_size);
	}
}

/* the position request (0x65 id 4; gnssd's SllOspReqLocation): a fix a second, its navigation session's number (10), or its end */
static void
session_send(bool on)
{
	uint8_t m[6 + 20 + 13] = { 0x10, 2, 0, 0, 2, 0, 0x65, 0x04, 2, 0, 13, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 20, 0, 13, 0 };

	if (on) {
		m[26] = 0xe8;           /* 1000 ms */
		m[27] = 0x03;
		m[31] = 0xe6;           /* the status wanted: 0x5e6 */
		m[32] = 0x05;
		m[38] = 0x20;
	}
	m[35] = 10;
	if (chpp_send(m, sizeof(m), on ? "the session's start" : "the session's end")) {
		session_on = on;
		printf("gnss: the session %s\n", on ? "started" : "ended");
	}
}

/* ---- the run ------------------------------------------------------------------------------------------------------- */

static void
gnss_run(void)
{
	static const uint8_t config[] = { 0x01, 0x00, 0x00, 0x00, 0x00, 0x05, 0x01, 0x00, 0xe8, 0x03 }; /* 1.0.0, MTU 1280, window 1, 1 s */
	static const uint8_t discover[] = { 0x0f, 0, 0, 0, 0x01, 0 }, timesync[] = { 0x02, 0, 0, 0, 0x01, 0 },
	    open_[] = { 0x10, 0, 0, 0, 0, 0 };
	uint64_t t;

	if (stream == NULL) {
		stream = kalloc_data(STREAM_SIZE, Z_WAITOK | Z_ZERO);
		dgram = kalloc_data(DGRAM_SIZE, Z_WAITOK | Z_ZERO);
		txbuf = kalloc_data(4096, Z_WAITOK | Z_ZERO);
		rxbuf = kalloc_data(4096, Z_WAITOK | Z_ZERO);
	}
	stream_len = dgram_len = 0;
	session_on = false;
	tx_seq = rx_next = chip_ack = 0;
	ack_owed = false;
	if (!stream || !dgram || !txbuf || !rxbuf) {
		return;
	}
	pin_mode(pin_peric0 + GPP2, PIN_AP2GNSS, 1, 0);         /* an output, low (Android's gnss_spi_int) */
	ap2gnss(0);
	pin_mode(pin_far + GPA5, PIN_GNSS2AP, 0, 1);            /* an input, pulled down (Android: its interrupt) */
	if (!spi_setup()) {
		printf("gnss: 1: the SPI controller keeps nothing written (its clock?): off\n");
		return;
	}
	gnss_state = 1;
	printf("gnss: 1: the link set up (GNSS2AP %d; the crystal divided by %u, feedback delay %u)\n", gnss2ap(), spi_div + 1, spi_fb);
	if (steps < 2) {
		return;
	}
	t = now_ms();
	zuma_gnss_state = 0;
	zuma_gnss_wanted = 1;
	while (zuma_gnss_state != 2) {
		if (zuma_gnss_state < 0 || now_ms() - t > 60000) {
			printf("gnss: 2: the modem did not start the receiver (state %d): off\n", zuma_gnss_state);
			return;
		}
		sleep_ms(100);
	}
	{
		uint32_t highs = 0;

		for (int k = 0; k < 100; k++) {
			highs += (uint32_t)gnss2ap();
			sleep_ms(3);
		}
		printf("gnss: 2: the modem has started the chip (GNSS2AP high in %u of 100 looks over 0.3 s; the pins: gpp2 CON 0x%08x DAT 0x%02x, "
		    "gpa5 CON 0x%08x DAT 0x%02x PUD 0x%08x)\n", highs, rd(pin_peric0 + GPP2), rd(pin_peric0 + GPP2 + 4) & 0xff, rd(pin_far + GPA5),
		    rd(pin_far + GPA5 + 4) & 0xff, rd(pin_far + GPA5 + 8));
	}
	link_poll(200);
	stream_len = 0;
	for (int k = 0; k < 10 && chip_ack != 1; k++) {
		stream_len = 0;
		rx_next = 0;
		chpp_frame_out(0, 0x10, 0, config, sizeof(config));
		link_poll(400);
	}
	if (chip_ack != 1) {
		printf("gnss: 2: no answer to the transport's reset (%u frames in, %u resets asked): off\n", frames_in, resets_in);
		return;
	}
	tx_seq = 1;
	(void)chpp_send(discover, sizeof(discover), "discovery");
	link_poll(200);
	(void)chpp_send(timesync, sizeof(timesync), "time sync");
	link_poll(200);
	if (!chpp_send(open_, sizeof(open_), "the service's opening")) {
		return;
	}
	link_poll(300);
	gnss_state = 2;
	printf("gnss: 2: CHPP open (%u responses)\n", app_responses);
	if (steps < 3) {
		return;
	}
	script_send();
	gnss_state = 3;
	for (uint64_t said = now_ms();;) {
		bool want = session_wanted || now_ms() < session_until;

		if (want != session_on) {
			session_send(want);
		}
		if (session_on) {
			link_poll(200);
		} else {
			link_receive();
			if (ack_owed) {
				chpp_frame_out(0, 0, 0, NULL, 0);
			}
			sleep_ms(200);
		}
		if (gnss_send != 0) {
			gnss_send = 0;
			script_send();
		}
		if (session_on && now_ms() - said >= 60000) {
			said = now_ms();
			printf("gnss: a minute: %u frames in (%u out of order), %u out, %u resets asked, %u timeouts; %d reports, %d fixes\n",
			    frames_in, frames_bad_seq, frames_out, resets_in, link_timeouts, gnss_fix_seq, gnss_fixes);
		}
	}
}

static volatile SInt32 gnss_running;

static void
gnss_thread(__unused void *a, __unused wait_result_t w)
{
	gnss_run();
	OSDecrementAtomic(&gnss_running);
	thread_terminate(current_thread());
}

static int
gnss_run_sysctl SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	int value = gnss_state, error;
	thread_t thread;

	error = SYSCTL_OUT(req, &value, sizeof(value));
	if (error != 0 || req->newptr == USER_ADDR_NULL) {
		return error;
	}
	if ((error = proc_suser(req->p)) != 0 || (error = SYSCTL_IN(req, &value, sizeof(value))) != 0) {
		return error;
	}
	if (value < 1 || value > 3) {
		return EINVAL;
	}
	if (!OSCompareAndSwap(0, 1, (volatile UInt32 *)&gnss_running)) {
		return EBUSY;
	}
	if (spi == 0) {
		PE_parse_boot_argn("gnss_spidiv", &spi_div, sizeof(spi_div));
		PE_parse_boot_argn("gnss_fb", &spi_fb, sizeof(spi_fb));
		cmu = ml_io_map(CMU_PHYS, 0x2000);
		sysreg = ml_io_map(SYSREG_PHYS, 0x1000);
		pin_peric0 = ml_io_map(PIN_PERIC0_PHYS, 0x1000);
		pin_far = ml_io_map(PIN_FAR_ALIVE_PHYS, 0x1000);
		spi = ml_io_map(SPI_PHYS, 0x1000);
	}
	steps = (uint32_t)value;
	if (!spi || !cmu || !sysreg || !pin_peric0 || !pin_far || kernel_thread_start(gnss_thread, NULL, &thread) != KERN_SUCCESS) {
		gnss_running = 0;
		return ENOMEM;
	}
	thread_deallocate(thread);
	return 0;
}
SYSCTL_PROC(_kern_hakios, OID_AUTO, gps_run, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_ANYBODY | CTLFLAG_LOCKED, NULL, 0, gnss_run_sysctl, "I",
    "root: the GNSS receiver's steps 1 to N now (the modem running); read: its state");
