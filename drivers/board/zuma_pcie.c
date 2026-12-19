/*
 * The PCIe link to the Pixel 9 Pro's (caiman, zumapro) Wi-Fi chip, the BCM4390: PCIe channel 1, a Samsung-wrapped
 * DesignWare root complex at 0x13120000, one lane. Channel 0 is the modem's and is never touched here. Included by
 * buttons.c beside zuma_touch.c and zuma_bt.c.
 *
 * Nothing is touched unless boot-arg zpcie=N asks; steps 1 to N are done, each says what it found:
 *   1  reads   the PHY's isolation in the PMU, the pins of gph3, the wrapper's link state
 *   2  writes  the pins: PERST# (gph3-0) out and low, CLKREQ# (gph3-1) its PCIe function, WL_DEV_WAKE (gph3-5) an input,
 *              WL_REG_ON (gph3-4) high -- the chip's power -- and 200 ms for it to settle
 *   3  writes  the PHY: isolation off, powered down and up again, the channel's settings for a Broadcom chip; the PLL,
 *              CDR and offset calibration waited for and said
 *   4  writes  the root port set up, PERST# let go, link training; L0, the speed and the width said (ten tries)
 *   5  reads   through the link: the chip's configuration space, its BARs placed, its chipcommon identity
 *   6  reads   the chip's cores from its NCI tables; the regulator fix of revision 5; the A7's power domain
 *   7  writes  the A7 halted (its DMP control's CPU halt), memory checked
 *   8  writes  the firmware (fw/fw_bcmdhd.bin_4390_b1) at 0x2a0000, the calibration (fw/bcmdhd.cal_4390_b1) below the
 *              top with its length token, a random seed, the reset vector
 *   9  runs    the A7 let go; the address of its shared area awaited at the top of memory
 * zpcie_delay=S seconds after start before step 1 (12)
 * zpcie_gen=G  the highest speed trained to (default 2; the tree allows 3)
 *
 * Where the values come from: the zumapro device tree of this phone (pcie@13120000: elbi 0x13120000, soc 0x13130000,
 * udbg 0x13150000, phy 0x13160000, sysreg 0x13020000, dbi 0x13400000 (+0x300000 the address translation unit),
 * pcs 0x13140000, config 0x60ffe000, the memory window 0x60000000 (0xff0000 long), pmu-offset 0x3ec8,
 * ep-device-type 1 = Broadcom Wi-Fi, perst-delay-us 15000; the pins pcie1_perst gph3-0, pcie1_clkreq gph3-1 and the
 * caiman overlay's wlan wl_reg_on gph3-4, wl_dev_wake gph3-5) and Google's Android kernel for it, GPL, read for the
 * hardware's facts only (google-modules/soc/gs android-gs-caimito-6.1-android16: drivers/pci/controller/dwc/
 * pcie-exynos-zuma-rc-cal.c -- zumapro uses zuma's PHY settings -- and pcie-exynos-rc.c's power-on and link-up), with
 * Linux's DesignWare core for the root port's standard registers.
 */

#include <vm/vm_kern_xnu.h>  /* kmem_alloc_contig and the KMA flags */
#include <sys/board/net.h>
#include <sys/board/sta.h>

#define ZP_ELBI_PHYS            0x13120000UL
#define ZP_SOC_PHYS             0x13130000UL    /* (+0x4000 the PHY's input clock select) */
#define ZP_UDBG_PHYS            0x13150000UL    /* (+0xc700 .. the external PLL) */
#define ZP_PHY_PHYS             0x13160000UL
#define ZP_PCS_PHYS             0x13140000UL
#define ZP_DBI_PHYS             0x13400000UL
#define ZP_ATU_PHYS             0x13700000UL    /* dbi + 0x300000 */
#define ZP_CFG_PHYS             0x60ffe000UL
#define ZP_MEM_PHYS             0x60000000UL
#define ZP_MEM_BARS_FROM        0x60200000UL    /* where the chip's BARs go (as Android places them) */
#define ZP_MEM_END              0x60fe0000UL    /* (the configuration window above) */
#define ZP_PMU_PCIE1            0x15463ec8UL    /* bit 0: 1 = the PHY out of isolation; bit 10 before training */
#define ZP_SMC_PMU_SEC_REG      0x82000504u
#define ZP_GPIO_HSI1_PHYS       0x13040000UL    /* gph3 at bank 0 */
#define ZP_PIN_CON              0x0
#define ZP_PIN_DAT              0x4
#define ZP_PIN_PUD              0x8
#define ZP_PIN_PERST            0
#define ZP_PIN_CLKREQ           1
#define ZP_PIN_WL_REG_ON        4
#define ZP_PIN_WL_DEV_WAKE      5

/* the wrapper's (elbi) registers */
#define ZP_APP_LTSSM_ENABLE     0x054
#define ZP_APP_XFER_PENDING     0x074
#define ZP_DEVICE_TYPE          0x080
#define ZP_RDLH_LINKUP          0x2c8           /* bits 0-5: the LTSSM's state (0x11 L0) */
#define ZP_PM_DSTATE            0x2e8
#define ZP_LINKDOWN_RST_SEL     0x3a0
#define ZP_SOFT_PWR_RST         0x3a4
#define ZP_QCH_SEL              0x3a8
#define ZP_REQ_EXIT_L1          0x3bc
#define ZP_SLV_PEND_SEL_NAK     0x3d8
#define ZP_MSTR_PEND_SEL_NAK    0x474
#define ZP_STATE_HISTORY        0xc00
#define ZP_STATE_POWER_S        0xc04
#define ZP_STATE_POWER_M        0xc08
#define ZP_DBI_L1_EXIT_DISABLE  0x1078
#define ZP_PMA_RST0             0x1400
#define ZP_PMA_RST1             0x1404
#define ZP_PMA_RST2             0x1408
#define ZP_LTSSM_L0             0x11

/* the root port's own configuration space and DesignWare's port logic (dbi) */
#define ZP_CAP                  0x70            /* the PCI Express capability */
#define ZP_PM_CAP               0x40
#define ZP_PORT_LINK_CONTROL    0x710
#define ZP_LINK_WIDTH_SPEED     0x80c
#define ZP_EQ_CONTROL           0x890
#define ZP_MISC_CONTROL         0x8bc
#define ZP_AUX_CLK_FREQ         0xb40

static vm_offset_t zp_elbi, zp_soc, zp_udbg, zp_phy, zp_pcs, zp_dbi, zp_atu, zp_cfg, zp_mem, zp_pins;
static int32_t zp_level, zp_gen = 2, zp_delay_s = 12;
static bool zp_linked;
static uint64_t zp_bar[3];                      /* the chip's BARs as placed: physical addresses, 0 for none */
static uint32_t zp_bar_size[3];
static vm_offset_t zp_bar0;                     /* BAR0 mapped: a 4 KB window onto the chip's backplane (+0x2000 its PCIe core) */
static uint32_t zp_bp_window;

#define ZB_PCIE_CORE            0x2000
#define ZB_CC_BASE              0x18000000u
#define ZB_CC_EROMPTR           0x0fc

/* a 32-bit word of the chip's backplane, through BAR0's window (configuration register 0x80) */
static uint32_t zp_bp_rd(uint32_t addr);
static void zp_bp_wr(uint32_t addr, uint32_t v) __unused;

static inline uint32_t zp_rd(vm_offset_t a) { return *(volatile uint32_t *)a; }
static inline void zp_wr(vm_offset_t a, uint32_t v) { *(volatile uint32_t *)a = v; }

static uint64_t
zp_smc(uint64_t function, uint64_t a1, uint64_t a2, uint64_t a3)
{
	register uint64_t x0 __asm__("x0") = function, x1 __asm__("x1") = a1, x2 __asm__("x2") = a2, x3 __asm__("x3") = a3;

	__asm__ volatile ("smc #0" : "+r" (x0), "+r" (x1), "+r" (x2), "+r" (x3) : :
	    "x4", "x5", "x6", "x7", "x8", "x9", "x10", "x11", "x12", "x13", "x14", "x15", "x16", "x17", "memory");
	return x0;
}

static uint32_t zp_pmu_read(void) { return (uint32_t)zp_smc(ZP_SMC_PMU_SEC_REG, ZP_PMU_PCIE1, 0, 0); }
static void zp_pmu_write(uint32_t v) { (void)zp_smc(ZP_SMC_PMU_SEC_REG, ZP_PMU_PCIE1, 1, v); }

static void
zp_pin(unsigned pin, uint32_t function, int pud, int level)
{
	if (level >= 0) {
		zp_wr(zp_pins + ZP_PIN_DAT, (zp_rd(zp_pins + ZP_PIN_DAT) & ~(1u << pin)) | ((uint32_t)level << pin));
	}
	if (pud >= 0) {
		zp_wr(zp_pins + ZP_PIN_PUD, (zp_rd(zp_pins + ZP_PIN_PUD) & ~(0xfu << (4 * pin))) | ((uint32_t)pud << (4 * pin)));
	}
	zp_wr(zp_pins + ZP_PIN_CON, (zp_rd(zp_pins + ZP_PIN_CON) & ~(0xfu << (4 * pin))) | (function << (4 * pin)));
}

/* a bit of a register waited for (10 us steps, 100 ms at most): the steps it took, or -1 */
static int
zp_wait_bit(vm_offset_t reg, unsigned bit)
{
	for (int i = 0; i < 10000; i++) {
		if (zp_rd(reg) & (1u << bit)) {
			return i;
		}
		delay(10);
	}
	return -1;
}

static void
zp_say(const char *when)
{
	printf("zpcie: %s: PMU %#x; gph3 con %#x dat %#x pud %#x; LTSSM %#x D%u\n", when, zp_pmu_read(), zp_rd(zp_pins + ZP_PIN_CON),
	    zp_rd(zp_pins + ZP_PIN_DAT), zp_rd(zp_pins + ZP_PIN_PUD), zp_rd(zp_elbi + ZP_RDLH_LINKUP) & 0x3f,
	    zp_rd(zp_elbi + ZP_PM_DSTATE) & 3);
}

/* step 2: the chip's power and the link's pins, as Android's "active" pin state and its Wi-Fi power-on have them */
static void
zp_power_on(void)
{
	zp_pin(ZP_PIN_PERST, 1, 0, 0);
	zp_pin(ZP_PIN_CLKREQ, 2, 3, -1);
	zp_pin(ZP_PIN_WL_DEV_WAKE, 0, 1, -1);
	zp_pin(ZP_PIN_WL_REG_ON, 1, 0, 1);
	delay_for_interval(200, NSEC_PER_MSEC);
}

