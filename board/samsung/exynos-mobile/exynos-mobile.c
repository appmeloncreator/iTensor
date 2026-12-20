// SPDX-License-Identifier: GPL-2.0
/*
 * Samsung Exynos Generic Board Source (for mobile devices)
 *
 * Copyright (c) 2025 Kaustabh Chakraborty <kauschluss@disroot.org>
 */

#include <asm/armv8/mmu.h>
#include <asm/io.h>
#include <linux/libfdt.h>
#include <blk.h>
#include <bootflow.h>
#include <ctype.h>
#include <dm/ofnode.h>
#include <efi.h>
#include <efi_loader.h>
#include <env.h>
#include <errno.h>
#include <init.h>
#include <linux/sizes.h>
#include <lmb.h>
#include <part.h>
#include <stdbool.h>
#include <string.h>

DECLARE_GLOBAL_DATA_PTR;

#define lmb_alloc(size, addr) \
	lmb_alloc_mem(LMB_MEM_ALLOC_ANY, SZ_2M, addr, size, LMB_NONE)

struct efi_fw_image fw_images[] = {
	{
		.fw_name = u"UBOOT_BOOT_PARTITION",
		.image_index = 1,
	},
};

struct efi_capsule_update_info update_info = {
	.dfu_string = NULL,
	.images = fw_images,
	.num_images = ARRAY_SIZE(fw_images),
};

/*
 * The memory mapping includes all DRAM banks, along with the
 * peripheral block, and a sentinel at the end. This is filled in
 * dynamically.
 */
static struct mm_region exynos_mem_map[CONFIG_NR_DRAM_BANKS + 2] = {
	{
		/* Peripheral MMIO block */
		.virt = 0x10000000UL,
		.phys = 0x10000000UL,
		.size = 0x10000000UL,
		.attrs = PTE_BLOCK_MEMTYPE(MT_DEVICE_NGNRNE) |
			 PTE_BLOCK_NON_SHARE | PTE_BLOCK_PXN | PTE_BLOCK_UXN,
	},
};

struct mm_region *mem_map = exynos_mem_map;

static const char *exynos_prev_bl_get_bootargs(void)
{
	void *prev_bl_fdt_base = (void *)get_prev_bl_fdt_addr();
	int chosen_node_offset, ret;
	const struct fdt_property *bootargs_prop;

	ret = fdt_check_header(prev_bl_fdt_base);
	if (ret < 0) {
		log_err("%s: FDT is invalid (FDT_ERR %d)\n", __func__, ret);
		return NULL;
	}

	ret = fdt_path_offset(prev_bl_fdt_base, "/chosen");
	chosen_node_offset = ret;
	if (ret < 0) {
		log_err("%s: /chosen node not found (FDT_ERR %d)\n", __func__,
			ret);
		return NULL;
	}

	bootargs_prop = fdt_get_property(prev_bl_fdt_base, chosen_node_offset,
					 "bootargs", &ret);
	if (!bootargs_prop) {
		log_err("%s: /chosen/bootargs property not found (FDT_ERR %d)\n",
			__func__, ret);
		return NULL;
	}

	return bootargs_prop->data;
}

static void exynos_parse_dram_banks(const void *fdt_base)
{
	u64 mem_addr, mem_size = 0;
	u32 na, ns, i;
	int index = 1;
	int offset;

	if (fdt_check_header(fdt_base) < 0)
		return;

	/* #address-cells and #size-cells as defined in the fdt root. */
	na = fdt_address_cells(fdt_base, 0);
	ns = fdt_size_cells(fdt_base, 0);

	fdt_for_each_subnode(offset, fdt_base, 0) {
		if (strncmp(fdt_get_name(fdt_base, offset, NULL), "memory", 6))
			continue;

		for (i = 0; ; i++) {
			if (index > CONFIG_NR_DRAM_BANKS)
				break;

			mem_addr = fdtdec_get_addr_size_fixed(fdt_base, offset,
							      "reg", i, na, ns,
							      &mem_size, false);
			if (mem_addr == FDT_ADDR_T_NONE)
				break;

			if (!mem_size)
				continue;

			mem_map[index].phys = mem_addr;
			mem_map[index].virt = mem_addr;
			mem_map[index].size = mem_size;
			mem_map[index].attrs = PTE_BLOCK_MEMTYPE(MT_NORMAL) |
					       PTE_BLOCK_INNER_SHARE;
			index++;
		}
	}
}

