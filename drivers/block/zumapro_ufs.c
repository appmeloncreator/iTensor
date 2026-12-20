// SPDX-License-Identifier: GPL-2.0+
/*
 * zumapro (Google Tensor G4, Pixel 9 Pro "caiman") UFS for HakiOS's U-Boot.
 *
 * Google's bootloader (ABL) shuts the storage down before it starts us: START STOP UNIT POWER DOWN, Hibern8,
 * the device's VCC (gpp0-1) driven low, the refclk pad left as a GPIO. This driver undoes that and brings the
 * link up again (the cold re-init of caiman-xnu's shim/ufsinit_zuma.c, itself after PixOS's gs101 shim and
 * Linux ufs-exynos.c / phy-zumapro-ufs.c), then serves LUN 0 as a U-Boot block device. U-Boot's EFI layer
 * makes it an EFI Block I/O, and the HakiOS loader serves the kernel's /dev/ufs_* from it (ufs=2).
 *
 * The host's DMA is fenced (S2MPU) to the bootloader's own area: descriptors and a 1 MiB bounce buffer go on
 * the page where ABL kept its request list (inside reserved abl@f8800000), as caiman-xnu's tegu_ufs.c does.
 *
 * Two things can be written, and submit() checks each WRITE(10) against them right before the doorbell: HakiOS's
 * own store inside userdata (ZP_STORE_FROM on), and devinfo's one block, to mark the running slot successful
 * (zp_devinfo_mark). Nothing else on the device is.
 *
 *   zpufs init    bring the storage up and create the block device (once)
 *   zpufs info    what the host and the device say
 *   zpufs devinfo the boot slots' record read, and the active slot marked successful if it is not
 */
#include <blk.h>
#include <malloc.h>
#include <command.h>
#include <cpu_func.h>
#include <dm.h>
#include <dm/device-internal.h>
#include <dm/lists.h>
#include <log.h>
#include <linux/delay.h>
#include <linux/errno.h>
#include <time.h>
#include <asm/io.h>
#include <asm/system.h>
#include <asm/cache.h>
#include <dm/root.h>
#include <env.h>
#include <efi_loader.h>
#include <stdarg.h>
#include <vsprintf.h>

#define HCI	0x13200000UL
#define VS	0x13201100UL
#define UNIPRO	0x13280000UL
#define PMA	0x13204000UL
#define SYSREG	0x13020000UL
#define GPH5	0x13060000UL		/* pinctrl_hsi2ufs: gph5-0 refclk, gph5-1 RST_n, function 2 */
#define GPP0	0x10840000UL		/* pinctrl_peric0 gpp0-1: the device's VCC, active high */
#define PMU_UFS_ISO 0x15463EC0UL	/* secure: read only */

#define ABL_LO	0xf8800000ull		/* reserved abl@f8800000, 32 MiB on zumapro */
#define ABL_HI	0xfa800000ull

#define BLOCK		4096u
#define BOUNCE_SIZE	(1u << 20)
#define DMA_UTRL	0x0000
#define DMA_UCD		0x1000
#define DMA_BOUNCE	0x10000
#define DMA_SIZE	(DMA_BOUNCE + BOUNCE_SIZE)
#define PRDT_MAX	(BOUNCE_SIZE / BLOCK)

struct ufsphy_row { u8 trsv; u16 off; u8 val; };
/* Linux drivers/phy/samsung/phy-zumapro-ufs.c (from Google's GPL zuma/ufs-cal.h), as caiman-xnu's shim */
static const struct ufsphy_row zp_phy_pre_init[] = {
	{ 0, 0x050, 0x08 }, { 0, 0x005, 0x19 }, { 0, 0x00b, 0x44 }, { 0, 0x00c, 0xc4 },
	{ 0, 0x00d, 0xc3 }, { 0, 0x00f, 0x88 }, { 0, 0x016, 0x1a }, { 0, 0x019, 0x04 },
	{ 0, 0x054, 0x88 }, { 0, 0x067, 0x4c }, { 0, 0x068, 0x4c },
	{ 1, 0x201, 0x44 }, { 1, 0x202, 0x44 }, { 1, 0x203, 0x00 }, { 1, 0x204, 0x18 },
	{ 1, 0x205, 0xc0 }, { 1, 0x207, 0x1c }, { 1, 0x2ec, 0x8c }, { 1, 0x27c, 0xd0 },
	{ 1, 0x288, 0xfa }, { 1, 0x289, 0x60 }, { 1, 0x234, 0x30 }, { 1, 0x239, 0x05 },
	{ 1, 0x23d, 0x05 }, { 1, 0x24d, 0x1a }, { 1, 0x24e, 0x12 }, { 1, 0x24f, 0x5e },
	{ 1, 0x259, 0x2a }, { 1, 0x260, 0x54 }, { 1, 0x266, 0x54 }, { 1, 0x273, 0x00 },
	{ 1, 0x274, 0x00 }, { 1, 0x2ab, 0x00 }, { 1, 0x2ac, 0x02 },
	{ 0, 0x050, 0x0c }, { 0, 0x050, 0x00 },
};
#define ZP_CAL_DONE	0xC74u
#define ZP_LANE_STRIDE	0x800u

struct utrd { u32 dw0, dw1, dw2, dw3, ucdba, ucdbau, resp, prdt; };
struct ucd {
	u8 cmd[512];
	u8 resp[512];
	struct { u32 lo, hi, rsvd, dbc; } prdt[PRDT_MAX];
};

enum upiu { UPIU_NOP_OUT = 0x00, UPIU_COMMAND = 0x01, UPIU_QUERY = 0x16 };

static struct {
	u64 dma;		/* PA = VA */
	int dword;		/* UTRD offsets/lengths in DWORDs (1) or bytes (0) */
	u8 qflag, tag;
	u32 sense, status;
	u64 blocks;		/* LUN 0 */
	int fails;
	int state;		/* 0 not tried, 1 up, -1 failed */
	struct udevice *blk;
	int writing;		/* submit(): this command is a WRITE(10), inside the window */
	u8 lun;			/* the logical unit commands go to: 0 but while devinfo is looked for (zp_devinfo) */
	u8 di_lun;		/* devinfo's one block, the only other write there is (zp_devinfo); di_lba 0: none */
	u32 di_lba;
	u64 w_lo, w_hi;		/* the only LBAs a write may reach: userdata's store area; 0, 0: none */
} zp;

/*
 * Writes: only into userdata, and only from 8 GiB into it on: where HakiOS's var_store keeps /private/var between
 * boots (two 2 GiB slots; the loader offers that partition to the kernel as "darwin"). The iOS system image is at the
 * start of userdata (4.5 GB) and is never reached. userdata's place is checked against the one caiman-xnu found on
 * this phone ("userdata" on LUN 0: first block 0x2561e6, 112098 MiB) before any write is allowed.
 */