/* the PHY powered down (Android's phy_all_pwrdn for channel 1) */
static void
zp_phy_down(void)
{
	zp_wr(zp_phy + 0x204, zp_rd(zp_phy + 0x204) & ~(0x3u << 2));
	zp_wr(zp_phy + 0x1044, 0x2a);
	zp_wr(zp_phy + 0x1048, 0xaa);
	zp_wr(zp_phy + 0x104c, 0xa8);
	zp_wr(zp_phy + 0x1050, 0x80);
	zp_wr(zp_phy + 0x185c, 0x0a);
	delay(1);
	zp_wr(zp_phy + 0x208, 0xff);
	delay(1);
	zp_wr(zp_phy + 0x580, 0x0a);
	zp_wr(zp_phy + 0x928, 0xaa);
	zp_wr(zp_phy + 0x00c, 0x0a);
	delay(50);
	zp_wr(zp_udbg + 0xc700, zp_rd(zp_udbg + 0xc700) & ~1u);
	delay(10);
}

/* ... and up again (phy_all_pwrdn_clear) */
static void
zp_phy_up(void)
{
	zp_wr(zp_udbg + 0xc700, zp_rd(zp_udbg + 0xc700) | 1u);
	delay(100);
	zp_wr(zp_phy + 0x00c, 0x00);
	zp_wr(zp_phy + 0x928, 0x55);
	zp_wr(zp_phy + 0x580, 0x02);
	zp_wr(zp_phy + 0x208, 0x00);
	zp_wr(zp_phy + 0x1044, 0x00);
	zp_wr(zp_phy + 0x1048, 0x00);
	zp_wr(zp_phy + 0x104c, 0x00);
	zp_wr(zp_phy + 0x1050, 0x00);
	zp_wr(zp_phy + 0x185c, 0x00);
	delay(10);
}

/* offset, value pairs: the PMA's settings for channel 1 (one lane) with a Broadcom chip on it */
static const uint16_t zp_pma_common[][2] = {
	{ 0x0000, 0x88 }, { 0x001c, 0x66 }, { 0x01f4, 0x00 }, { 0x0514, 0x59 }, { 0x051c, 0x11 }, { 0x062c, 0x0e },
	{ 0x0644, 0x22 }, { 0x0688, 0x03 }, { 0x06d4, 0x28 }, { 0x0788, 0x64 }, { 0x078c, 0x64 }, { 0x0790, 0x50 },
	{ 0x0794, 0x50 }, { 0x0944, 0x05 }, { 0x0948, 0x05 }, { 0x094c, 0x05 }, { 0x0950, 0x05 },
	{ 0x0590, 0x02 }, { 0x07f8, 0xb0 }, { 0x0730, 0x08 },                   /* the 38.4 MHz reference to the external PLL */
	{ 0x0344, 0xc0 },
	{ 0x0040, 0x04 }, { 0x0204, 0x03 }, { 0x02d4, 0x1f }, { 0x0358, 0x10 },
	{ 0x0018, 0x01 },
	{ 0x0514, 0x5b }, { 0x0608, 0x0c }, { 0x060c, 0x0f }, { 0x0610, 0x0f }, { 0x0614, 0x0f }, { 0x0618, 0x0f },
	{ 0x0510, 0x80 }, { 0x0688, 0x03 }, { 0x0644, 0x23 }, { 0x0624, 0x11 },
	{ 0x0630, 0x0f }, { 0x06d0, 0x53 },
	/* the lane */
	{ 0x1140, 0x04 }, { 0x1144, 0x04 }, { 0x1148, 0x04 }, { 0x114c, 0x02 }, { 0x1150, 0x00 }, { 0x1154, 0x00 },
	{ 0x1158, 0x00 }, { 0x115c, 0x00 }, { 0x12cc, 0x1c }, { 0x12dc, 0x6c }, { 0x130c, 0x29 }, { 0x13b4, 0x2f },
	{ 0x1a64, 0x05 }, { 0x1a68, 0x05 }, { 0x1a84, 0x05 }, { 0x1a88, 0x05 }, { 0x1a98, 0x00 }, { 0x1a9c, 0x00 },
	{ 0x1aa8, 0x07 }, { 0x1ab8, 0x00 }, { 0x1abc, 0x00 }, { 0x1af8, 0x90 }, { 0x1b34, 0x03 }, { 0x1bb0, 0x03 },
	{ 0x1bb4, 0x03 }, { 0x1bc0, 0x06 }, { 0x1bc4, 0x06 }, { 0x1be8, 0x01 }, { 0x1bf8, 0x04 }, { 0x1c98, 0x00 },
	{ 0x1ca4, 0x81 },
	/* Broadcom: L1 substate exit */
	{ 0x1b20, 0x02 }, { 0x1340, 0x23 }, { 0x002c, 0x3c },
};

/* step 3: the PHY (phy_all_pwrdn_clear, then phy_config for channel 1); true when its PLL, CDR and calibration are done */
static bool
zp_phy_config(void)
{
	int ext, pll, cdr, oc;

	zp_pmu_write(zp_pmu_read() | 1u);               /* isolation off */
	zp_wr(zp_soc + 0x4000, 0x15);
	zp_phy_down();
	zp_phy_up();

	zp_wr(zp_phy + 0x32c, 0x3);                     /* the PHY's input clock on */
	zp_wr(zp_udbg + 0xc700, zp_rd(zp_udbg + 0xc700) | 1u);
	zp_wr(zp_udbg + 0xc700, zp_rd(zp_udbg + 0xc700) & ~2u);
	ext = zp_wait_bit(zp_udbg + 0xc734, 2);
	zp_wr(zp_soc + 0x4004, zp_rd(zp_soc + 0x4004) & ~(1u << 2));
	zp_wr(zp_soc + 0x4004, zp_rd(zp_soc + 0x4004) | (0x3u << 4));   /* the external PLL as the PHY's clock */
	zp_wr(zp_elbi + ZP_DEVICE_TYPE, 0x4);           /* a root port */
	zp_wr(zp_elbi + ZP_SOFT_PWR_RST, 0xf);
	zp_wr(zp_elbi + ZP_SOFT_PWR_RST, 0xd);
	delay(10);
	zp_wr(zp_elbi + ZP_SOFT_PWR_RST, 0xf);
	delay(10);
	zp_wr(zp_elbi + ZP_PMA_RST1, 1);
	zp_wr(zp_elbi + ZP_PMA_RST2, 1);
	zp_wr(zp_elbi + ZP_PMA_RST0, 1);
	zp_wr(zp_elbi + ZP_PMA_RST1, 0);
	zp_wr(zp_elbi + ZP_PMA_RST2, 0);
	zp_wr(zp_elbi + ZP_PMA_RST0, 0);
	zp_wr(zp_elbi + ZP_SLV_PEND_SEL_NAK, 1);
	for (unsigned i = 0; i < sizeof(zp_pma_common) / sizeof(zp_pma_common[0]); i++) {
		zp_wr(zp_phy + zp_pma_common[i][0], zp_pma_common[i][1]);
	}
	zp_wr(zp_phy + 0x1350, zp_rd(zp_phy + 0x1350) | 1u);
	zp_wr(zp_pcs + 0x190, 0x100b0604);
	zp_wr(zp_pcs + 0x154, 0x000700d5);
	zp_wr(zp_pcs + 0x100, 0x16400000);
	zp_wr(zp_pcs + 0x104, 0x08600000);
	zp_wr(zp_pcs + 0x114, 0x18500000);
	zp_wr(zp_pcs + 0x124, 0x60700000);
	zp_wr(zp_pcs + 0x174, 0x00000007);
	zp_wr(zp_pcs + 0x178, 0x00000100);
	zp_wr(zp_pcs + 0x17c, 0x00000700);              /* (Broadcom) */
	zp_wr(zp_pcs + 0x110, 0x01600202);              /* (Broadcom) */
	zp_wr(zp_elbi + ZP_PMA_RST1, 1);                /* the PMA out of reset */
	delay(10);
	zp_wr(zp_elbi + ZP_PMA_RST2, 1);
	zp_wr(zp_elbi + ZP_PMA_RST0, 1);
	pll = zp_wait_bit(zp_phy + 0x0a80, 0);
	cdr = zp_wait_bit(zp_phy + 0x15c0, 4);
	oc = zp_wait_bit(zp_phy + 0x140c, 7);
	zp_wr(zp_phy + 0x32c, 0x0);
	zp_wr(zp_elbi + ZP_DBI_L1_EXIT_DISABLE, 1);
	printf("zpcie: PHY: external PLL %s (%d), PLL %s (%d), CDR %s (%d), offset calibration %s (%d)\n",
	    ext >= 0 ? "locked" : "NOT locked", ext, pll >= 0 ? "locked" : "NOT locked", pll, cdr >= 0 ? "locked" : "NOT locked", cdr,
	    oc >= 0 ? "done" : "NOT done", oc);
	return ext >= 0 && pll >= 0;
}

static uint32_t zp_dbi_rd(unsigned off) { return zp_rd(zp_dbi + off); }
static void zp_dbi_wr(unsigned off, uint32_t v) { zp_wr(zp_dbi + off, v); }