/* only for misc_init_r(): the eMMC and its fastboot buffer (HakiOS caiman builds without them) */
#if IS_ENABLED(CONFIG_MISC_INIT_R)
static void exynos_env_setup(void)
{
	const char *bootargs = exynos_prev_bl_get_bootargs();
	const char *dev_compatible, *soc_compatible;
	char *ptr;
	char buf[128];
	int nr_compatibles;
	int offset;
	int ret;

	if (bootargs) {
		/* Read the cmdline property which stores the serial number. */
		ret = cmdline_get_arg(bootargs, "androidboot.serialno", &offset);
		if (ret > 0) {
			strlcpy(buf, bootargs + offset, ret);
			env_set("serial#", buf);
		}
	}

	nr_compatibles = ofnode_read_string_count(ofnode_root(), "compatible");
	if (nr_compatibles < 2) {
		log_warning("%s: expected 2 or more compatible strings\n",
			    __func__);
		return;
	}

	ret = ofnode_read_string_index(ofnode_root(), "compatible",
				       nr_compatibles - 1, &soc_compatible);
	if (ret) {
		log_warning("%s: failed to read SoC compatible\n",
			    __func__);
		return;
	}

	ret = ofnode_read_string_index(ofnode_root(), "compatible", 0,
				       &dev_compatible);
	if (ret) {
		log_warning("%s: failed to read device compatible\n",
			    __func__);
		return;
	}

	/* <manufacturer>,<soc> => platform = <soc> */
	ptr = strchr(soc_compatible, ',');
	if (ptr)
		soc_compatible = ptr + 1;
	env_set("platform", soc_compatible);

	/* <manufacturer>,<codename> => board = <manufacturer>-<codename> */
	strlcpy(buf, dev_compatible, sizeof(buf) - 1);
	ptr = strchr(buf, ',');
	if (ptr)
		*ptr = '-';
	env_set("board", buf);

	/*
	 * NOTE: Board name usually goes as <manufacturer>-<codename>, but
	 * upstream device trees for Exynos SoCs are <soc>-<codename>.
	 * Extraction of <codename> from the board name is required.
	 */
	ptr = strchr(dev_compatible, ',');
	if (ptr)
		dev_compatible = ptr + 1;

	/* EFI booting requires the path to correct DTB, specify it here. */
	snprintf(buf, sizeof(buf), "exynos/%s-%s.dtb", soc_compatible,
		 dev_compatible);
	env_set("fdtfile", buf);
}

static int exynos_blk_env_setup(void)
{
	const char *blk_ifname;
	int blk_dev = 0;
	struct blk_desc *blk_desc;
	struct disk_partition info = {0};
	unsigned long largest_part_start = 0, largest_part_size = 0;
	static char dfu_string[32];
	int i;

	blk_ifname = "mmc";
	blk_desc = blk_get_dev(blk_ifname, blk_dev);
	if (!blk_desc) {
		log_err("%s: required mmc device not available\n", __func__);
		return -ENODEV;
	}

	for (i = 1; i < CONFIG_EFI_PARTITION_ENTRIES_NUMBERS; i++) {
		if (part_get_info(blk_desc, i, &info))
			continue;

		if (!update_info.dfu_string &&
		    !strncasecmp(info.name, "boot", strlen("boot"))) {
			snprintf(dfu_string, sizeof(dfu_string),
				 "mmc %d=u-boot.bin part %d %d", blk_dev,
				 blk_dev, i);
			update_info.dfu_string = dfu_string;
		}

		if (info.start > largest_part_size) {
			largest_part_start = info.start;
			largest_part_size = info.size;
		}
	}

	if (largest_part_size) {
		env_set("blkmap_blk_ifname", blk_ifname);
		env_set_ulong("blkmap_blk_dev", blk_dev);
		env_set_ulong("blkmap_blk_nr", largest_part_start);
		env_set_hex("blkmap_size_r", largest_part_size);
	} else {
		log_warning("%s: no qualified partition for blkmap, skipping\n",
			    __func__);
	}

	return 0;
}