#define ZP_USERDATA_FIRST	0x2561e6ull
#define ZP_USERDATA_BLOCKS	28697109ull		/* 0x1b5e215000 bytes */
#define ZP_STORE_FROM		2097152ull		/* userdata's block 2097152: 8 GiB in */

static char zp_why[120];

/* printf, and the message kept: the last one is what the loader is told (env zpufs, bootargs) */
static void zpf(const char *fmt, ...)
{
	va_list ap;

	va_start(ap, fmt);
	vsnprintf(zp_why, sizeof(zp_why), fmt, ap);
	va_end(ap);
	puts(zp_why);
}

static inline u32 rd(ulong a) { return readl((void __iomem *)a); }
static inline void wr(ulong a, u32 v) { writel(v, (void __iomem *)a); }

static int poll_reg(ulong a, u32 mask, u32 want, u32 us)
{
	ulong start = timer_get_us();

	while ((rd(a) & mask) != want)
		if (timer_get_us() - start > us)
			return -ETIMEDOUT;
	return 0;
}

/* UIC command: its result (0 ok), 0xffff on timeout */
static u32 uic(u32 op, u32 a1, u32 a3, u32 *out)
{
	if (poll_reg(HCI + 0x30, 0x8, 0x8, 500000))	/* HCS.UCRDY */
		return 0xffff;
	wr(HCI + 0x94, a1);
	wr(HCI + 0x98, 0);
	wr(HCI + 0x9C, a3);
	wr(HCI + 0x20, 0x400);				/* IS.UCCS */
	dsb();
	wr(HCI + 0x90, op);
	if (poll_reg(HCI + 0x20, 0x400, 0x400, 500000))
		return 0xffff;
	u32 r = rd(HCI + 0x98) & 0xff;
	if (out)
		*out = rd(HCI + 0x9C);
	wr(HCI + 0x20, 0x400);
	return r;
}

static void dme_set(u32 attr, u32 sel, u32 v)
{
	if (uic(0x02, attr << 16 | sel, v, NULL))
		zp.fails++;
}

static u32 dme_get(u32 attr, u32 sel)
{
	u32 v = 0;

	if (uic(0x01, attr << 16 | sel, 0, &v))
		zp.fails++;
	return v;
}

#define MIB_RX(l) (4 + (l))

/* stop, host SW reset, device RST_n pulse, HCE */
static int host_enable(void)
{
	for (int t = 0; t < 3; t++) {
		wr(HCI + 0x34, 0);
		poll_reg(HCI + 0x34, 1, 0, 1000);
		u32 misc = rd(VS + 0xB4);
		wr(VS + 0xB4, misc & ~0x10u);
		wr(VS + 0x50, 0x3);			/* SW_RST */
		poll_reg(VS + 0x50, 0xffffffff, 0, 1000);
		wr(VS + 0xB4, misc);
		wr(VS + 0x70, 0);			/* device RST_n */
		udelay(5);
		wr(VS + 0x70, 1);
		wr(HCI + 0x34, 1);			/* HCE */
		udelay(1000);
		if (!poll_reg(HCI + 0x34, 1, 1, 50000)) {
			wr(HCI + 0x24, rd(HCI + 0x24) | 0x470);
			wr(VS + 0xB4, rd(VS + 0xB4) | 0x10);
			return 0;
		}
	}
	return -EIO;
}

static int prelink(u32 comp)
{
	zp.fails = 0;
	wr(VS + 0x7C, 0x80002020);
	wr(VS + 0x80, 0x80000007);
	wr(VS + 0x84, 0x80000017);
	wr(VS + 0xB0, rd(VS + 0xB0) & ~0x1Fu);
	wr(VS + 0xB4, rd(VS + 0xB4) & ~0xF0u);
	dme_set(0x1564, 0, 0xff);
	dme_set(0x956a, 0, 0x90913C1C);
	dme_set(0x956d, 0, 0xE01C115F);
	if (comp < 40 || comp > 320) {
		zpf("zpufs: UniPro clock divider %u from the bootloader is not plausible\n", comp);
		return 2;
	}
	u64 mclk = 16000000000ULL / comp;
	u32 period = (u32)(1000000000ULL / mclk + ((1000000000ULL % mclk) > (mclk / 2)));
	u32 rx_lr = (u32)(1000ULL * mclk / 1000000), tx_lr = (u32)(3200ULL * mclk / 1000000);

	wr(UNIPRO + 0x44, comp);
	u32 lrx = dme_get(0x1540, 0), ltx = dme_get(0x1520, 0);
	if (lrx != 2 || ltx != 2) {
		zpf("zpufs: lanes rx %u tx %u, 2 and 2 expected\n", lrx, ltx);
		return 3;
	}
	dme_set(0x200, 0, 0x40);
	dme_set(0x202, 0, 0x22);
	for (u32 l = 0; l < lrx; l++) {
		dme_set(0x12, MIB_RX(l), period);
		dme_set(0x11, MIB_RX(l), 0);
		dme_set(0x1B, MIB_RX(l), rx_lr >> 16 & 0xff);
		dme_set(0x1C, MIB_RX(l), rx_lr >> 8 & 0xff);
		dme_set(0x1D, MIB_RX(l), rx_lr & 0xff);
		dme_set(0x2f, MIB_RX(l), 0x79);
		dme_set(0x84, MIB_RX(l), 0x1);
		dme_set(0x25, MIB_RX(l), 0xf6);
	}
	for (u32 l = 0; l < ltx; l++) {
		dme_set(0xAA, l, period);
		dme_set(0xA9, l, 0x02);
		dme_set(0xAB, l, tx_lr >> 16 & 0xff);
		dme_set(0xAC, l, tx_lr >> 8 & 0xff);
		dme_set(0xAD, l, tx_lr & 0xff);
		dme_set(0x04, l, 1);
		dme_set(0x7F, l, 0);
	}
	dme_set(0x200, 0, 0);
	dme_set(0x155E, 0, 0);
	dme_set(0x3000, 0, 0);
	dme_set(0x3001, 0, 1);
	dme_set(0x4021, 0, 1);
	dme_set(0x4020, 0, 1);
	if (zp.fails) {
		zpf("zpufs: %d DME_SETs failed before the link\n", zp.fails);
		return 4;
	}
	for (unsigned int i = 0; i < ARRAY_SIZE(zp_phy_pre_init); i++) {
		const struct ufsphy_row *r = &zp_phy_pre_init[i];

		wr(PMA + ((u32)r->off << 2), r->val);
		if (r->trsv)
			wr(PMA + (((u32)r->off + 0x200) << 2), r->val);
	}
	for (u32 l = 0; l < lrx; l++)
		if (poll_reg(PMA + ZP_CAL_DONE + l * ZP_LANE_STRIDE, 1, 1, 40000)) {
			zpf("zpufs: PHY calibration of lane %u did not finish\n", l);
			return 5;
		}
	return 0;
}