/* the root port's registers: Linux's dw_pcie_setup_rc for one lane, then Exynos's own (exynos_pcie_setup_rc) */
static void
zp_setup_rc(void)
{
	uint32_t v;

	zp_dbi_wr(ZP_MISC_CONTROL, zp_dbi_rd(ZP_MISC_CONTROL) | 1u);          /* the read-only ones writable */
	v = zp_dbi_rd(ZP_PORT_LINK_CONTROL);
	v = (v & ~(0x3fu << 16)) | (0x1u << 16);                               /* one lane */
	zp_dbi_wr(ZP_PORT_LINK_CONTROL, v);
	v = zp_dbi_rd(ZP_LINK_WIDTH_SPEED);
	v = (v & ~(0x1fu << 8)) | (0x1u << 8);
	zp_dbi_wr(ZP_LINK_WIDTH_SPEED, v);
	zp_dbi_wr(0x10, 0);                                                     /* the port's own BARs: none */
	zp_dbi_wr(0x14, 0);
	zp_dbi_wr(0x3c, (zp_dbi_rd(0x3c) & ~0xff00u) | 0x0100u);               /* interrupt pin A */
	zp_dbi_wr(0x18, 0x00ff0100);                                            /* buses: primary 0, secondary 1, subordinate 0xff */
	zp_dbi_wr(0x20, ((ZP_MEM_END - 1) & 0xfff00000u) | ((ZP_MEM_PHYS >> 16) & 0xfff0u));   /* the memory window */
	zp_dbi_wr(0x24, 0x0000fff0);                                            /* no prefetchable window of its own */
	zp_dbi_wr(0x08, (zp_dbi_rd(0x08) & 0xffu) | 0x06040000u);               /* a PCI bridge */
	zp_dbi_wr(0x04, (zp_dbi_rd(0x04) & 0xffff0000u) | 0x0147u);             /* I/O, memory, bus master, SERR */

	v = zp_dbi_rd(ZP_CAP + 0x0c);                                           /* link capabilities */
	v &= ~((0x7u << 15) | 0xfu);
	v |= (0x6u << 15) | (uint32_t)zp_gen;                                   /* L1 exit 64 us; the speed */
	zp_dbi_wr(ZP_CAP + 0x0c, v);
	zp_dbi_wr(ZP_AUX_CLK_FREQ, 0x1a);                                       /* 26 MHz */
	zp_dbi_wr(ZP_PM_CAP + 0x04, 0);
	v = zp_dbi_rd(ZP_CAP + 0x30);                                           /* link control 2: the target speed */
	zp_dbi_wr(ZP_CAP + 0x30, (v & ~0xfu) | (uint32_t)zp_gen);
	v = zp_dbi_rd(ZP_CAP + 0x28);                                           /* device control 2: completion timeout */
	zp_dbi_wr(ZP_CAP + 0x28, (v & ~0xfu) | 0x5u);
}

/* step 4: the link trained (exynos_pcie_rc_establish_link); true in L0 */
static bool
zp_establish(void)
{
	for (int attempt = 1; attempt <= 10; attempt++) {
		uint32_t state = 0, status;
		int waited;

		if (attempt > 1 && !zp_phy_config()) {
			continue;
		}
		zp_pmu_write(zp_pmu_read() | 0x400u);
		zp_wr(zp_udbg + 0xc800, 0x421);
		zp_wr(zp_phy + 0x32c, 0);
		zp_dbi_wr(ZP_EQ_CONTROL, 0x12000);                              /* equalisation off */
		zp_pin(ZP_PIN_PERST, 1, 0, 1);                                  /* PERST# let go */
		delay_for_interval(15, NSEC_PER_MSEC);
		zp_wr(zp_elbi + ZP_REQ_EXIT_L1, zp_rd(zp_elbi + ZP_REQ_EXIT_L1) | 0x1u | (0x1u << 4));
		zp_wr(zp_elbi + ZP_LINKDOWN_RST_SEL, 0x1u << 1);
		zp_wr(zp_elbi + ZP_APP_XFER_PENDING, 1);
		zp_wr(zp_elbi + ZP_QCH_SEL, zp_rd(zp_elbi + ZP_QCH_SEL) & ~0xfffu);   /* no clock gating */
		zp_wr(zp_elbi + ZP_MSTR_PEND_SEL_NAK, 1);
		zp_wr(zp_elbi + ZP_DBI_L1_EXIT_DISABLE, 1);
		zp_setup_rc();
		zp_wr(zp_elbi + ZP_STATE_HISTORY, zp_rd(zp_elbi + ZP_STATE_HISTORY) & ~(0x1u << 2));
		zp_wr(zp_elbi + ZP_STATE_POWER_S, 0xffffffff);
		zp_wr(zp_elbi + ZP_STATE_POWER_M, 0xffffffff);
		zp_wr(zp_elbi + ZP_STATE_HISTORY, zp_rd(zp_elbi + ZP_STATE_HISTORY) | 0x3u);
		zp_wr(zp_elbi + ZP_APP_LTSSM_ENABLE, 1);
		for (waited = 0; waited < 8000; waited++) {                      /* (80 ms) */
			state = zp_rd(zp_elbi + ZP_RDLH_LINKUP) & 0x3f;
			if (state == ZP_LTSSM_L0) {
				break;
			}
			delay(10);
		}
		if (state != ZP_LTSSM_L0) {
			printf("zpcie: try %d: no link (LTSSM %#x)\n", attempt, state);
			zp_pin(ZP_PIN_PERST, 1, 0, 0);
			zp_wr(zp_elbi + ZP_APP_LTSSM_ENABLE, 0);
			continue;
		}
		delay_for_interval(3, NSEC_PER_MSEC);                           /* (the speed change after L0) */
		status = zp_dbi_rd(ZP_CAP + 0x10);
		printf("zpcie: link up on try %d after %d0 us: Gen%u x%u (LTSSM %#x)\n", attempt, waited, (status >> 16) & 0xf,
		    (status >> 20) & 0x3f, zp_rd(zp_elbi + ZP_RDLH_LINKUP) & 0x3f);
		zp_wr(zp_elbi + ZP_APP_XFER_PENDING, 0);
		return true;
	}
	return false;
}

/* an outbound window of the address translation unit (DesignWare's "unrolled" layout) */
static void
zp_atu_window(unsigned region, uint32_t type, uint64_t cpu, uint64_t size, uint64_t target)
{
	vm_offset_t r = zp_atu + region * 0x200;

	zp_wr(r + 0x08, (uint32_t)cpu);
	zp_wr(r + 0x0c, (uint32_t)(cpu >> 32));
	zp_wr(r + 0x10, (uint32_t)(cpu + size - 1));
	zp_wr(r + 0x14, (uint32_t)target);
	zp_wr(r + 0x18, (uint32_t)(target >> 32));
	zp_wr(r + 0x00, type);
	zp_wr(r + 0x04, 0x1u << 31);
}

static uint32_t zp_cfg_rd(unsigned off) { return zp_rd(zp_cfg + off); }
static void zp_cfg_wr(unsigned off, uint32_t v) { zp_wr(zp_cfg + off, v); }

/* step 5: the chip seen through the link; its BARs placed, memory and bus mastering on */
static bool
zp_enumerate(void)
{
	uint32_t id, class_rev;
	uint64_t next = ZP_MEM_BARS_FROM;
	unsigned bar_index = 0;

	zp_atu_window(0, 0x4, ZP_CFG_PHYS, 0x2000, 1u << 24);                  /* configuration requests, type 0, to bus 1 */
	zp_atu_window(1, 0x0, ZP_MEM_PHYS, ZP_MEM_END - ZP_MEM_PHYS, ZP_MEM_PHYS);     /* memory, 1:1 */
	/* the chip may answer "not ready" (all ones) for up to 100 ms after the link comes up, more while it boots its ROM */
	id = zp_cfg_rd(0x00);
	for (int ms = 0; ms < 1000 && (id & 0xffff) == 0xffff; ms += 10) {
		delay_for_interval(10, NSEC_PER_MSEC);
		id = zp_cfg_rd(0x00);
	}
	class_rev = zp_cfg_rd(0x08);
	printf("zpcie: the chip: %04x:%04x class %06x rev %u\n", id & 0xffff, id >> 16, class_rev >> 8, class_rev & 0xff);
	if ((id & 0xffff) != 0x14e4) {
		printf("zpcie: that is not Broadcom: nothing more\n");
		return false;
	}
	zp_cfg_wr(0x04, zp_cfg_rd(0x04) & ~0x7u);
	for (unsigned bar = 0; bar < 6 && bar_index < 3; bar++) {
		unsigned off = 0x10 + 4 * bar;
		uint32_t was = zp_cfg_rd(off), mask, size;
		bool wide = (was & 0x6u) == 0x4u;

		if (was & 1u) {                                             /* (I/O: none expected) */
			continue;
		}
		zp_cfg_wr(off, 0xffffffff);
		mask = zp_cfg_rd(off) & ~0xfu;
		zp_cfg_wr(off, was);
		if (mask == 0) {
			if (wide) {
				bar++;
			}
			continue;
		}
		size = ~mask + 1;
		next = (next + size - 1) & ~(uint64_t)(size - 1);
		if (next + size > ZP_MEM_END) {
			printf("zpcie: BAR%u (%u bytes) does not fit\n", bar, size);
			return false;
		}
		zp_cfg_wr(off, (uint32_t)next | (was & 0xfu));
		if (wide) {
			zp_cfg_wr(off + 4, (uint32_t)(next >> 32));
		}
		zp_bar[bar_index] = next;
		zp_bar_size[bar_index] = size;
		printf("zpcie: BAR%u: %u KB at %#llx%s%s\n", bar, size >> 10, next, wide ? ", 64-bit" : "", (was & 8u) ? ", prefetchable" : "");
		bar_index++;
		next += size;
		if (wide) {
			bar++;
		}
	}
	zp_cfg_wr(0x04, zp_cfg_rd(0x04) | 0x6u);                       /* memory, bus master */
	if (zp_bar[0] == 0 || (zp_bar0 = ml_io_map(zp_bar[0], 0x4000)) == 0) {
		printf("zpcie: BAR0 not usable\n");
		return false;
	}
	zp_wr(zp_bar0 + ZB_PCIE_CORE + 0x3c, 0x8a058000u);   /* the chip's completion timeout on (Android's value) */
	zp_bp_window = ~0u;
	{
		uint32_t chip = zp_bp_rd(ZB_CC_BASE);

		printf("zpcie: chipcommon: chip %#x (%u) revision %u package %u, %u cores, bus type %u\n", chip & 0xffff, chip & 0xffff,
		    (chip >> 16) & 0xf, (chip >> 20) & 0xf, (chip >> 24) & 0xf, chip >> 28);
	}
	return true;
}

static void
zp_bp_window_to(uint32_t addr)
{
	uint32_t window = addr & ~0xfffu;

	if (window != zp_bp_window) {
		*(volatile uint32_t *)(zp_cfg + 0x80) = window;
		zp_bp_window = window;
	}
}

static uint32_t
zp_bp_rd(uint32_t addr)
{
	zp_bp_window_to(addr);
	return zp_rd(zp_bar0 + (addr & 0xfff));
}

static void
zp_bp_wr(uint32_t addr, uint32_t v)
{
	zp_bp_window_to(addr);
	zp_wr(zp_bar0 + (addr & 0xfff), v);
}