static int exynos_fastboot_setup(void)
{
	struct blk_desc *blk_dev;
	struct disk_partition info = {0};
	char buf[128];
	phys_addr_t addr;
	int offset, i, j;

	/* Allocate and define buffer address for fastboot interface. */
	if (lmb_alloc(CONFIG_FASTBOOT_BUF_SIZE, &addr)) {
		log_err("%s: failed to allocate fastboot buffer\n", __func__);
		return -ENOMEM;
	}
	env_set_hex("fastboot_addr_r", addr);

	blk_dev = blk_get_dev("mmc", CONFIG_FASTBOOT_FLASH_MMC_DEV);
	if (!blk_dev) {
		log_err("%s: required mmc device not available\n", __func__);
		return -ENODEV;
	}

	strcpy(buf, "fastboot_partition_alias_");
	offset = strlen(buf);

	for (i = 1; i < CONFIG_EFI_PARTITION_ENTRIES_NUMBERS; i++) {
		if (part_get_info(blk_dev, i, &info))
			continue;

		/*
		 * The partition name must be lowercase (stored in buf[]),
		 * as is expected in all fastboot partitions ...
		 */
		strlcpy(buf + offset, info.name, sizeof(buf) - offset);
		for (j = offset; buf[j]; j++)
			buf[j] = tolower(buf[j]);
		if (!strcmp(buf + offset, info.name))
			continue;
		/*
		 * ... However, if that isn't the case, a fastboot
		 * partition alias must be defined to establish it.
		 */
		env_set(buf, info.name);
	}

	return 0;
}
#endif

int board_fdt_blob_setup(void **fdtp)
{
	/* If internal FDT is not available, use the external FDT instead. */
	if (fdt_check_header(*fdtp))
		*fdtp = (void *)get_prev_bl_fdt_addr();

	return 0;
}

int timer_init(void)
{
	ofnode timer_node;

	/*
	 * In a lot of Exynos devices, the previous bootloader does not
	 * set CNTFRQ_EL0 properly. However, the timer node in
	 * devicetree has the correct frequency, use that instead.
	 */
	timer_node = ofnode_by_compatible(ofnode_null(), "arm,armv8-timer");
	gd->arch.timer_rate_hz = ofnode_read_u32_default(timer_node,
							 "clock-frequency", 0);

	return 0;
}

/*
 * HakiOS, Pixel 9 Pro (caiman, zumapro): the bootloader's framebuffer is placed at boot, so the tree's
 * simple-framebuffer address is a guess. DPP0's RDMA base (0x19900040) holds the live one (caiman-xnu's shim reads
 * it the same way); it is written into the tree before the video driver probes. The panel runs in DSI command mode
 * and the bootloader leaves DECON0's trigger masked (TRIG_CON 0x19470030 = 0x3070): 0x3061 unmasks it, as on the
 * Pixel 6/7/8 family, so what U-Boot draws reaches the panel. Only the exact masked value is changed.
 */
#define CAIMAN_DPP0_RDMA_BASE	0x19900040UL
#define CAIMAN_DECON0_TRIG_CON	0x19470030UL
#define CAIMAN_FB_BYTES		(1280ULL * 2856 * 4)

static u32 caiman_fb_live __section(".data");
static u32 caiman_trig_was __section(".data");

static void caiman_fb_fixup(void *fdt)
{
	fdt64_t reg[2];
	int off;
	u32 fb;

	if (fdt_node_check_compatible(fdt, 0, "google,caiman"))
		return;

	caiman_trig_was = readl(CAIMAN_DECON0_TRIG_CON);
	if (caiman_trig_was == 0x3070)
		writel(0x3061, CAIMAN_DECON0_TRIG_CON);

	fb = readl(CAIMAN_DPP0_RDMA_BASE);
	caiman_fb_live = fb;
	if (fb < 0x80000000)
		return;
	off = fdt_path_offset(fdt, "/chosen/framebuffer@fac00000");
	if (off < 0)
		return;
	reg[0] = cpu_to_fdt64(fb);
	reg[1] = cpu_to_fdt64(CAIMAN_FB_BYTES);
	fdt_setprop_inplace(fdt, off, "reg", reg, sizeof(reg));
}