static int cold_init(u32 comp)
{
	if (!(rd(PMU_UFS_ISO) & 1)) {
		zpf("zpufs: the UFS PHY is still isolated (PMU 0x%x): not touching it\n", rd(PMU_UFS_ISO));
		return 1;
	}
	u32 shr = rd(SYSREG + 0x710), acg = rd(VS + 0x100);

	if ((shr & 3) != 3)
		wr(SYSREG + 0x710, shr | 3);
	if (acg & 1)
		wr(VS + 0x100, acg & ~1u);
	/* pads: refclk and RST_n back to function 2 */
	u32 con = rd(GPH5), pud = rd(GPH5 + 0x8), drv = rd(GPH5 + 0xC);
	if ((con & 0xff) != 0x22) {
		wr(GPH5, (con & ~0xffu) | 0x22);
		wr(GPH5 + 0x8, pud & ~0xffu);
		wr(GPH5 + 0xC, (drv & ~0xfu) | 0x2);
		dsb();
		udelay(100);
	}
	/* VCC: gpp0-1 output high */
	con = rd(GPP0);
	u32 dat = rd(GPP0 + 0x4);
	if (((con >> 4) & 0xf) != 1 || !(dat & 2)) {
		wr(GPP0 + 0x4, dat | 2);
		wr(GPP0, (con & ~0xf0u) | 0x10);
		dsb();
		mdelay(10);
	}
	if (host_enable()) {
		zpf("zpufs: the host controller did not enable\n");
		return 2;
	}
	int up = 0;
	for (int t = 0; t < 3 && !up; t++) {
		if (t && host_enable())
			return 6;
		int rc = prelink(comp);
		if (rc)
			return 10 + rc;
		u32 r = uic(0x16, 0, 0, NULL);		/* DME_LINKSTARTUP */
		up = r == 0 && (rd(HCI + 0x30) & 1);
	}
	if (!up) {
		zpf("zpufs: link down (IS 0x%x, PA 0x%x, DL 0x%x)\n", rd(HCI + 0x20), rd(HCI + 0x38),
		       rd(HCI + 0x3C));
		return 7;
	}
	zp.fails = 0;
	u32 crx = dme_get(0x1561, 0), ctx = dme_get(0x1581, 0), peer = 0;
	u32 r = uic(0x03, 0x1587u << 16, 0, &peer);	/* DME_PEER_GET */
	if (r || crx != 2 || ctx != 2) {
		zpf("zpufs: link up, but the device does not answer (rx %u tx %u peer %u)\n", crx, ctx, r);
		return 8;
	}
	return 0;
}

static int post_link(void)
{
	static const u32 adapt[] = { 0x3348, 0x334c };

	for (unsigned int i = 0; i < 2; i++) {
		u32 v = rd(UNIPRO + adapt[i]);

		if (v & 0x80) {
			if ((v & 0x7f) < 2)
				wr(UNIPRO + adapt[i], 0x82);
		} else {
			wr(UNIPRO + adapt[i], v | 3);
		}
	}
	zp.fails = 0;
	dme_set(0x4020, 0, 0);
	dme_set(0x3000, 0, 0);
	dme_set(0x3001, 0, 1);
	dme_set(0x4021, 0, 1);
	dme_set(0x4022, 0, 0);
	dme_set(0x4025, 0, 0x6);
	dme_set(0x4023, 0, 0);
	dme_set(0x4020, 0, 1);
	wr(VS + 0x8C, rd(VS + 0x8C) | 1u << 16);
	wr(VS + 0x60, 0xa);
	wr(VS + 0x00, 12);			/* TXPRDT_ENTRY_SIZE: 4 KiB */
	wr(VS + 0x04, 12);			/* RXPRDT_ENTRY_SIZE */
	wr(VS + 0x40, 0xfffffffeu);		/* nexus: slot 0 device management, the rest SCSI */
	wr(VS + 0x44, 0xf);
	wr(VS + 0x6C, 0xf);
	dme_set(0x9529, 0, 1);
	dme_set(0x15AA, 0, 6);
	dme_set(0x9529, 0, 0);
	dme_set(0x15A8, 0, 3);
	dme_set(0x15A7, 0, 0x20);
	wr(VS + 0x6C, 0x98000003);
	dme_set(0x9529, 0, 1);
	dme_set(0x15A4, 0, 0x3e8);
	dme_set(0x9529, 0, 0);
	(void)rd(HCI + 0x38);
	wr(HCI + 0x20, rd(HCI + 0x20));
	return zp.fails;
}

static void dma_flush(u64 off, u32 len)
{
	u64 s = (zp.dma + off) & ~(u64)(ARCH_DMA_MINALIGN - 1);
	u64 e = ALIGN(zp.dma + off + len, ARCH_DMA_MINALIGN);

	flush_dcache_range(s, e);
}

static void dma_inval(u64 off, u32 len)
{
	u64 s = (zp.dma + off) & ~(u64)(ARCH_DMA_MINALIGN - 1);
	u64 e = ALIGN(zp.dma + off + len, ARCH_DMA_MINALIGN);

	invalidate_dcache_range(s, e);
}

/*
 * One request. NOP OUT and the query go in slot 0 (device management), SCSI commands in slot 1; data (reads
 * only) lands in the bounce buffer. 0 ok, 1 timeout, 2 OCS, 3 wrong response, 4 check condition, 5 refused,
 * 6 query failed.
 */