/*
 * The chip's cores. The 4390's backplane is Broadcom's "NCI": chipcommon's EROM pointer names EROM2, a list of
 * interface descriptors (two words each, then the slave ports' address words), each pointing at its core's
 * information (core id and revision, interface count) in EROM1 (the 4 KB page of EROM2) or in the OOBR (the 8 KB
 * page); a core's DMP control -- the old "ioctrl": clock enable, force gated clock, CPU halt -- is the word 8 bytes
 * after its information in the OOBR, and each interface's network node has its reset control at +0x140.
 * (Facts from Google's bcmdhd for the 4390, nciutils.c and hal_nci_cmn.h.)
 */
#define ZN_MAX_IFACES           6
struct zp_core {
	uint16_t id;
	uint8_t rev;
	uint8_t niface;
	bool oobr;              /* its information (and so its DMP control) in the OOBR */
	uint32_t info;          /* the backplane address of its information */
	uint32_t base;          /* its registers: the first slave port */
	uint32_t node[ZN_MAX_IFACES];   /* its interfaces' network nodes (0: none to reset) */
};
static struct zp_core zp_cores[48];
static unsigned zp_ncores;

static const char *
zp_core_name(uint16_t id)
{
	switch (id) {
	case 0x800: return "chipcommon";
	case 0x812: return "802.11";
	case 0x83c: return "PCIe";
	case 0x847: return "ARM Cortex-A7";
	case 0x849: return "system memory";
	case 0x840: return "GCI";
	case 0x827: return "PMU";
	default: return "";
	}
}

static void
zp_nci_scan(void)
{
	uint32_t erom2 = zp_bp_rd(ZB_CC_BASE + ZB_CC_EROMPTR) & ~7u, erom1 = erom2 & ~0xfffu, oobr = erom2 & ~0x1fffu;
	uint32_t at = erom2, end = erom2 + 0x2000;

	printf("zpcie: NCI: EROM2 %#x, EROM1 %#x, OOBR %#x\n", erom2, erom1, oobr);
	zp_ncores = 0;
	while (at < end && zp_ncores < 48) {
		uint32_t d0 = zp_bp_rd(at), d1, info, cfg, wordoffset = 0;
		struct zp_core core = { 0 };

		if (d0 == 0xffffffffu) {
			break;
		}
		d1 = zp_bp_rd(at + 4);
		core.oobr = ((d1 >> 27) & 1) == 0;
		core.info = (core.oobr ? oobr : erom1) + (d1 & 0x1fff);
		info = zp_bp_rd(core.info);
		cfg = zp_bp_rd(core.info + 4);
		core.id = (uint16_t)(info & 0xfff);
		if (core.id < 0xff) {
			core.id |= 0x800;
		}
		core.rev = (uint8_t)((info >> 12) & 0xff);
		core.niface = (uint8_t)((cfg >> 12) & 0xf);
		for (unsigned i = 0; i < core.niface; i++) {
			uint32_t i0 = zp_bp_rd(at), i1 = zp_bp_rd(at + 4), naddr, bpid;
			bool master = (i1 >> 26) & 1;

			at += 8;
			wordoffset = i1 >> 28;
			naddr = (i1 >> 24) & 3;
			bpid = (i1 >> 20) & 0xf;
			if (!master) {
				if (wordoffset > 1) {
					naddr++;
				} else if (wordoffset == 0 && zp_bp_rd(at) != 0xffffffffu) {
					naddr++;
				}
			}
			/* a node to reset: not a slave on one of the shared power-management networks (backplanes 2-8) */
			if (i < ZN_MAX_IFACES && (master || bpid < 2 || bpid > 8)) {
				core.node[i] = i0 & ~7u;
			}
			for (unsigned a = 0; !master && a < naddr; a++) {
				uint32_t ad = zp_bp_rd(at);

				at += 4;
				if (core.base == 0) {
					core.base = ad & 0xffffff00u;
				}
				if (ad & 0x20) {                /* 64-bit: high base, low and high bound */
					at += 12;
				} else if (ad & 0x40) {         /* a bound */
					at += 4;
				}
			}
		}
		zp_cores[zp_ncores++] = core;
		printf("zpcie: core %#x %s rev %u: registers %#x, %u interfaces (nodes %#x %#x %#x), info %#x%s\n", core.id,
		    zp_core_name(core.id), core.rev, core.base, core.niface, core.node[0], core.node[1], core.node[2], core.info,
		    core.oobr ? " (OOBR)" : "");
		if (wordoffset == 0) {
			break;
		}
	}
	printf("zpcie: %u cores\n", zp_ncores);
}

static struct zp_core *
zp_core_find(uint16_t id)
{
	for (unsigned i = 0; i < zp_ncores; i++) {
		if (zp_cores[i].id == id) {
			return &zp_cores[i];
		}
	}
	return NULL;
}

#define ZN_SICF_CLOCK_EN        0x01u
#define ZN_SICF_FGC             0x02u
#define ZN_SICF_CPUHALT         0x20u
#define ZN_IDM_RESET_CONTROL    0x140

/* a core's DMP control: (value & ~mask) | val, read back; the value now */
static uint32_t
zp_dmp(struct zp_core *core, uint32_t mask, uint32_t val)
{
	uint32_t reg = core->info + 8, v;

	if (!core->oobr) {
		return 0;
	}
	v = zp_bp_rd(reg);
	if (mask != 0 || val != 0) {
		v = (v & ~mask) | val;
		zp_bp_wr(reg, v);
		for (int i = 0; i < 500 && zp_bp_rd(reg) != v; i++) {
			delay(10);
		}
		v = zp_bp_rd(reg);
	}
	return v;
}

static void
zp_node_reset(struct zp_core *core, bool in_reset)
{
	for (int i = core->niface - 1; i >= 0; i--) {
		uint32_t reg;

		if (i >= ZN_MAX_IFACES || core->node[i] == 0) {
			continue;
		}
		reg = core->node[i] + ZN_IDM_RESET_CONTROL;
		zp_bp_wr(reg, in_reset ? (zp_bp_rd(reg) | 1u) : (zp_bp_rd(reg) & ~1u));
		for (int t = 0; t < 500 && ((zp_bp_rd(reg) & 1u) != 0) != in_reset; t++) {
			delay(10);
		}
	}
}

/* the core reset and left running with "bits" in its DMP control (Google's nci_core_reset) */
static void
zp_core_reset(struct zp_core *core, uint32_t bits)
{
	zp_dmp(core, ZN_SICF_FGC | ZN_SICF_CLOCK_EN, 0);
	delay(1);
	zp_dmp(core, ~(ZN_SICF_FGC | ZN_SICF_CLOCK_EN), bits);
	zp_node_reset(core, true);
	zp_dmp(core, ZN_SICF_CLOCK_EN, ZN_SICF_CLOCK_EN);
	zp_dmp(core, ZN_SICF_FGC, ZN_SICF_FGC);
	delay(1);
	zp_dmp(core, ZN_SICF_FGC | ZN_SICF_CLOCK_EN, 0);
	zp_node_reset(core, false);
	zp_dmp(core, ZN_SICF_CLOCK_EN, ZN_SICF_CLOCK_EN);
	zp_dmp(core, ZN_SICF_FGC, ZN_SICF_FGC);
	delay(1);
	zp_dmp(core, ZN_SICF_FGC, 0);
}

/* the chip's memory: RAM of the A7 at 0x2a0000, 3276800 bytes (Google's driver hard-codes both for the 4390) */
#define ZN_RAM_BASE             0x2a0000u
#define ZN_RAM_SIZE             3276800u
#define ZN_RAM_TOP              (ZN_RAM_BASE + ZN_RAM_SIZE)
#define ZN_FW_NAME              "fw_bcmdhd.bin_4390_b1"
#define ZN_NVRAM_NAME           "bcmdhd.cal_4390_b1"

static vm_offset_t zp_bar2;                    /* BAR2: 4 MB of the backplane from the boundary in configuration 0x84 */
static uint32_t zp_bar2_window = ~0u;
static uint32_t zp_nvram_token;

static vm_offset_t
zp_mem_at(uint32_t addr)
{
	uint32_t window = addr & ~0x3fffffu;

	if (window != zp_bar2_window) {
		zp_cfg_wr(0x84, window);
		zp_bar2_window = window;
	}
	return zp_bar2 + (addr & 0x3fffff);
}

static void zp_mem_wr(uint32_t addr, uint32_t v) { zp_wr(zp_mem_at(addr), v); }
static uint32_t zp_mem_rd(uint32_t addr) { return zp_rd(zp_mem_at(addr)); }

/* bytes into the chip's memory, a word at a time (the last one padded with zeros); the words that did not read back */
static unsigned
zp_mem_write(uint32_t addr, const uint8_t *src, uint32_t len)
{
	unsigned bad = 0;

	for (uint32_t off = 0; off < len; off += 4) {
		uint32_t w = 0;

		memcpy(&w, src + off, len - off < 4 ? len - off : 4);
		zp_mem_wr(addr + off, w);
	}
	for (uint32_t off = 0; off < len; off += 4) {
		uint32_t w = 0;

		memcpy(&w, src + off, len - off < 4 ? len - off : 4);
		if (zp_mem_rd(addr + off) != w) {
			bad++;
		}
	}
	return bad;
}

/* the calibration's text as the firmware wants it: "name=value" entries, each ended by a NUL, an extra NUL at the end */
static uint32_t
zp_nvram_pack(const uint8_t *text, uint64_t len, uint8_t *out, uint32_t room)
{
	uint32_t n = 0;
	uint64_t i = 0;

	while (i < len) {
		uint64_t start = i, stop;
		bool has_eq = false;

		while (i < len && text[i] != '\n' && text[i] != '\r') {
			i++;
		}
		stop = i;
		while (i < len && (text[i] == '\n' || text[i] == '\r')) {
			i++;
		}
		while (start < stop && (text[start] == ' ' || text[start] == '\t')) {
			start++;
		}
		while (stop > start && (text[stop - 1] == ' ' || text[stop - 1] == '\t')) {
			stop--;
		}
		if (start == stop || text[start] == '#') {
			continue;
		}
		for (uint64_t k = start; k < stop; k++) {
			if (text[k] == '=') {
				has_eq = true;
				break;
			}
		}
		if (!has_eq || n + (stop - start) + 2 > room) {
			continue;
		}
		memcpy(out + n, text + start, stop - start);
		n += (uint32_t)(stop - start);
		out[n++] = 0;
	}
	out[n++] = 0;
	return n;
}