/*
 * What Google's bootloader said, kept for Darwin's modem driver (drivers/board/zuma_modem.c): its device tree and the
 * boot configuration behind the RAM disk hold this phone's hardware revision and identity, and are gone later. Copied
 * into the modem's reserved memory (cp_rmem_1, no-map): { magic, version, tree size, configuration size }, the tree at
 * +0x1000, the configuration at +0x1f0000. The caches are off here, so the copy is in RAM; whole aligned words only.
 */
#define CAIMAN_ABL_COPY		0xe9e00000UL
#define CAIMAN_ABL_MAGIC	0x42414b48

static void caiman_copy_words(unsigned long to, unsigned long from, u32 bytes)
{
	u32 i;

	for (i = 0; i < bytes; i += 4)
		writel(readl(from + i), to + i);
}

static void caiman_keep_abl(const void *own)
{
	const void *abl = (const void *)get_prev_bl_fdt_addr();
	const fdt32_t *p;
	u32 tree = 0, config = 0, bytes;
	unsigned long end;
	int off, len;

	if (fdt_node_check_compatible(own, 0, "google,caiman"))
		return;
	if (abl && !((unsigned long)abl & 3) && !fdt_check_header(abl) && fdt_totalsize(abl) <= 0x1ef000) {
		tree = ALIGN(fdt_totalsize(abl), 4);
		caiman_copy_words(CAIMAN_ABL_COPY + 0x1000, (unsigned long)abl, tree);
		off = fdt_path_offset(abl, "/chosen");
		p = off < 0 ? NULL : fdt_getprop(abl, off, "linux,initrd-end", &len);
		if (p && (len == 4 || len == 8)) {
			end = fdt32_to_cpu(p[0]);
			if (len == 8)
				end = end << 32 | fdt32_to_cpu(p[1]);
			/* "#BOOTCONFIG\n" closes it, its size and sum before that */
			if (end > 0x80100000UL && end < 0x100000000UL && !(end & 3) &&
			    readl(end - 12) == 0x4f4f4223 && readl(end - 8) == 0x4e4f4354 && readl(end - 4) == 0x0a474946) {
				bytes = readl(end - 20);
				if (bytes && bytes <= 0x10000 && !(bytes & 3)) {
					caiman_copy_words(CAIMAN_ABL_COPY + 0x1f0000, end - 20 - bytes, bytes);
					config = bytes;
				}
			}
		}
	}
	writel(1, CAIMAN_ABL_COPY + 4);
	writel(tree, CAIMAN_ABL_COPY + 8);
	writel(config, CAIMAN_ABL_COPY + 12);
	writel(CAIMAN_ABL_MAGIC, CAIMAN_ABL_COPY);
}

int board_early_init_f(void)
{
	exynos_parse_dram_banks(gd->fdt_blob);
	caiman_keep_abl(gd->fdt_blob);
	caiman_fb_fixup((void *)gd->fdt_blob);

	return 0;
}

int dram_init(void)
{
	unsigned int i;

	/* Select the largest RAM bank for U-Boot. */
	for (i = 0; i < CONFIG_NR_DRAM_BANKS; i++) {
		if (gd->ram_size < mem_map[i + 1].size) {
			gd->ram_base = mem_map[i + 1].phys;
			gd->ram_size = mem_map[i + 1].size;
		}
	}

	return 0;
}

int dram_init_banksize(void)
{
	unsigned int i;

	for (i = 0; i < CONFIG_NR_DRAM_BANKS; i++) {
		gd->dram[i].start = mem_map[i + 1].phys;
		gd->dram[i].size = mem_map[i + 1].size;
	}

	return 0;
}

int board_init(void)
{
	if (caiman_fb_live || caiman_trig_was)
		printf("caiman: framebuffer at 0x%08x (DPP0 RDMA), DECON0 TRIG_CON was 0x%x\n",
		       caiman_fb_live, caiman_trig_was);

	return 0;
}

#if IS_ENABLED(CONFIG_MISC_INIT_R)
int misc_init_r(void)
{
	int ret;

	exynos_env_setup();

	ret = exynos_blk_env_setup();
	if (ret)
		return ret;

	return exynos_fastboot_setup();
}
#endif