static int submit(enum upiu type, const u8 *cdb, unsigned int cdb_len, u32 len)
{
	unsigned int slot = type == UPIU_COMMAND ? 1 : 0;
	u32 bit = 1u << slot;
	struct utrd *t = (struct utrd *)(uintptr_t)(zp.dma + DMA_UTRL) + slot;
	struct ucd *u = (struct ucd *)(uintptr_t)(zp.dma + DMA_UCD);
	u64 ucd_pa = zp.dma + DMA_UCD, bounce = zp.dma + DMA_BOUNCE;
	unsigned int nprd = (len + BLOCK - 1) / BLOCK;

	if (len > BOUNCE_SIZE)
		return 5;
	memset(t, 0, sizeof(*t));
	memset(u, 0, offsetof(struct ucd, prdt) + nprd * sizeof(u->prdt[0]));
	u->cmd[0] = type;
	u->cmd[1] = len ? (zp.writing ? 0x20 : 0x40) : 0x00;	/* write: data out; read: data in */
	u->cmd[2] = zp.lun;			/* LUN 0, or 1..7 while devinfo is looked for: never a well-known one */
	u->cmd[3] = ++zp.tag;
	if (type == UPIU_QUERY) {
		u->cmd[5] = cdb[0] == 0x06 ? 0x81 : 0x01;
		u->cmd[12] = cdb[0];		/* SET FLAG / READ FLAG */
		u->cmd[13] = 0x01;		/* fDeviceInit */
		cdb_len = 0;
	} else {
		u->cmd[12] = len >> 24;
		u->cmd[13] = len >> 16;
		u->cmd[14] = len >> 8;
		u->cmd[15] = len;
	}
	memcpy(&u->cmd[16], cdb, cdb_len);
	t->dw0 = (1u << 28) | ((len ? (zp.writing ? 1u : 2u) : 0u) << 25) | (1u << 24);
	t->dw2 = 0x0f;
	t->ucdba = (u32)ucd_pa;
	t->ucdbau = (u32)(ucd_pa >> 32);
	t->resp = zp.dword ? ((512u / 4) << 16 | (512u / 4)) : (512u << 16 | 512u);
	if (len) {
		t->prdt = zp.dword ? ((1024u / 4) << 16 | nprd) : (1024u << 16 | 16 * nprd);
		for (unsigned int i = 0, off = 0; off < len; i++, off += BLOCK) {
			u->prdt[i].lo = (u32)(bounce + off);
			u->prdt[i].hi = (u32)((bounce + off) >> 32);
			u->prdt[i].dbc = (len - off < BLOCK ? len - off : BLOCK) - 1;
		}
	}
	/* check what the controller will fetch: reads, and a WRITE(10) only inside the window */
	{
		u8 op = u->cmd[16], fl = u->cmd[1];
		int op_ok = op == 0x00 || op == 0x25 || op == 0x28 || (op == 0x35 && len == 0);	/* + SYNCHRONIZE CACHE(10): no data */
		int q_ok = type == UPIU_QUERY && (u->cmd[12] == 0x05 || u->cmd[12] == 0x06) && u->cmd[13] == 0x01;
		u64 wl = (u64)u->cmd[18] << 24 | u->cmd[19] << 16 | u->cmd[20] << 8 | u->cmd[21];
		u32 wn = u->cmd[23] << 8 | u->cmd[24];
		int w_cmd = zp.writing && type == UPIU_COMMAND && op == 0x2a && (fl & 0x20) && !(fl & 0x40) &&
			    ((t->dw0 >> 25) & 3u) == 1u && wn != 0 && len == wn * BLOCK;
		int w_ok = w_cmd && ((zp.lun == 0 && zp.w_lo != 0 && wl >= zp.w_lo && wl + wn <= zp.w_hi) ||
				     (zp.di_lba != 0 && zp.lun == zp.di_lun && zp.lun != 0 && wl == zp.di_lba && wn == 1));

		if (zp.lun > 7)
			return 5;
		if (!w_ok && ((fl & 0x20) || ((t->dw0 >> 25) & 3u) == 1u ||
			      !(type == UPIU_NOP_OUT || q_ok || (type == UPIU_COMMAND && op_ok))))
			return 5;
	}
	dma_flush(DMA_UTRL, 0x1000);
	dma_flush(DMA_UCD, offsetof(struct ucd, prdt) + nprd * sizeof(u->prdt[0]));
	if (len && zp.writing)
		dma_flush(DMA_BOUNCE, len);	/* the data to write, out to memory for the controller */
	else if (len)
		dma_inval(DMA_BOUNCE, len);
	dsb();
	wr(HCI + 0x58, bit);			/* UTRLDBR */
	ulong start = timer_get_us();
	while (rd(HCI + 0x58) & bit) {
		if (timer_get_us() - start > 2000000) {
			wr(HCI + 0x5C, ~bit);		/* UTRLCLR: 0 clears */
			return 1;
		}
	}
	dsb();
	wr(HCI + 0x20, rd(HCI + 0x20));
	dma_inval(DMA_UTRL, 0x1000);
	dma_inval(DMA_UCD, 1024);
	if (len && !zp.writing)
		dma_inval(DMA_BOUNCE, len);
	u32 ocs = t->dw2 & 0xff;
	if (ocs == 7 && (u->resp[6] || u->resp[7]))
		ocs = 0;
	if (ocs)
		return 2;
	u8 want = type == UPIU_NOP_OUT ? 0x20 : type == UPIU_QUERY ? 0x36 : 0x21;
	if (u->resp[0] != want)
		return 3;
	if (type == UPIU_QUERY) {
		zp.qflag = u->resp[23] & 1;
		return u->resp[6] ? 6 : 0;
	}
	if (u->resp[7]) {
		zp.sense = (u32)(u->resp[36] & 0xf) << 16 | (u32)u->resp[46] << 8 | u->resp[47];
		zp.status = u->resp[7];
		return 4;
	}
	return 0;
}

static int read10(u32 lba, u32 n)
{
	u8 cdb[10] = { 0x28, 0, lba >> 24, lba >> 16, lba >> 8, lba, 0, n >> 8, n, 0 };
	int rc = 4;

	for (int i = 0; i < 3 && rc == 4; i++)	/* a unit attention now and then */
		rc = submit(UPIU_COMMAND, cdb, 10, n * BLOCK);
	return rc;
}

/*
 * WRITE(10), the data in the bounce buffer; refused outside the window. No FUA: the device's write cache takes it,
 * and flush_blocks (SYNCHRONIZE CACHE) puts it on the flash -- the loader asks for that after every write of the
 * archive, and the data volume's file system when its journal needs it (FUA on every write: 7-9 MB/s).
 */
static int write10(u32 lba, u32 n)
{
	u8 cdb[10] = { 0x2a, 0x00, lba >> 24, lba >> 16, lba >> 8, lba, 0, n >> 8, n, 0 };
	int rc = 4;

	if (zp.w_lo == 0 || n == 0 || lba < zp.w_lo || (u64)lba + n > zp.w_hi)
		return 5;
	zp.writing = 1;
	for (int i = 0; i < 3 && rc == 4; i++)
		rc = submit(UPIU_COMMAND, cdb, 10, n * BLOCK);
	zp.writing = 0;
	return rc;
}