static uint32_t zp_shared, zp_console_read;

/* the firmware's console (hnd_cons_t: its log ring at +8: buffer, size, write index): what is new, line by line */
static void
zp_console(uint32_t cons)
{
	uint32_t buf = zp_mem_rd(cons + 8), size = zp_mem_rd(cons + 12), idx = zp_mem_rd(cons + 16);
	char line[160];
	unsigned n = 0;

	if (buf < ZN_RAM_BASE || buf >= ZN_RAM_TOP || size == 0 || size > 0x10000 || idx >= size) {
		printf("zpcie: console at %#x: buffer %#x size %u index %u\n", cons, buf, size, idx);
		return;
	}
	if (zp_console_read >= size) {
		zp_console_read = 0;
	}
	while (zp_console_read != idx) {
		uint32_t w = zp_mem_rd(buf + (zp_console_read & ~3u));
		char c = (char)(w >> (8 * (zp_console_read & 3)));

		zp_console_read = (zp_console_read + 1) % size;
		if (c == '\r') {
			continue;
		}
		if (c == '\n' || n == sizeof(line) - 1) {
			line[n] = 0;
			if (n != 0) {
				printf("zpcie: fw: %s\n", line);
			}
			n = 0;
			continue;
		}
		line[n++] = (c >= 32 && c < 127) ? c : '.';
	}
	if (n != 0) {
		line[n] = 0;
		printf("zpcie: fw: %s\n", line);
	}
}

extern void read_random(void *buffer, u_int numBytes);

/* step 7: the A7 halted; step 8: the firmware, the calibration and a random seed in its memory; step 9: the A7 let go */
static void
zp_firmware(void)
{
	struct zp_core *arm = zp_core_find(0x847), *mem = zp_core_find(0x849);
	const uint8_t *fw, *text;
	uint64_t fw_size = 0, text_size = 0;
	uint32_t pwr, dmp, word0, vars_len, vars_round, varaddr, token, ramtop, shared = 0;
	uint8_t *vars;
	uint8_t seed[128];
	unsigned bad;

	if (arm == NULL || mem == NULL) {
		printf("zpcie: no %s core: stopped\n", arm == NULL ? "A7" : "system memory");
		return;
	}
	/* chip revision 5: the regulator's "PFM kickstart" on before anything starts (Google: an ASR crash on a cold start) */
	zp_cfg_wr(0x80, 0x18018000u);
	zp_cfg_wr(0x88, 0x800c0u);
	zp_cfg_wr(0x98, 0x658u);
	zp_cfg_wr(0x9c, 0xbu);
	zp_cfg_wr(0x98, 0x65cu);
	zp_cfg_wr(0x9c, 0x12000u);
	zp_cfg_wr(0x80, ZB_CC_BASE);
	zp_cfg_wr(0x88, 0x80080u);
	zp_bp_window = ZB_CC_BASE;
	/* the ARM's power domain (1) asked for, through the PCIe core's power control */
	pwr = zp_rd(zp_bar0 + ZB_PCIE_CORE + 0x1e8);
	zp_wr(zp_bar0 + ZB_PCIE_CORE + 0x1e8, pwr | (0x2u << 8));
	for (int i = 0; i < 1000 && !(zp_rd(zp_bar0 + ZB_PCIE_CORE + 0x1e8) & (0x2u << 16)); i++) {
		delay(10);
	}
	printf("zpcie: power control %#x -> %#x; the A7's DMP control %#x, memory's %#x\n", pwr,
	    zp_rd(zp_bar0 + ZB_PCIE_CORE + 0x1e8), zp_dmp(arm, 0, 0), zp_dmp(mem, 0, 0));
	if (zp_level < 7) {
		return;
	}
	dmp = zp_dmp(arm, 0, 0);
	if ((dmp & (ZN_SICF_CPUHALT | ZN_SICF_CLOCK_EN)) != (ZN_SICF_CPUHALT | ZN_SICF_CLOCK_EN)) {
		zp_core_reset(arm, ZN_SICF_CPUHALT);
	}
	printf("zpcie: the A7 halted: DMP control %#x\n", zp_dmp(arm, 0, 0));
	if ((zp_bar2 = ml_io_map(zp_bar[1], 0x400000)) == 0) {
		printf("zpcie: BAR2 not mapped\n");
		return;
	}
	zp_mem_wr(ZN_RAM_TOP - 4, 0);
	word0 = zp_mem_rd(0);
	printf("zpcie: memory: word 0 %#x, top word %#x, base %#x\n", word0, zp_mem_rd(ZN_RAM_TOP - 4), zp_mem_rd(ZN_RAM_BASE));
	if (word0 == 0xffffffffu) {
		printf("zpcie: word 0 unreadable: the chip boots signed firmware only? stopped\n");
		return;
	}
	if (zp_level < 8) {
		return;
	}
	fw = hakios_image_file("fw", ZN_FW_NAME, &fw_size, NULL);
	text = hakios_image_file("fw", ZN_NVRAM_NAME, &text_size, NULL);
	if (fw == NULL || fw_size < 64 || fw_size > ZN_RAM_SIZE - 0x10000 || text == NULL) {
		printf("zpcie: fw/%s (%llu bytes) or fw/%s missing\n", ZN_FW_NAME, fw_size, ZN_NVRAM_NAME);
		return;
	}
	bad = zp_mem_write(ZN_RAM_BASE, fw, (uint32_t)fw_size);
	printf("zpcie: the firmware: %llu bytes at %#x, %u words not read back\n", fw_size, ZN_RAM_BASE, bad);
	if (bad != 0) {
		return;
	}
	vars = kalloc_data(text_size + 2, Z_WAITOK | Z_ZERO);
	if (vars == NULL) {
		return;
	}
	vars_len = zp_nvram_pack(text, text_size, vars, (uint32_t)text_size + 2);
	vars_round = (vars_len + 3) & ~3u;
	varaddr = ZN_RAM_BASE + (ZN_RAM_SIZE - 4) - vars_round;
	bad = zp_mem_write(varaddr, vars, vars_len);
	kfree_data(vars, text_size + 2);
	token = ((ZN_RAM_TOP - 4) - varaddr) / 4;
	token = (~token << 16) | (token & 0xffff);
	zp_mem_wr(ZN_RAM_TOP - 4, token);
	zp_nvram_token = token;
	printf("zpcie: the calibration: %u bytes at %#x (%u not read back), length token %#x\n", vars_len, varaddr, bad, token);
	/* the random seed, a reversed TLV below the calibration: the bytes, their length (no checksum), type 0xfeedc0de */
	read_random(seed, sizeof(seed));
	ramtop = varaddr - 8 - (uint32_t)sizeof(seed);
	(void)zp_mem_write(ramtop, seed, sizeof(seed));
	zp_mem_wr(ramtop + sizeof(seed), (uint32_t)sizeof(seed));
	zp_mem_wr(ramtop + sizeof(seed) + 4, 0xfeedc0deu);
	/* the reset vector: the firmware's first word at address 0 */
	memcpy(&word0, fw, 4);
	zp_mem_wr(0, word0);
	printf("zpcie: seed at %#x; word 0 now %#x (wanted %#x)\n", ramtop, zp_mem_rd(0), word0);
	if (zp_level < 9) {
		return;
	}
	zp_dmp(arm, ZN_SICF_CPUHALT, 0);
	printf("zpcie: the A7 let go (DMP control %#x); waiting for the shared area\n", zp_dmp(arm, 0, 0));
	for (int ms = 0; ms < 5000; ms += 10) {
		uint32_t top = zp_mem_rd(ZN_RAM_TOP - 4);

		if (top != token && top != 0) {
			shared = top;
			printf("zpcie: the firmware is up after %d ms: its shared area at %#x\n", ms, shared);
			break;
		}
		delay_for_interval(10, NSEC_PER_MSEC);
	}
	if (shared == 0) {
		printf("zpcie: no answer in 5 s (top word %#x, A7 DMP control %#x)\n", zp_mem_rd(ZN_RAM_TOP - 4), zp_dmp(arm, 0, 0));
		return;
	}
	if (shared < ZN_RAM_BASE || shared >= ZN_RAM_TOP - 128) {
		return;
	}
	zp_shared = shared;
	/* the shared area is filled in as the firmware starts: watched for 10 s; its console said as it fills */
	for (int s = 0, said_flags = -1; s < 60; s++) {
		uint32_t top = zp_mem_rd(ZN_RAM_TOP - 4), flags, console, rings;

		if (top >= ZN_RAM_BASE && top < ZN_RAM_TOP - 128) {
			shared = zp_shared = top;      /* (the first address the firmware writes is an early one: the last counts) */
		}
		flags = zp_mem_rd(shared);
		console = zp_mem_rd(shared + 20);
		rings = zp_mem_rd(shared + 48);

		if ((int)flags != said_flags)
			printf("zpcie: +%d s: top %#x shared %#x: flags %#x trap %#x assert line %u console %#x ring info %#x mailboxes %#x %#x "
		    "flags2 %#x A7 DMP %#x\n", s, top, shared, flags, zp_mem_rd(shared + 4), zp_mem_rd(shared + 16), console,
		    rings, zp_mem_rd(shared + 40), zp_mem_rd(shared + 44), zp_mem_rd(shared + 80), zp_dmp(arm, 0, 0));
		if (console >= ZN_RAM_BASE && console < ZN_RAM_TOP) {
			zb_wifi_up = 1;     /* (zuma_bt.c waits for it) */
			zp_console(console);
		}
		said_flags = (int)flags;
		if (zp_level >= 10 && s >= 2) {
			break;
		}
		if (flags & 0x600u) {
			printf("zpcie: the firmware %s\n", (flags & 0x400u) ? "trapped" : "asserted");
			break;
		}
		delay_for_interval(1, NSEC_PER_SEC);
	}
}

/*
 * Step 10: the message rings (msgbuf, Broadcom's PCIe protocol; layouts as in Google's GPL bcmdhd headers). The five
 * common rings live in host memory (contiguous, seen uncached); their indices stay in the chip's memory (the host does
 * not take up the firmware's offer to DMA them). Polled: no interrupt is wired.
 */