/* userdata in the partition table, where it was found before: then its store area is the window for writes */
static void zp_find_window(void)
{
	const u8 *b = (const u8 *)(uintptr_t)(zp.dma + DMA_BOUNCE);
	u64 entries;
	u32 count, size, nblk;

	zp.w_lo = zp.w_hi = 0;
	if (read10(1, 1) || memcmp(b, "EFI PART", 8)) {
		zpf("zpufs: no partition table at block 1: no writes\n");
		return;
	}
	entries = *(const u64 *)(b + 72);
	count = *(const u32 *)(b + 80);
	size = *(const u32 *)(b + 84);
	if (size < 128 || size > 4096 || count == 0 || count > 256 || entries > 0xffffffffull) {
		zpf("zpufs: the partition table's header is not one this knows: no writes\n");
		return;
	}
	nblk = (count * size + BLOCK - 1) / BLOCK;
	if (read10((u32)entries, nblk)) {
		zpf("zpufs: the partition table could not be read: no writes\n");
		return;
	}
	for (u32 i = 0; i < count; i++) {
		const u8 *e = b + i * size;
		static const char name[] = "userdata";
		u64 first = *(const u64 *)(e + 32), last = *(const u64 *)(e + 40);
		int match = 1;

		for (unsigned j = 0; j < sizeof(name); j++)
			if (e[56 + 2 * j] != (u8)name[j] || e[57 + 2 * j] != 0)
				match = 0;
		if (!match)
			continue;
		if (first != ZP_USERDATA_FIRST || last - first + 1 != ZP_USERDATA_BLOCKS) {
			zpf("zpufs: userdata is at %llu, %llu blocks, not where it was: no writes\n", first, last - first + 1);
			return;
		}
		zp.w_lo = first + ZP_STORE_FROM;
		zp.w_hi = last + 1;
		printf("zpufs: writes allowed in userdata's store area only: blocks %llu to %llu\n", zp.w_lo, zp.w_hi - 1);
		return;
	}
	zpf("zpufs: no userdata in the partition table: no writes\n");
}

static int bring_up(void)
{
	u64 abl = ((u64)rd(HCI + 0x54) << 32) | rd(HCI + 0x50);
	u32 comp = rd(UNIPRO + 0x44);
	int rc;

	zp.dma = abl & ~0xfffull;
	if (zp.dma < ABL_LO || zp.dma + DMA_SIZE > ABL_HI) {
		zpf("zpufs: the bootloader's request list 0x%llx is not in abl@f8800000; using 0xf9000000\n", abl);
		zp.dma = 0xf9000000ull;
	}
	zpf("zpufs: DMA at 0x%llx (the bootloader's), UniPro divider %u\n", zp.dma, comp);
	rc = cold_init(comp);
	if (rc) {
		printf("zpufs: cold init failed (%d)\n", rc);	/* (the step's own message is what is kept) */
		return -EIO;
	}
	memset((void *)(uintptr_t)zp.dma, 0, DMA_SIZE);
	flush_dcache_range(zp.dma, zp.dma + DMA_SIZE);
	rc = post_link();
	if (rc)
		zpf("zpufs: %d DME_SETs failed after the link (going on)\n", rc);
	wr(HCI + 0x60, 0);
	wr(HCI + 0x50, (u32)(zp.dma + DMA_UTRL));
	wr(HCI + 0x54, (u32)((zp.dma + DMA_UTRL) >> 32));
	dsb();
	wr(HCI + 0x60, 1);
	dsb();
	if (rd(HCI + 0x50) != (u32)(zp.dma + DMA_UTRL) || !(rd(HCI + 0x60) & 1)) {
		zpf("zpufs: the host did not take the request list\n");
		return -EIO;
	}
	rc = 1;
	for (int g = 0; g < 2 && rc; g++) {
		zp.dword = g == 0;
		for (int i = 0; i < 3 && rc; i++)
			rc = submit(UPIU_NOP_OUT, NULL, 0, 0);
	}
	if (rc) {
		zpf("zpufs: NOP OUT failed (%d)\n", rc);
		return -EIO;
	}
	{
		static const u8 setf[1] = { 0x06 }, readf[1] = { 0x05 };
		ulong start = timer_get_us();

		submit(UPIU_QUERY, setf, 1, 0);
		do {
			rc = submit(UPIU_QUERY, readf, 1, 0);
		} while (!rc && zp.qflag && timer_get_us() - start < 5000000);
		if (rc || zp.qflag)
			zpf("zpufs: fDeviceInit did not clear (%d, %u); going on\n", rc, zp.qflag);
	}
	static const u8 tur[6] = { 0 }, cap10[10] = { 0x25 };

	rc = 4;
	for (int i = 0; i < 5 && rc == 4; i++)
		rc = submit(UPIU_COMMAND, tur, 6, 0);
	rc = 4;
	for (int i = 0; i < 3 && rc == 4; i++)
		rc = submit(UPIU_COMMAND, cap10, 10, 8);
	if (rc) {
		zpf("zpufs: READ CAPACITY failed (%d, status 0x%x sense 0x%x)\n", rc, zp.status, zp.sense);
		return -EIO;
	}
	const u8 *b = (const u8 *)(uintptr_t)(zp.dma + DMA_BOUNCE);
	u32 last = b[0] << 24 | b[1] << 16 | b[2] << 8 | b[3];
	u32 bsz = b[4] << 24 | b[5] << 16 | b[6] << 8 | b[7];

	if (bsz != BLOCK) {
		zpf("zpufs: block size %u, 4096 expected\n", bsz);
		return -EIO;
	}
	zp.blocks = (u64)last + 1;
	zpf("zpufs: LUN 0: %llu blocks of 4 KiB (%llu MiB), read only but for userdata's store area (%s units)\n", zp.blocks,
	       zp.blocks >> 8, zp.dword ? "dword" : "byte");
	return 0;
}

/*
 * THE LINK'S SPEED. DME_LINKSTARTUP leaves a UFS link in its slowest mode, PWM gear 1 (a few Mbit/s a lane), and
 * nothing here had ever raised it: every read of iOS went at that speed. Linux's ufs-exynos.c for zumapro (its
 * pre_pwr_change, after gs101's) asks for no PHY tables for the change, only: PA_TxHSAdaptType 1, the three
 * PA_PWRModeUserData timeouts and UniPro's L2 timers, the DL layer's three timeouts, then the usual power mode
 * change (gears, lanes, terminations, series B, PA_PWRMode FAST/FAST) and the host's answer in HCS.UPMCRS.
 *
 * Checked before it is believed: a megabyte read before (in PWM) and after must be the same, and is timed both
 * ways (said on the loader's "uboot:" line). Anything else, and the link is brought up from the start again, as it
 * always was: slow, but what has worked. env zpufs_hs=0 skips it.
 */
static char zp_speed[48] = "PWM-G1";
static u32 zp_us_slow, zp_us_fast;

static u32 zp_timed_read(void)
{
	ulong t0 = timer_get_us();

	if (read10(0, BOUNCE_SIZE / BLOCK))
		return 0;
	return (u32)(timer_get_us() - t0);
}

static int zp_pmc(u32 gear)
{
	u32 hcs, st;

	zp.fails = 0;
	dme_set(0x15D4, 0, 1);			/* PA_TxHSAdaptType */
	dme_set(0x15B0, 0, 12000);		/* PA_PWRModeUserData0..2 */
	dme_set(0x15B1, 0, 32000);
	dme_set(0x15B2, 0, 16000);
	wr(UNIPRO + 0x7888, 8064);		/* DME_POWERMODE_REQ_LOCALL2TIMER0..2 */
	wr(UNIPRO + 0x788C, 28224);
	wr(UNIPRO + 0x7890, 20160);
	wr(UNIPRO + 0x78B8, 12000);		/* ... REMOTEL2TIMER0..2 */
	wr(UNIPRO + 0x78BC, 32000);
	wr(UNIPRO + 0x78C0, 16000);
	dme_set(0x2041, 0, 8064);		/* DL_FC0ProtectionTimeOutVal */
	dme_set(0x2042, 0, 28224);		/* DL_TC0ReplayTimeOutVal */
	dme_set(0x2043, 0, 20160);		/* DL_AFC0ReqTimeOutVal */
	dme_set(0x1583, 0, gear);		/* PA_RxGear */
	dme_set(0x1580, 0, 2);			/* PA_ActiveRxDataLanes */
	dme_set(0x1584, 0, 1);			/* PA_RxTermination */
	dme_set(0x1568, 0, gear);		/* PA_TxGear */
	dme_set(0x1560, 0, 2);			/* PA_ActiveTxDataLanes */
	dme_set(0x1569, 0, 1);			/* PA_TxTermination */
	dme_set(0x156A, 0, 2);			/* PA_HSSeries: B */
	if (zp.fails)
		return -1;
	wr(HCI + 0x20, 0x10);			/* IS.UPMS */
	if (uic(0x02, 0x1571u << 16, 0x11, NULL))	/* PA_PWRMode: FAST both ways */
		return -2;
	if (poll_reg(HCI + 0x20, 0x10, 0x10, 2000000))
		return -3;
	hcs = rd(HCI + 0x30);
	wr(HCI + 0x20, 0x10);
	st = (hcs >> 8) & 7;			/* HCS.UPMCRS: 1 PWR_LOCAL */
	return st == 1 ? 0 : -(int)(10 + st);
}

static void zp_go_fast(void)
{
	char *ref, *env = env_get("zpufs_hs");
	u32 lmax, pmax = 0, gear;
	int rc;

	if (env && env[0] == '0') {
		strcpy(zp_speed, "PWM-G1_(zpufs_hs=0)");
		return;
	}
	ref = malloc(BOUNCE_SIZE);
	zp_us_slow = ref ? zp_timed_read() : 0;
	if (!ref || !zp_us_slow) {
		strcpy(zp_speed, "PWM-G1_(no_test_read)");
		free(ref);
		return;
	}
	memcpy(ref, (void *)(uintptr_t)(zp.dma + DMA_BOUNCE), BOUNCE_SIZE);
	zp.fails = 0;
	lmax = dme_get(0x1587, 0);		/* PA_MaxRxHSGear, ours */
	if (uic(0x03, 0x1587u << 16, 0, &pmax))	/* ... and the device's */
		pmax = 0;
	gear = min3(lmax, pmax, 4u);
	if (zp.fails || gear == 0) {
		snprintf(zp_speed, sizeof(zp_speed), "PWM-G1_(max_gear_%u/%u)", lmax, pmax);
		free(ref);
		return;
	}
	rc = zp_pmc(gear);
	if (!rc) {
		static const u8 tur[6] = { 0 };
		int t = 4;

		for (int i = 0; i < 5 && t == 4; i++)
			t = submit(UPIU_COMMAND, tur, 6, 0);
		zp_us_fast = zp_timed_read();
		if (t || !zp_us_fast)
			rc = -20;
		else if (memcmp(ref, (void *)(uintptr_t)(zp.dma + DMA_BOUNCE), BOUNCE_SIZE))
			rc = -21;
	}
	free(ref);
	if (!rc) {
		snprintf(zp_speed, sizeof(zp_speed), "HS-G%uB_x2_1MiB_%ums_to_%uus", gear, zp_us_slow / 1000, zp_us_fast);
		printf("zpufs: link at HS-G%u series B, two lanes: 1 MiB in %u us (it was %u us)\n", gear, zp_us_fast,
		       zp_us_slow);
		return;
	}
	printf("zpufs: HS-G%u not taken (%d): the link brought up again, slow\n", gear, rc);
	if (bring_up()) {
		zp.state = -1;
		return;
	}
	snprintf(zp_speed, sizeof(zp_speed), "PWM-G1_(HS-G%u_failed_%d)_1MiB_%ums", gear, rc, zp_us_slow / 1000);
}

static ulong zp_blk_read(struct udevice *dev, lbaint_t start, lbaint_t blkcnt, void *buffer)
{
	u8 *out = buffer;
	lbaint_t done = 0;

	if (zp.state != 1 || start + blkcnt > zp.blocks || start + blkcnt > 0xffffffffull)
		return 0;
	while (done < blkcnt) {
		u32 n = min_t(lbaint_t, blkcnt - done, BOUNCE_SIZE / BLOCK);
		int rc = read10((u32)(start + done), n);

		if (rc) {
			zpf("zpufs: READ of %u blocks at %llu failed (%d)\n", n, (u64)(start + done), rc);
			return done;
		}
		memcpy(out + done * BLOCK, (void *)(uintptr_t)(zp.dma + DMA_BOUNCE), n * BLOCK);
		done += n;
	}
	return done;
}

/*
 * devinfo (12-14): Google's bootloader counts every start of a slot down (retry_count) until the
 * slot is marked successful, which Android's boot control does once it is up and HakiOS never did -- after three
 * starts the phone stopped in fastboot ("BL1 requested"). The record, as Google's gs-common bootctrl has it (facts
 * only): devinfo's first 128 bytes, u32 magic 0x49564544, u16 major, u16 minor (A/B data from 3.3 on), 40 bytes,
 * then per slot (a, b) u8 retry_count and a byte of flags (unbootable 1, successful 2, active 4, fastboot_ok 8) and
 * two unused. This looks for the partition on LUNs 1..7 (devinfo is not on LUN 0's table) and says what it holds in
 * env zpdi, which the loader hands to the kernel (uboot_di=). One byte of it may be written: zp_devinfo_mark().
 */