#define ZM_RINGS                5
#define ZM_CTRL_SUBMIT          0
#define ZM_CTRL_COMPLETE        2
#define ZM_IOC_LEN              8192
#define ZM_RESP_BUFS            4
#define ZM_EVENT_BUFS           8
#define ZM_EVENT_LEN            2048
#define ZM_RESP_ID              1u      /* (packet ids are small: 4096 was refused as invalid) */
#define ZM_EVENT_ID             (ZM_RESP_ID + ZM_RESP_BUFS)

struct zp_ring {
	volatile uint8_t *va;
	uint64_t pa;
	uint16_t items, size;
	uint32_t w_addr, r_addr;        /* its indices, in the chip's memory */
	volatile uint8_t *w_host, *r_host;      /* and their copies in host memory, which the chip DMAs */
	uint32_t wr, rd, seq;
};
static struct zp_ring zp_ring[ZM_RINGS + 1];    /* (+1: the flow ring, zuma_bcm_sta.c) */
static LCK_GRP_DECLARE(zs_lock_group, "zuma-bcm");
static LCK_MTX_DECLARE(zs_lock, &zs_lock_group);  /* every ring access */
static void zs_event(uint32_t type, uint32_t status, uint32_t reason, uint16_t flags);
static void zs_heard_add(volatile const uint8_t *b, uint32_t blen);
static void zs_flow_created(int16_t status, uint16_t ring);
static void zs_flow_deleted(int16_t status, uint16_t ring);
static void zs_start(uint32_t shared);
/*
 * The rx post ring and the rx completion ring 1024 items (12-13; were 512): the firmware asks for 6783 receive buffers
 * (pcie_shared + 34), and with 256 posted it takes them all for what its radio writes into host memory and has none for a
 * frame it copies up itself -- every unicast frame outside an A-MPDU, the ARP and DHCP answers first (the Pixel 8a port's
 * finding on its BCM4389, 11-12: no ARP answer, no DNS, iOS "offline"; 1023 posted fixed it). 1023 posted here too.
 */
static const uint16_t zp_ring_items[ZM_RINGS] = { 64, 1024, 64, 1024, 1024 };
static const uint16_t zp_ring_isize[ZM_RINGS] = { 40, 32, 24, 24, 40 };
static volatile uint8_t *zp_ioc_va, *zp_resp_va, *zp_event_va;
static uint64_t zp_ioc_pa, zp_resp_pa, zp_event_pa;
static uint16_t zp_trans, zp_ioc_wait;
static bool zp_ioc_done;
static int zp_ioc_status;
static uint8_t *zp_ioc_dst;
static uint32_t zp_ioc_dst_len, zp_ioc_got;
static unsigned zp_events;
static volatile uint8_t *zp_idx_va[4];   /* H2D write, H2D read, D2H write, D2H read indices (host side) */
static uint64_t zp_idx_pa[4];

static inline void zp_put32(volatile uint8_t *p, uint32_t v) { *(volatile uint32_t *)(void *)p = v; }
static inline uint32_t zp_get32(volatile const uint8_t *p) { return *(volatile const uint32_t *)(const void *)p; }
/* a completion ring's write index, then nothing after it read earlier: the items it announces may not be read before it */
static inline uint32_t
zp_write_index(struct zp_ring *r)
{
	uint32_t w = zp_get32(r->w_host) % r->items;

	__asm__ volatile ("dmb osh" ::: "memory");
	return w;
}