/*
 * The active slot marked successful in devinfo's block: its flags byte | 2 and nothing else, only if the record is
 * the one known (magic, 3.3+, exactly one slot active and that one bootable), one WRITE(10) of that block alone
 * (di_lun/di_lba, which submit() checks), the unit's cache flushed, the block read back and every byte compared.
 * Returns what to say after the record: "", ":ok" (marked), or why not.
 */
static const char *zp_devinfo_mark(u8 lun, u32 lba)
{
	u8 *b = (u8 *)(uintptr_t)(zp.dma + DMA_BOUNCE);
	static u8 want[BLOCK];
	u8 cdb[10] = { 0x35, 0, 0, 0, 0, 0, 0, 0, 0, 0 };
	int active, rc;

	if (*(const u32 *)b != 0x49564544 || ((u32)*(const u16 *)(b + 4) << 16 | *(const u16 *)(b + 6)) < 0x30003)
		return ":unknown";
	if (((b[49] ^ b[53]) & 4) == 0)
		return ":not1active";
	active = (b[49] & 4) ? 0 : 1;
	if (b[49 + 4 * active] & 1)
		return ":unbootable";
	if (b[49 + 4 * active] & 2)
		return "";			/* marked already: nothing written */
	memcpy(want, b, BLOCK);
	want[49 + 4 * active] |= 2;
	zp.di_lun = lun;
	zp.di_lba = lba;
	memcpy(b, want, BLOCK);
	zp.writing = 1;
	rc = 4;
	for (int i = 0; i < 3 && rc == 4; i++)
		rc = submit(UPIU_COMMAND, (const u8 [10]){ 0x2a, 0, lba >> 24, lba >> 16, lba >> 8, lba, 0, 0, 1, 0 }, 10, BLOCK);
	zp.writing = 0;
	zp.di_lba = 0;
	zp.di_lun = 0;
	if (rc)
		return ":wfail";
	submit(UPIU_COMMAND, cdb, 10, 0);	/* SYNCHRONIZE CACHE(10) of the unit */
	if (read10(lba, 1))
		return ":rbfail";
	if (memcmp(b, want, BLOCK))
		return ":rbdiff";
	return ":ok";
}

static void zp_devinfo(void)
{
	const u8 *b = (const u8 *)(uintptr_t)(zp.dma + DMA_BOUNCE);
	char said[96] = "di=none";

	for (u8 lun = 1; lun <= 7; lun++) {
		u64 entries, found = 0;
		u32 count, size, nblk;

		zp.lun = lun;
		if (read10(1, 1) || memcmp(b, "EFI PART", 8))
			continue;
		entries = *(const u64 *)(b + 72);
		count = *(const u32 *)(b + 80);
		size = *(const u32 *)(b + 84);
		if (size < 128 || size > 4096 || count == 0 || count > 256 || entries > 0xffffffffull)
			continue;
		nblk = (count * size + BLOCK - 1) / BLOCK;
		if (read10((u32)entries, nblk))
			continue;
		for (u32 i = 0; i < count && !found; i++) {
			const u8 *e = b + i * size;
			static const char name[] = "devinfo";
			int match = 1;

			for (unsigned j = 0; j < sizeof(name); j++)
				if (e[56 + 2 * j] != (u8)name[j] || e[57 + 2 * j] != 0)
					match = 0;
			if (match)
				found = *(const u64 *)(e + 32);
		}
		if (!found)
			continue;
		if (found > 0xffffffffull || read10((u32)found, 1)) {
			snprintf(said, sizeof(said), "di=L%u@%llx:unread", lun, found);
			break;
		}
		snprintf(said, sizeof(said), "di=L%u@%llx:m%08x:v%u.%u:a%02x%02x:b%02x%02x", lun, found, *(const u32 *)b,
			 *(const u16 *)(b + 4), *(const u16 *)(b + 6), b[48], b[49], b[52], b[53]);
		strlcat(said, zp_devinfo_mark(lun, (u32)found), sizeof(said));
		break;
	}
	zp.lun = 0;
	env_set("zpdi", said);
	printf("zpufs: %s\n", said);
}

static ulong zp_blk_write(struct udevice *dev, lbaint_t start, lbaint_t blkcnt, const void *buffer)
{
	const u8 *in = buffer;
	lbaint_t done = 0;

	if (zp.state != 1 || zp.w_lo == 0 || start < zp.w_lo || start + blkcnt > zp.w_hi)
		return 0;	/* outside userdata's store area: never */
	while (done < blkcnt) {
		u32 n = min_t(lbaint_t, blkcnt - done, BOUNCE_SIZE / BLOCK);
		int rc;

		memcpy((void *)(uintptr_t)(zp.dma + DMA_BOUNCE), in + done * BLOCK, n * BLOCK);
		rc = write10((u32)(start + done), n);
		if (rc) {
			zpf("zpufs: WRITE of %u blocks at %llu failed (%d)\n", n, (u64)(start + done), rc);
			return done;
		}
		done += n;
	}
	return done;
}

static const struct blk_ops zp_blk_ops = {
	.read = zp_blk_read,
	.write = zp_blk_write,
};

U_BOOT_DRIVER(zumapro_ufs_blk) = {
	.name = "zumapro_ufs_blk",
	.id = UCLASS_BLK,
	.ops = &zp_blk_ops,
};

U_BOOT_DRIVER(zumapro_ufs) = {
	.name = "zumapro_ufs",
	.id = UCLASS_MISC,
};

static int zp_init(void)
{
	struct udevice *host;
	const char *step = "";
	int ret;

	if (zp.state)
		return zp.state == 1 ? 0 : -EIO;
	zp.state = -1;
	if (bring_up()) {
		for (char *c = zp_why; *c; c++) {
			if (*c == '\n')
				*c = 0;
			else if (*c == ' ')
				*c = '_';
		}
		env_set("zpufs", zp_why);
		return -EIO;
	}
	zp.state = 1;
	zp_go_fast();
	if (zp.state != 1) {
		env_set("zpufs", "down_after_HS_attempt");
		return -EIO;
	}
	zp_find_window();
	/* the block device straight under the root: no parent device of its own to bind and probe */
	host = dm_root();
	ret = host ? 0 : -ENODEV;
	if (ret)
		step = "dm_root";
	if (!ret) {
		ret = blk_create_devicef(host, "zumapro_ufs_blk", "lun0", UCLASS_UFS, 0, BLOCK, zp.blocks, &zp.blk);
		if (ret)
			step = "blk_create";
	}
	/*
	 * Not probed here: U-Boot's EFI layer makes an EFI disk of a block device when it is probed after EFI has
	 * started (EVT_DM_POST_PROBE; efi_disks_register() probes them all at bootefi). Probed now, it never would be.
	 */
	if (ret)
		zpf("zpufs: block device not created: %s %d\n", step, ret);
	{
		char v[64];

		if (ret)
			snprintf(v, sizeof(v), "up,%s_failed_%d", step, ret);
		else
			snprintf(v, sizeof(v), "up,LUN0_%llu_MiB,%s", zp.blocks >> 8, zp_speed);
		env_set("zpufs", v);
	}
	return ret;
}

/*
 * The disk handed to the EFI program (the HakiOS loader) directly: its own handle with EFI_BLOCK_IO_PROTOCOL,
 * reading through this driver. U-Boot's own efi_disk layer did not publish this device; the loader needs no
 * device path (it reads the GPT itself). Writes reach userdata's store area alone (zp_find_window).
 */
static struct efi_block_io_media zp_efi_media;
static struct efi_block_io zp_efi_bio;

static efi_status_t EFIAPI zp_efi_reset(struct efi_block_io *this, char extended)
{
	EFI_ENTRY("%p", this);
	return EFI_EXIT(EFI_SUCCESS);
}

static efi_status_t EFIAPI zp_efi_read(struct efi_block_io *this, u32 media_id, u64 lba, efi_uintn_t size,
				       void *buffer)
{
	efi_status_t ret = EFI_SUCCESS;

	EFI_ENTRY("%p %llx %zx", this, lba, size);
	if (size % BLOCK)
		ret = EFI_BAD_BUFFER_SIZE;
	else if (lba + size / BLOCK > zp.blocks)
		ret = EFI_INVALID_PARAMETER;
	else if (size && zp_blk_read(NULL, lba, size / BLOCK, buffer) != size / BLOCK)
		ret = EFI_DEVICE_ERROR;
	return EFI_EXIT(ret);
}

static efi_status_t EFIAPI zp_efi_write(struct efi_block_io *this, u32 media_id, u64 lba, efi_uintn_t size,
					void *buffer)
{
	efi_status_t ret = EFI_SUCCESS;

	EFI_ENTRY("%p %llx %zx", this, lba, size);
	if (size % BLOCK)
		ret = EFI_BAD_BUFFER_SIZE;
	else if (zp.w_lo == 0 || lba < zp.w_lo || lba + size / BLOCK > zp.w_hi)
		ret = EFI_WRITE_PROTECTED;	/* outside userdata's store area */
	else if (size && zp_blk_write(NULL, lba, size / BLOCK, buffer) != size / BLOCK)
		ret = EFI_DEVICE_ERROR;
	return EFI_EXIT(ret);
}

/* SYNCHRONIZE CACHE(10) of the whole unit: what the device holds of earlier writes, onto the flash */
static efi_status_t EFIAPI zp_efi_flush(struct efi_block_io *this)
{
	u8 cdb[10] = { 0x35, 0, 0, 0, 0, 0, 0, 0, 0, 0 };
	int rc = 4;

	EFI_ENTRY("%p", this);
	if (zp.state != 1)
		return EFI_EXIT(EFI_DEVICE_ERROR);
	for (int i = 0; i < 3 && rc == 4; i++)	/* a unit attention now and then */
		rc = submit(UPIU_COMMAND, cdb, 10, 0);
	return EFI_EXIT(rc == 0 ? EFI_SUCCESS : EFI_DEVICE_ERROR);
}

static int zp_efi_install(void)
{
	static efi_handle_t h;
	efi_status_t r;

	if (h)
		return 0;
	if (zp.state != 1 || !zp.blocks)
		return -ENODEV;
	r = efi_init_obj_list();
	if (r != EFI_SUCCESS) {
		zpf("zpufs: EFI not started (%lu)\n", r & ~EFI_ERROR_MASK);
		return -EIO;
	}
	zp_efi_media.media_id = 1;
	zp_efi_media.media_present = 1;
	zp_efi_media.read_only = zp.w_lo == 0;	/* writable only where the window is (see the top) */
	zp_efi_media.block_size = BLOCK;
	zp_efi_media.io_align = 8;
	zp_efi_media.last_block = zp.blocks - 1;
	zp_efi_media.logical_blocks_per_physical_block = 1;
	zp_efi_bio.revision = EFI_BLOCK_IO_PROTOCOL_REVISION2;
	zp_efi_bio.media = &zp_efi_media;
	zp_efi_bio.reset = zp_efi_reset;
	zp_efi_bio.read_blocks = zp_efi_read;
	zp_efi_bio.write_blocks = zp_efi_write;
	zp_efi_bio.flush_blocks = zp_efi_flush;
	r = efi_create_handle(&h);
	if (r == EFI_SUCCESS)
		r = efi_add_protocol(h, &efi_block_io_guid, &zp_efi_bio);
	if (r != EFI_SUCCESS) {
		zpf("zpufs: EFI Block I/O not installed (%lu)\n", r & ~EFI_ERROR_MASK);
		h = NULL;
		return -EIO;
	}
	{
		char v[80];

		snprintf(v, sizeof(v), "up,EFI_disk_installed,%s", zp_speed);
		env_set("zpufs", v);
	}
	return 0;
}

static int do_zpufs(struct cmd_tbl *cmdtp, int flag, int argc, char *const argv[])
{
	if (argc < 2)
		return CMD_RET_USAGE;
	if (!strcmp(argv[1], "init"))
		return zp_init() ? CMD_RET_FAILURE : CMD_RET_SUCCESS;
	if (!strcmp(argv[1], "devinfo")) {
		if (zp.state != 1)
			return CMD_RET_FAILURE;
		zp_devinfo();
		return CMD_RET_SUCCESS;
	}
	if (!strcmp(argv[1], "efi"))
		return zp_efi_install() ? CMD_RET_FAILURE : CMD_RET_SUCCESS;
	if (!strcmp(argv[1], "info")) {
		printf("zpufs: state %d, HCS 0x%x, IS 0x%x, UTRLBA 0x%x:%x, LUN 0 %llu blocks\n", zp.state,
		       rd(HCI + 0x30), rd(HCI + 0x20), rd(HCI + 0x54), rd(HCI + 0x50), zp.blocks);
		return CMD_RET_SUCCESS;
	}
	return CMD_RET_USAGE;
}

U_BOOT_CMD(zpufs, 2, 0, do_zpufs, "zumapro UFS (read only but for userdata's store area)",
	   "init - bring the storage up and create its block device\nzpufs efi - hand it to EFI programs\nzpufs info - state");