/* one physically contiguous piece of memory, its caches flushed, seen through a write-combined mapping from then on */
static volatile uint8_t *
zp_dma(uint32_t size, uint64_t *pa)
{
	vm_offset_t va = 0;

	size = (uint32_t)round_page(size);
	if (kmem_alloc_contig(kernel_map, &va, size, PAGE_MASK, 0, 0, KMA_KOBJECT | KMA_ZERO | KMA_DATA,
	    VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
		return NULL;
	}
	FlushPoC_DcacheRegion(va, size);
	*pa = kvtophys(va);
	return (volatile uint8_t *)ml_io_map_wcomb(*pa, size);
}

static void
zp_doorbell(void)
{
	__asm__ volatile ("dsb sy" ::: "memory");
	zp_wr(zp_bar0 + ZB_PCIE_CORE + 0x140, 0x12345678u);      /* host-to-device doorbell 0 (0xa20, the DAR one, hung the boot) */
}

static bool
zp_submit(unsigned id, uint32_t *words)
{
	struct zp_ring *r = &zp_ring[id];
	uint32_t next = (r->wr + 1) % r->items;
	volatile uint8_t *slot;

	if (next == zp_get32(r->r_host) % r->items) {
		printf("zpcie: ring %u full\n", id);
		return false;
	}
	words[0] = (words[0] & 0x00ffffffu) | ((r->seq++ % 253u) << 24);       /* the epoch */
	slot = r->va + r->wr * r->size;
	for (unsigned i = 0; i < r->size / 4u; i++) {
		zp_put32(slot + 4 * i, words[i]);
	}
	__asm__ volatile ("dsb sy" ::: "memory");
	r->wr = next;
	zp_put32(r->w_host, r->wr);
	__asm__ volatile ("dsb sy" ::: "memory");
	zp_doorbell();
	return true;
}

/* a buffer for the chip to answer an ioctl (0xb) or send an event (0xd) into */
static void
zp_post_buffer(uint8_t type, uint32_t id, uint64_t pa, uint16_t len)
{
	uint32_t w[10] = { type, id, len, 0, (uint32_t)pa, (uint32_t)(pa >> 32) };

	(void)zp_submit(ZM_CTRL_SUBMIT, w);
}

static uint8_t zp_seen[48][6];
static unsigned zp_seen_n;
static bool zp_scan_done;

/* an escan result (event 69): wl_escan_result_t (buflen, version, sync id, count) then wl_bss_info_t each */
static void
zp_scan_result(volatile const uint8_t *d, unsigned len, uint32_t status)
{
	uint32_t count, at = 12;

	if (status != 8) {              /* 0: the scan complete; 8: partial results */
		printf("zpcie: scan over (status %u): %u networks heard\n", status, zp_seen_n);
		zp_scan_done = true;
		return;
	}
	if (len < 12) {
		return;
	}
	count = zp_get32(d + 8) >> 16;
	for (uint32_t i = 0; i < count && at + 82 <= len; i++) {
		volatile const uint8_t *b = d + at;
		uint32_t blen = zp_get32(b + 4);
		uint8_t bssid[6], ssid_len = b[18];
		char ssid[33];
		int16_t rssi = (int16_t)(b[78] | b[79] << 8);
		uint16_t chanspec = (uint16_t)(b[72] | b[73] << 8);
		unsigned k;
		bool seen = false;

		for (k = 0; k < 6; k++) {
			bssid[k] = b[8 + k];
		}
		for (k = 0; k < 32 && k < ssid_len; k++) {
			ssid[k] = (b[19 + k] >= 32 && b[19 + k] < 127) ? (char)b[19 + k] : '?';
		}
		ssid[k] = 0;
		for (k = 0; k < zp_seen_n; k++) {
			if (memcmp(zp_seen[k], bssid, 6) == 0) {
				seen = true;
			}
		}
		zs_heard_add(b, blen);
		if (!seen && zp_seen_n < 48) {
			memcpy(zp_seen[zp_seen_n++], bssid, 6);
			printf("zpcie: heard \"%s\" %02x:%02x:%02x:%02x:%02x:%02x channel %u, %d dBm, capability %#x\n", ssid,
			    bssid[0], bssid[1], bssid[2], bssid[3], bssid[4], bssid[5], chanspec & 0xff, rssi, b[16] | b[17] << 8);
		}
		if (blen < 82 || blen > len) {
			break;
		}
		at += blen;
	}
}

static void
zp_event(volatile const uint8_t *e, unsigned len)
{
	/* ethernet header (14), Broadcom's (10), then wl_event_msg_t: version, flags, type, status, reason (big endian) */
	uint32_t type = __builtin_bswap32(zp_get32(e + 28)), status = __builtin_bswap32(zp_get32(e + 32));
	uint32_t reason = __builtin_bswap32(zp_get32(e + 36));
	char ifname[17];

	for (int i = 0; i < 16; i++) {
		ifname[i] = (char)e[24 + 30 + i];
	}
	ifname[16] = 0;
	zp_events++;
	zs_event(type, status, reason, (uint16_t)(e[26] << 8 | e[27]));
	if (type == 69) {
		zp_scan_result(e + 72, len > 72 ? len - 72 : 0, status);
		return;
	}
	if (zp_events <= 40) {
		printf("zpcie: event %u: type %u status %u reason %u (%u bytes, if \"%s\")\n", zp_events, type, status, reason, len,
		    ifname);
	}
}

/* the control completion ring: ioctl answers and events */
static void
zp_poll_control(void)
{
	struct zp_ring *r = &zp_ring[ZM_CTRL_COMPLETE];
	uint32_t w = zp_write_index(r);

	if (r->rd == w) {
		return;
	}
	while (r->rd != w) {
		volatile uint8_t *it = r->va + r->rd * r->size;
		uint8_t type = it[0];
		uint32_t request = zp_get32(it + 4), w8 = zp_get32(it + 8), w12 = zp_get32(it + 12);
		int16_t status = (int16_t)(w8 & 0xffff);

		switch (type) {
		case 0x0a:              /* the ioctl request taken */
			if (status != 0) {
				printf("zpcie: ioctl request refused: status %d\n", status);
				zp_ioc_status = status;
				zp_ioc_done = true;
			}
			break;
		case 0x0c: {            /* the ioctl's answer, in the response buffer REQUEST */
			uint16_t len = (uint16_t)(w12 & 0xffff), trans = (uint16_t)(w12 >> 16);
			uint32_t b = request - ZM_RESP_ID;

			if (b < ZM_RESP_BUFS) {
				if (trans == zp_ioc_wait && zp_ioc_dst != NULL) {
					uint32_t n = len < zp_ioc_dst_len ? len : zp_ioc_dst_len;

					for (uint32_t i = 0; i < n; i++) {
						zp_ioc_dst[i] = zp_resp_va[b * ZM_IOC_LEN + i];
					}
				}
				zp_post_buffer(0x0b, request, zp_resp_pa + b * ZM_IOC_LEN, ZM_IOC_LEN);
			}
			if (trans == zp_ioc_wait) {
				zp_ioc_status = status;
				zp_ioc_got = len;
				zp_ioc_done = true;
			}
			break;
		}
		case 0x0e: {            /* an event, in the event buffer REQUEST */
			uint32_t b = request - ZM_EVENT_ID;

			if (b < ZM_EVENT_BUFS) {
				zp_event(zp_event_va + b * ZM_EVENT_LEN, w12 & 0xffff);
				zp_post_buffer(0x0d, request, zp_event_pa + b * ZM_EVENT_LEN, ZM_EVENT_LEN);
			}
			break;
		}
		case 0x04:              /* a flow ring created */
			zs_flow_created(status, (uint16_t)(w8 >> 16));
			break;
		case 0x06:              /* a flow ring deleted */
			zs_flow_deleted(status, (uint16_t)(w8 >> 16));
			break;
		default:
			printf("zpcie: control completion type %#x: %08x %08x %08x %08x %08x\n", type, zp_get32(it), request, w8, w12,
			    zp_get32(it + 16));
			break;
		}
		r->rd = (r->rd + 1) % r->items;
	}
	zp_put32(r->r_host, r->rd);
	__asm__ volatile ("dsb sy" ::: "memory");
}

/* (zs_lock held) why the firmware is quiet, as it tells it itself */
static void
zp_why(void)
{
	/* why: the shared area's flags (0x400 trapped, 0x200 asserted), the trap record, the console's news */
	uint32_t fl = zp_mem_rd(zp_shared), trap = zp_mem_rd(zp_shared + 4), cons = zp_mem_rd(zp_shared + 20);

	printf("zpcie: firmware flags %#x trap at %#x assert line %u\n", fl, trap, zp_mem_rd(zp_shared + 16));
	if ((fl & 0x400u) && trap >= ZN_RAM_BASE && trap < ZN_RAM_TOP - 96) {
		for (unsigned i = 0; i < 24; i += 6) {
			printf("zpcie: trap +%02x: %08x %08x %08x %08x %08x %08x\n", i * 4, zp_mem_rd(trap + i * 4),
			    zp_mem_rd(trap + i * 4 + 4), zp_mem_rd(trap + i * 4 + 8), zp_mem_rd(trap + i * 4 + 12),
			    zp_mem_rd(trap + i * 4 + 16), zp_mem_rd(trap + i * 4 + 20));
		}
	}
	if (cons >= ZN_RAM_BASE && cons < ZN_RAM_TOP) {
		zp_console(cons);
	}
}

/* an ioctl: IN (IN_LEN bytes) sent, up to OUT_LEN bytes of the answer into OUT; the firmware's status (0: done) */
static int
zp_ioctl(uint32_t cmd, const void *in, uint32_t in_len, void *out, uint32_t out_len)
{
	uint32_t len = in_len > out_len ? in_len : out_len, w[10] = { 0 };
	const uint8_t *src = in;

	int result;

	if (len > ZM_IOC_LEN) {
		len = ZM_IOC_LEN;
	}
	lck_mtx_lock(&zs_lock);
	for (uint32_t i = 0; i < ZM_IOC_LEN && i < ((len + 3) & ~3u); i += 4) {
		uint32_t v = 0;

		for (uint32_t k = 0; k < 4; k++) {
			if (i + k < in_len) {
				v |= (uint32_t)src[i + k] << (8 * k);
			}
		}
		zp_put32(zp_ioc_va + i, v);
	}
	zp_ioc_done = false;
	zp_ioc_status = -999;
	zp_ioc_got = 0;
	zp_ioc_wait = ++zp_trans;
	zp_ioc_dst = out;
	zp_ioc_dst_len = out_len;
	w[0] = 0x09;
	w[1] = 0xfffe;
	w[2] = cmd;
	w[3] = zp_ioc_wait | ((len > 1536 ? 1536 : len) << 16);
	w[4] = len;
	w[6] = (uint32_t)zp_ioc_pa;
	w[7] = (uint32_t)(zp_ioc_pa >> 32);
	if (!zp_submit(ZM_CTRL_SUBMIT, w)) {
		lck_mtx_unlock(&zs_lock);
		return -998;
	}
	for (int ms = 0; ms < 3000 && !zp_ioc_done; ms++) {
		zp_poll_control();
		if (!zp_ioc_done) {
			delay_for_interval(1, NSEC_PER_MSEC);
		}
	}
	zp_ioc_dst = NULL;
	if (!zp_ioc_done) {
		printf("zpcie: ioctl %u: no answer in 3 s (control submit read %u of %u; completion write %u)\n", cmd,
		    zp_get32(zp_ring[0].r_host), zp_ring[0].wr, zp_get32(zp_ring[2].w_host));
		{
			zp_why();
		}
		lck_mtx_unlock(&zs_lock);
		return -997;
	}
	result = zp_ioc_status;
	lck_mtx_unlock(&zs_lock);
	return result;
}

static int
zp_iovar_get(const char *name, void *out, uint32_t out_len)
{
	uint8_t buf[64] = { 0 };
	size_t n = strlen(name) + 1;

	if (n > sizeof(buf)) {
		return -996;
	}
	memcpy(buf, name, n);
	return zp_ioctl(262, buf, (uint32_t)n, out, out_len);
}

static int
zp_iovar_set(const char *name, const void *data, uint32_t len)
{
	size_t n = strlen(name) + 1;
	uint8_t *buf = kalloc_data(n + len, Z_WAITOK | Z_ZERO);
	int status;

	if (buf == NULL) {
		return -995;
	}
	memcpy(buf, name, n);
	memcpy(buf + n, data, len);
	status = zp_ioctl(263, buf, (uint32_t)(n + len), NULL, 0);
	kfree_data(buf, n + len);
	return status;
}

/* a blob (CLM, TX power caps) in 1400-byte pieces: flag (handler version 1 << 12, begin 2, end 4), type 2, length, crc 0 */
static void
zp_blob(const char *iovar, const char *file)
{
	uint64_t size = 0;
	const uint8_t *data = hakios_image_file("fw", file, &size, NULL);
	uint8_t *piece;
	char status_name[40];
	uint32_t status = 0;
	int err = 0;

	if (data == NULL || size == 0) {
		printf("zpcie: fw/%s missing\n", file);
		return;
	}
	if ((piece = kalloc_data(12 + 1400, Z_WAITOK | Z_ZERO)) == NULL) {
		return;
	}
	for (uint64_t off = 0; off < size && err == 0; off += 1400) {
		uint32_t n = (uint32_t)(size - off < 1400 ? size - off : 1400);
		uint16_t flag = (uint16_t)((1u << 12) | (off == 0 ? 2u : 0u) | (off + n >= size ? 4u : 0u)), type = 2;

		memcpy(piece, &flag, 2);
		memcpy(piece + 2, &type, 2);
		memcpy(piece + 4, &n, 4);
		memset(piece + 8, 0, 4);
		memcpy(piece + 12, data + off, n);
		err = zp_iovar_set(iovar, piece, 12 + n);
	}
	kfree_data(piece, 12 + 1400);
	snprintf(status_name, sizeof(status_name), "%s_status", iovar);
	(void)zp_iovar_get(status_name, &status, sizeof(status));
	printf("zpcie: %s: %llu bytes of %s: %s %d; %s %u\n", iovar, size, file, err == 0 ? "sent" : "refused", err, status_name,
	    status);
}

static void
zp_msgbuf(uint32_t shared)
{
	uint32_t flags = zp_mem_rd(shared), info = zp_mem_rd(shared + 48), ringmem, h2d_w, h2d_r, d2h_w, d2h_r, cap;
	uint8_t answer[256];
	int err;

	if (info < ZN_RAM_BASE || info >= ZN_RAM_TOP) {
		printf("zpcie: no ring info (%#x)\n", info);
		return;
	}
	ringmem = zp_mem_rd(info);
	h2d_w = zp_mem_rd(info + 4);
	h2d_r = zp_mem_rd(info + 8);
	d2h_w = zp_mem_rd(info + 12);
	d2h_r = zp_mem_rd(info + 16);
	printf("zpcie: rings: flags %#x (protocol %u, %u-byte indices), ring memory %#x, indices H2D %#x/%#x D2H %#x/%#x, "
	    "queues %#x %#x\n", flags, flags & 0xff, (flags & 0x100000) ? 2 : 4, ringmem, h2d_w, h2d_r, d2h_w, d2h_r,
	    zp_mem_rd(info + 52), zp_mem_rd(info + 56));
	if (flags & 0x100000) {
		printf("zpcie: 2-byte indices not handled: stopped\n");
		return;
	}
	/* the indices in host memory, as Google's driver does when the firmware offers DMA'd indices (it does: flag 0x10000) */
	for (unsigned k = 0; k < 4; k++) {
		if ((zp_idx_va[k] = zp_dma(PAGE_SIZE, &zp_idx_pa[k])) == NULL) {
			printf("zpcie: no memory for the indices\n");
			return;
		}
		zp_mem_wr(info + 20 + 8 * k, (uint32_t)zp_idx_pa[k]);
		zp_mem_wr(info + 24 + 8 * k, (uint32_t)(zp_idx_pa[k] >> 32));
	}
	for (unsigned id = 0; id < ZM_RINGS; id++) {
		struct zp_ring *r = &zp_ring[id];
		uint32_t mem = ringmem + 16 * id;

		r->items = zp_ring_items[id];
		r->size = zp_ring_isize[id];
		if ((r->va = zp_dma((uint32_t)r->items * r->size, &r->pa)) == NULL) {
			printf("zpcie: no memory for ring %u\n", id);
			return;
		}
		r->w_addr = id < 2 ? h2d_w + 4 * id : d2h_w + 4 * (id - 2);
		r->r_addr = id < 2 ? h2d_r + 4 * id : d2h_r + 4 * (id - 2);
		r->w_host = id < 2 ? zp_idx_va[0] + 4 * id : zp_idx_va[2] + 4 * (id - 2);
		r->r_host = id < 2 ? zp_idx_va[1] + 4 * id : zp_idx_va[3] + 4 * (id - 2);
		zp_mem_wr(mem + 4, r->items | ((uint32_t)r->size << 16));
		zp_mem_wr(mem + 8, (uint32_t)r->pa);
		zp_mem_wr(mem + 12, (uint32_t)(r->pa >> 32));
		zp_mem_wr(r->w_addr, 0);
		zp_mem_wr(r->r_addr, 0);
		printf("zpcie: ring %u: %u x %u bytes at %#llx (ring memory word 0 %#x)\n", id, r->items, r->size, r->pa,
		    zp_mem_rd(mem));
	}
	zp_ioc_va = zp_dma(ZM_IOC_LEN, &zp_ioc_pa);
	zp_resp_va = zp_dma(ZM_IOC_LEN * ZM_RESP_BUFS, &zp_resp_pa);
	zp_event_va = zp_dma(ZM_EVENT_LEN * ZM_EVENT_BUFS, &zp_event_pa);
	{
		uint64_t scratch_pa = 0;

		if (zp_dma(PAGE_SIZE, &scratch_pa) == NULL || zp_ioc_va == NULL || zp_resp_va == NULL || zp_event_va == NULL) {
			printf("zpcie: no memory for the buffers\n");
			return;
		}
		zp_mem_wr(shared + 56, (uint32_t)scratch_pa);
		zp_mem_wr(shared + 60, (uint32_t)(scratch_pa >> 32));
		zp_mem_wr(shared + 52, 8);
	}
	/*
	 * The host's abilities: the protocol version, host-ready, no device-wake pin, no trap on UR (what reached the firmware:
	 * it read the control ring). zpcie_hostcap=N writes N instead. (12-13: doorbells 0xa20/0xa24 and reading 0xc30 instead
	 * hung the whole boot: kept off.)
	 */
	cap = (flags & 0xff) | 0x400u | 0x1000u | 0x800000u;
	(void)PE_parse_boot_argn("zpcie_hostcap", &cap, sizeof(cap));
	zp_mem_wr(shared + 84, cap);
	__asm__ volatile ("dsb sy" ::: "memory");
	zp_wr(zp_bar0 + ZB_PCIE_CORE + 0x144, 0x12345678u);     /* doorbell 1: the host is ready */
	printf("zpcie: host capabilities %#x written, host ready rung\n", cap);
	delay_for_interval(50, NSEC_PER_MSEC);
	zp_console(zp_mem_rd(shared + 20));
	for (uint32_t i = 0; i < ZM_RESP_BUFS; i++) {
		zp_post_buffer(0x0b, ZM_RESP_ID + i, zp_resp_pa + i * ZM_IOC_LEN, ZM_IOC_LEN);
	}
	for (uint32_t i = 0; i < ZM_EVENT_BUFS; i++) {
		zp_post_buffer(0x0d, ZM_EVENT_ID + i, zp_event_pa + i * ZM_EVENT_LEN, ZM_EVENT_LEN);
	}
	delay_for_interval(20, NSEC_PER_MSEC);
	printf("zpcie: %u buffers posted: control submit read index %u (written %u), completion write index %u\n",
	    ZM_RESP_BUFS + ZM_EVENT_BUFS, zp_get32(zp_ring[0].r_host), zp_ring[0].wr, zp_get32(zp_ring[2].w_host));
	if (zp_level < 11) {
		return;
	}
	memset(answer, 0, sizeof(answer));
	err = zp_ioctl(1, NULL, 0, answer, 4);
	printf("zpcie: WLC_GET_VERSION: %d, version %u\n", err, answer[0] | answer[1] << 8);
	zp_console(zp_mem_rd(shared + 20));
	if (err == -997) {
		return;
	}
	memset(answer, 0, sizeof(answer));
	err = zp_iovar_get("cur_etheraddr", answer, 6);
	printf("zpcie: cur_etheraddr: %d, %02x:%02x:%02x:%02x:%02x:%02x\n", err, answer[0], answer[1], answer[2], answer[3],
	    answer[4], answer[5]);
	memset(answer, 0, sizeof(answer));
	err = zp_iovar_get("ver", answer, sizeof(answer) - 1);
	for (unsigned i = 0; i < sizeof(answer) - 1; i++) {
		if (answer[i] == '\n' || answer[i] == '\r') {
			answer[i] = ' ';
		}
	}
	printf("zpcie: ver: %d, \"%s\"\n", err, (char *)answer);
	if (zp_level < 12) {
		return;
	}
	zp_blob("clmload", "bcmdhd_clm.blob_4390_b1");
	zp_blob("txcapload", "bcmdhd_txcap.blob_4390_b1");
	zp_console(zp_mem_rd(shared + 20));
	err = zp_ioctl(2, NULL, 0, NULL, 0);    /* WLC_UP */
	printf("zpcie: WLC_UP: %d\n", err);
	for (int ms = 0; ms < 2000; ms++) {
		zp_poll_control();
		delay_for_interval(1, NSEC_PER_MSEC);
	}
	if (zp_level >= 13) {
		uint8_t ext[4 + 24] = { 1, 1, 24, 0 };  /* event_msgs_ext: version 1, command 1 (set the bits given), 24 bytes */
		uint8_t params[8 + 80];
		uint32_t v, scan_ver = 0;
		int32_t m1 = -1;

		ext[4 + 69 / 8] |= (uint8_t)(1u << (69 % 8));        /* the escan results */
		printf("zpcie: event_msgs_ext: %d\n", zp_iovar_set("event_msgs_ext", ext, sizeof(ext)));
		{
			/* wl_scan_version_t: its version (1), its length (6), then the scan's major version */
			uint16_t sv[4] = { 0 };

			err = zp_iovar_get("scan_ver", sv, sizeof(sv));
			scan_ver = sv[0] == 1 && sv[1] >= 6 ? sv[2] : sv[0];
			printf("zpcie: scan_ver: %d, %u %u %u: the scan's version %u\n", err, sv[0], sv[1], sv[2], scan_ver);
		}
		if (err != 0 || scan_ver < 2) {
			scan_ver = 2;
		}
		/*
		 * escan (wlioctl.h wl_escan_params_v4_t): version, action 1 (start), sync id; then wl_scan_params_v4_t: version,
		 * length, SSID (36) at 4, BSSID 40, BSS type 46, SSID type 47, scan type 48, scan type ext 52, probes 56, active
		 * 60, passive 64, home 68, [scan_tx_cnt 72 when the firmware was built with WL_SCAN_TX], channel count. Both lengths
		 * tried (76, then 80).
		 */
		for (unsigned len = 76; len <= 80; len += 4) {
			memset(params, 0, sizeof(params));
			v = scan_ver;
			memcpy(params, &v, 4);
			params[4] = 1;
			params[6] = 0x34;
			params[8] = (uint8_t)scan_ver;
			params[10] = (uint8_t)len;
			memset(params + 8 + 40, 0xff, 6);
			params[8 + 46] = 2;
			for (unsigned k = 56; k < len - 4; k += 4) {
				memcpy(params + 8 + k, &m1, 4);
			}
			err = zp_iovar_set("escan", params, 8 + len);
			printf("zpcie: escan (version %u, %u bytes): %d\n", scan_ver, len, err);
			if (err == 0) {
				break;
			}
		}
		for (int ms = 0; ms < 10000 && !zp_scan_done; ms++) {
			zp_poll_control();
			delay_for_interval(1, NSEC_PER_MSEC);
		}
	}
	zp_console(zp_mem_rd(shared + 20));
	printf("zpcie: %u events so far\n", zp_events);
	if (zp_level >= 14) {
		zs_start(shared);
	}
}

#include "zuma_bcm_sta.c"

/* step 6: the chip's cores; then the firmware (7-9) */
static void
zp_chip_survey(void)
{
	zp_nci_scan();
	zp_firmware();
	if (zp_level >= 10 && zp_shared != 0) {
		int32_t later = 60;

		/* the rings only once the system is up (zpcie_rings_delay=S, default 60): a test that hangs cannot stop a boot */
		(void)PE_parse_boot_argn("zpcie_rings_delay", &later, sizeof(later));
		printf("zpcie: the rings in %d s\n", later);
		delay_for_interval((uint64_t)later, NSEC_PER_SEC);
	}
	if (zp_level >= 10 && zp_shared != 0 && !(zp_mem_rd(zp_shared) & 0x600u)) {
		zp_msgbuf(zp_shared);
	}
}

static void
zp_thread(__unused void *arg, __unused wait_result_t result)
{
	delay_for_interval((uint64_t)zp_delay_s, NSEC_PER_SEC);
	zp_say("as found");
	if (zp_level < 2) {
		return;
	}
	zp_power_on();
	zp_say("powered");
	if (zp_level < 3) {
		return;
	}
	if (!zp_phy_config()) {
		printf("zpcie: the PHY did not lock: stopped\n");
		return;
	}
	zp_say("PHY set");
	if (zp_level < 4) {
		return;
	}
	if (!zp_establish()) {
		printf("zpcie: no link after ten tries: stopped\n");
		return;
	}
	zp_linked = true;
	if (zp_level < 5) {
		return;
	}
	if (!zp_enumerate() || zp_level < 6) {
		return;
	}
	zp_chip_survey();
}

void hakios_zuma_pcie_init(void);

void
hakios_zuma_pcie_init(void)
{
	thread_t thread;

	if (!PE_parse_boot_argn("zpcie", &zp_level, sizeof(zp_level)) || zp_level <= 0) {
		return;
	}
	(void)PE_parse_boot_argn("zpcie_gen", &zp_gen, sizeof(zp_gen));
	(void)PE_parse_boot_argn("zpcie_delay", &zp_delay_s, sizeof(zp_delay_s));
	if (zp_gen < 1 || zp_gen > 3) {
		zp_gen = 2;
	}
	zp_elbi = ml_io_map(ZP_ELBI_PHYS, 0x2000);
	zp_soc = ml_io_map(ZP_SOC_PHYS, 0x5000);
	zp_udbg = ml_io_map(ZP_UDBG_PHYS, 0xd000);
	zp_phy = ml_io_map(ZP_PHY_PHYS, 0x3000);
	zp_pcs = ml_io_map(ZP_PCS_PHYS, 0x5000);
	zp_dbi = ml_io_map(ZP_DBI_PHYS, 0x1000);
	zp_atu = ml_io_map(ZP_ATU_PHYS, 0x1000);
	zp_cfg = ml_io_map(ZP_CFG_PHYS, 0x2000);
	zp_pins = ml_io_map(ZP_GPIO_HSI1_PHYS, 0x1000);
	(void)zp_mem;
	if (!zp_elbi || !zp_soc || !zp_udbg || !zp_phy || !zp_pcs || !zp_dbi || !zp_atu || !zp_cfg || !zp_pins) {
		printf("zpcie: a block could not be mapped\n");
		return;
	}
	printf("zpcie: Wi-Fi's PCIe (channel 1), zpcie=%d, Gen%d at most\n", zp_level, zp_gen);
	if (kernel_thread_start(zp_thread, NULL, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	}
}
