/*
 * The Tensor G4's video encoder: Samsung's MFC v16.6 at 0x1a4d0000 behind its own SysMMU v9 at 0x1a470000, in a power
 * domain of its own (pd-mfc, PMU 0x15462080). Facts from the device tree (mfc, sysmmu@1A470000) and Google's published
 * driver (kernel/google-modules/soc/gs, drivers/media/platform/exynos/mfc); the code here is this port's.
 *
 * H.264 in hardware: 828x1792 takes about 10 ms a frame, and no processor time to speak of. Its firmware is Google's
 * (vendor partition, firmware/mfc_fw.bin), read from /private/var/hakios/fw at the first use. Who encodes with it:
 * components/video/inject_mfc.c.
 *
 * Boot-arg mfc=N: 0 (default) nothing; 1 /dev/hakios-mfc; 9 the same with the developer's calls (registers of this
 * block only, memory behind its SysMMU), root's. Nothing is touched before the device is opened.
 */
#include <kern/clock.h>
#include <kern/kalloc.h>
#include <kern/locks.h>
#include <kern/sched_prim.h>
#include <kern/startup.h>
#include <kern/thread.h>
#include <kern/thread_call.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <miscfs/devfs/devfs.h>
#include <pexpert/pexpert.h>
#include <sys/conf.h>
#include <sys/kauth.h>
#include <sys/proc.h>
#include <sys/systm.h>
#include <sys/vnode.h>
#include <sys/vnode_internal.h>
#include <vm/vm_kern.h>
#include <vm/vm_kern_xnu.h>   /* HakiOS: kmem_alloc and KMA_* moved here in xnu-12377 */
#include <vm/pmap.h>
#include <sys/ioccom.h>

extern vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
extern uint64_t kvtophys(vm_offset_t va);

#define MFC_PHYS        0x1a4d0000ULL
#define MFC_SYSMMU_PHYS 0x1a470000ULL
#define MFC_CMU_PHYS    0x1a400000ULL
#define PMU_MFC_CONFIG  0x15462080ULL
#define PMU_MFC_STATUS  0x15462084ULL
#define TZPC_MFC        0x1a410204ULL

#define SMC_PMU_SEC_REG         0x82000504ULL
#define SMC_PREPARE_PD_ONOFF    0x82000410ULL

static uint32_t mode;
static volatile uint8_t *mfc, *mmu, *cmu, *pmu;
static bool powered;
static LCK_GRP_DECLARE(mfc_group, "hakios mfc");
static LCK_MTX_DECLARE(mfc_lock, &mfc_group);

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

static uint64_t
smc(uint64_t function, uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4)
{
	register uint64_t x0 __asm__("x0") = function, x1 __asm__("x1") = a1, x2 __asm__("x2") = a2, x3 __asm__("x3") = a3;
	register uint64_t x4 __asm__("x4") = a4;

	__asm__ volatile ("smc #0" : "+r" (x0), "+r" (x1), "+r" (x2), "+r" (x3), "+r" (x4) : :
	    "x5", "x6", "x7", "x8", "x9", "x10", "x11", "x12", "x13", "x14", "x15", "x16", "x17", "memory");
	return x0;
}

/* ---- power ---- */

static bool
mfc_power(bool on)
{
	if (on == powered) {
		return true;
	}
	if (!on) {
		(void)smc(SMC_PREPARE_PD_ONOFF, 0, TZPC_MFC, 2, 0);
	}
	uint64_t r = smc(SMC_PMU_SEC_REG, PMU_MFC_CONFIG, 2 /* read-modify-write */, 1, on ? 1 : 0);
	uint32_t status = 0;
	for (int i = 0; i < 2000; i++) {
		status = rd(pmu, PMU_MFC_STATUS & 0xfff);          /* (read directly: the monitor refuses it, -22) */
		if ((status & 1) == (on ? 1u : 0u)) {
			break;
		}
		delay(10);
	}
	if ((status & 1) != (on ? 1u : 0u)) {
		printf("zuma mfc: power %s failed: monitor %lld, status 0x%x\n", on ? "on" : "off", (long long)r, status);
		return false;
	}
	powered = on;
	if (on) {
		r = smc(SMC_PREPARE_PD_ONOFF, 1, TZPC_MFC, 2, 0);
		if (r != 0) {
			printf("zuma mfc: TZPC after power on: %lld\n", (long long)r);
		}
	}
	return true;
}

/* ---- the SysMMU (v9; the registers are those of zuma_aoc.c's aoc_sysmmu_setup) ---- */

#define L1_BYTES        (4096u * 4)             /* the first 4 GB of device addresses: sections of 1 MB */
#define L2_BYTES        1024u
#define L2_TABLES       1024u                   /* a gigabyte of small pages */
static vm_offset_t l1, l2;

static void
clean(vm_offset_t from, vm_size_t size)
{
	for (vm_offset_t line = from & ~63ULL; line < from + size; line += 64) {
		__asm__ volatile ("dc civac, %0" : : "r" (line));
	}
	__asm__ volatile ("dsb sy" ::: "memory");
}

static bool
mmu_tables(void)
{
	if (l1 != 0) {
		return true;
	}
	/* (a v9's first level covers 36 bits of device address, 64 K entries; what the MFC can say is 32 bits, but the whole
	 * table must exist) */
	if (kmem_alloc_contig(kernel_map, &l1, 65536 * 4, 65536 * 4 - 1, 0, 0, KMA_KOBJECT | KMA_ZERO | KMA_PERMANENT,
	    VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS || kmem_alloc_contig(kernel_map, &l2, L2_BYTES * L2_TABLES, PAGE_SIZE - 1,
	    0, 0, KMA_KOBJECT | KMA_ZERO | KMA_PERMANENT, VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
		printf("zuma mfc: no memory for the SysMMU's tables\n");
		l1 = 0;
		return false;
	}
	/* the second levels are fixed: megabyte N of the first gigabyte is table N */
	for (uint32_t i = 0; i < L2_TABLES; i++) {
		((volatile uint32_t *)l1)[i] = (uint32_t)(kvtophys(l2 + i * L2_BYTES) >> 4) | 1;
	}
	clean(l1, 65536 * 4);
	clean(l2, L2_BYTES * L2_TABLES);
	return true;
}

static void
mmu_page(uint32_t iova, uint64_t pa)
{
	volatile uint32_t *e = (volatile uint32_t *)(l2 + (iova >> 20) * L2_BYTES) + ((iova >> 12) & 0xff);

	*e = pa ? (uint32_t)(pa >> 4) | 2 | (1u << 2) | (1u << 3) : 0;
}

static void
mmu_flush(uint32_t iova, uint32_t size)
{
	clean(l2 + (iova >> 12) * 4, (size >> 12) * 4 + 64);
	if (powered) {
		wr(mmu, 0x8010, 1);
	}
}

static bool
mmu_on(void)
{
	uint32_t version = rd(mmu, 0x34);

	if ((version >> 28) != 9) {
		printf("zuma mfc: SysMMU version 0x%x: left alone\n", version);
		return false;
	}
	wr(mmu, 0x8404, (uint32_t)(kvtophys(l1) >> 12));
	wr(mmu, 0x8408, 0x20f84);
	for (uint32_t p = 0; p < 2; p++) {              /* pmmu0/1,default_stream = 0x138 */
		wr(mmu, 0x2ffc, p);
		wr(mmu, 0x2000, 0x138);
	}
	wr(mmu, 0x8000, rd(mmu, 0x8000) | 1);
	wr(mmu, 0x8010, 1);
	return true;
}

#define CHUNKS          64
static struct chunk { uint32_t iova, size; vm_offset_t kva; } chunk[CHUNKS];

/* ---- the firmware ---- */

#define MFC_FW_PATH     "/private/var/hakios/fw/mfc_fw.bin"
#define IOVA_FW         0x10000000u             /* (the firmware's own place: 64 KB aligned) */
#define FW_BYTES        0x210000u
#define IOVA_CONTEXT    0x10400000u
#define CONTEXT_BYTES   0x8000u

enum { CMD_INIT = 1, CMD_OPEN = 2, CMD_HEADER = 3, CMD_BUFFERS = 4, CMD_FRAME = 5, CMD_CLOSE = 6 };
enum { REPLY_FRAME = 13, REPLY_FULL = 16, REPLY_ERROR = 32, REPLY_FIRMWARE = 12 };

static bool running;

static struct chunk *
mem_get(uint32_t iova, uint32_t size)
{
	size = (uint32_t)round_page(size);
	for (int i = 0; i < CHUNKS; i++) {
		if (chunk[i].size != 0 && chunk[i].iova == iova) {
			return chunk[i].size >= size ? &chunk[i] : NULL;
		}
	}
	for (int i = 0; i < CHUNKS; i++) {
		vm_offset_t kva = 0;

		if (chunk[i].size != 0) {
			continue;
		}
		if (kmem_alloc(kernel_map, &kva, size, KMA_KOBJECT | KMA_ZERO, VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
			return NULL;
		}
		clean(kva, size);
		for (uint32_t o = 0; o < size; o += 4096) {
			mmu_page(iova + o, kvtophys(kva + o));
		}
		mmu_flush(iova, size);
		chunk[i] = (struct chunk){ .iova = iova, .size = size, .kva = kva };
		return &chunk[i];
	}
	return NULL;
}

static void
mem_free(uint32_t iova)
{
	for (int i = 0; i < CHUNKS; i++) {
		if (chunk[i].size != 0 && chunk[i].iova == iova) {
			for (uint32_t o = 0; o < chunk[i].size; o += 4096) {
				mmu_page(iova + o, 0);
			}
			mmu_flush(iova, chunk[i].size);
			kmem_free(kernel_map, chunk[i].kva, chunk[i].size);
			chunk[i].size = 0;
		}
	}
}

/* the block's answer; a frame takes about 10 ms at 828x1792, everything else under one */
static uint32_t
reply(const char *what, uint32_t want)
{
	uint64_t now, deadline;

	clock_interval_to_deadline(1, NSEC_PER_SEC, &deadline);
	for (uint32_t tries = 0; rd(mfc, 0x3c) == 0; tries++) {
		clock_get_uptime(&now);
		if (now > deadline) {
			printf("zuma mfc: %s: no answer (status 0x%x)\n", what, rd(mfc, 0xf0a4));
			running = false;
			return 0;
		}
		if (tries < 10) {
			delay(20);
		} else {
			assert_wait_timeout((event_t)&running, THREAD_UNINT, 400, NSEC_PER_USEC);
			thread_block(THREAD_CONTINUE_NULL);
		}
	}
	uint32_t got = rd(mfc, 0x1104) & 0x1ffff, error = rd(mfc, 0xf074) & 0xffff;
	wr(mfc, 0x3c, 0);
	wr(mfc, 0x1104, 0);
	if (got != want) {
		printf("zuma mfc: %s: answer %u, error %u\n", what, got, error);
	}
	return got;
}

static uint32_t
command(const char *what, uint32_t number, uint32_t want)
{
	wr(mfc, 0x1104, 0);
	for (int i = 0; (rd(mfc, 0xf0a4) & 1) == 0; i++) {
		if (i == 5000) {
			printf("zuma mfc: %s: the firmware is busy (0x%x)\n", what, rd(mfc, 0xf0a4));
			running = false;
			return 0;
		}
		delay(20);
	}
	wr(mfc, 0x1100, number);
	wr(mfc, 0x44, 1);
	return reply(what, want);
}

static bool
firmware_load(struct chunk *into)
{
	vfs_context_t context = vfs_context_kernel();
	vnode_t vnode = NULLVP;
	struct vnode_attr attributes;
	int left = 0, error;

	if (rootvnode == NULLVP || vnode_lookup(MFC_FW_PATH, 0, &vnode, context) != 0) {
		printf("zuma mfc: no %s\n", MFC_FW_PATH);
		return false;
	}
	VATTR_INIT(&attributes);
	VATTR_WANTED(&attributes, va_data_size);
	error = vnode_getattr(vnode, &attributes, context);
	if (error == 0 && (attributes.va_data_size < 0x10000 || attributes.va_data_size > 0x100000)) {
		error = EFBIG;
	}
	if (error == 0) {
		error = vn_rdwr(UIO_READ, vnode, (caddr_t)into->kva, (int)attributes.va_data_size, 0, UIO_SYSSPACE, 0,
		    vfs_context_ucred(context), &left, vfs_context_proc(context));
	}
	vnode_put(vnode);
	if (error != 0 || left != 0) {
		printf("zuma mfc: %s: error %d, %d bytes left\n", MFC_FW_PATH, error, left);
		return false;
	}
	clean(into->kva, into->size);
	return true;
}

/* The domain stays on once it is up (the boot loader leaves it on as well): turned off, it loses its clocks' settings. */
static bool
firmware_start(void)
{
	struct chunk *firmware;

	if (running) {
		return true;
	}
	if (!mmu_tables() || !mfc_power(true) || !mmu_on() || (firmware = mem_get(IOVA_FW, FW_BYTES)) == NULL ||
	    mem_get(IOVA_CONTEXT, CONTEXT_BYTES) == NULL || !firmware_load(firmware)) {
		return false;
	}
	wr(mfc, 0x1104, 0);
	wr(mfc, 0x1100, 0);
	for (uint32_t i = 0; i < 1024; i++) {
		wr(mfc, 0xf000 + 4 * i, 0);
	}
	wr(mfc, 0x1070, 0x1fff);
	wr(mfc, 0x1070, 0);
	wr(mfc, 0x68, IOVA_FW);
	wr(mfc, 0x7120, 0);
	wr(mfc, 0x0, 1);
	if (reply("start", REPLY_FIRMWARE) != REPLY_FIRMWARE) {
		return false;
	}
	running = true;
	wr(mfc, 0xf014, IOVA_CONTEXT);
	wr(mfc, 0xf018, CONTEXT_BYTES);
	if (command("init", CMD_INIT, CMD_INIT) != CMD_INIT) {
		running = false;
		return false;
	}
	printf("zuma mfc: firmware %08x, MFC %08x\n", rd(mfc, 0xf000), rd(mfc, 0xf028));
	return true;
}

/* ---- sessions: H.264 High, NV12 in, I and P pictures in the order they come ---- */

struct mfc_session {
	uint32_t width, height, bitrate, gop, full_range;
	uint32_t primaries, transfer, matrix;   /* ITU-T H.273's numbers */
	uint32_t session;                       /* out */
	uint32_t header_size;                   /* out: SPS and PPS with start codes */
	uint8_t header[256];
};
struct mfc_frame {
	uint32_t session, force_key, delta;     /* delta: since the last frame, in 1/10000 s */
	uint32_t stride[2];
	uint32_t size;                          /* out */
	uint64_t plane[2], out;
	uint32_t out_size, type;                /* type, out: 1 I, 2 P */
};
#define MFC_OPEN        _IOWR('M', 10, struct mfc_session)
#define MFC_FRAME       _IOWR('M', 11, struct mfc_frame)
#define MFC_CLOSE       _IOW('M', 12, uint32_t)

#define SESSIONS        2
#define AT(i, offset)   (0x20000000u + (uint32_t)(i) * 0x10000000u + (offset))
#define AT_INSTANCE     0x0u
#define AT_SOURCE       0x100000u
#define AT_STREAM       0x3000000u
#define AT_CODEC        0x4000000u
#define INSTANCE_BYTES  0x1c000u
#define STREAM_BYTES    0x200000u
#define CODEC_MOST      0x0a000000u

static struct { bool used; uint32_t width, height, stride, lines, instance, frames; pid_t owner; } session[SESSIONS];

static void
session_close(int i)
{
	if (!session[i].used) {
		return;
	}
	if (running && session[i].instance != ~0u) {
		wr(mfc, 0xf008, session[i].instance);
		if (command("close", CMD_CLOSE, CMD_CLOSE) != CMD_CLOSE) {
			running = false;        /* (the next session starts the firmware afresh) */
		}
	}
	if (!running) {
		wr(mfc, 0x1070, 0x1fff);        /* nothing may write to the memory any more */
		for (int other = 0; other < SESSIONS; other++) {
			session[other].instance = ~0u;
		}
	}
	mem_free(AT(i, AT_INSTANCE));
	mem_free(AT(i, AT_SOURCE));
	mem_free(AT(i, AT_STREAM));
	mem_free(AT(i, AT_CODEC));
	printf("zuma mfc: session %d closed after %u frames\n", i, session[i].frames);
	session[i].used = false;
}

static int
session_open(struct mfc_session *s)
{
	static const uint16_t address[] = {
		0xf7b4, 0xf7b8, 0xf7b0, 0xfa2c, 0xf790, 0xfa34, 0xfa38, 0xfa3c, 0xf7c0, 0xf7c8, 0xf7cc, 0xfa60, 0xfdd4, 0xfddc,
		0xfb58, 0xfba8, 0xfd90, 0xfd94, 0xfd40, 0xfd48, 0xfd4c, 0xfd50, 0xfd80,
		0xfa1c, 0xfa00, 0xfa04, 0xfa30, 0xfa40, 0xfa44, 0xf780, 0xfa10, 0xfa14, 0xfa18, 0xfa08, 0xf7ac, 0xf78c, 0xfa5c,
		0xfb4c, 0xfb50, 0xfb64,
	};
	static const uint32_t value[] = {
		0x100, 0x100, 0, 0x3fd00, 0, 0, 10000, 1000, 0, 0, 0, 0, 0x8050f215, 0,
		0, 0, 0x2d, 0xa00, 0x1d, 0xf4240, 0x33003300, 2, 1,
	};
	uint32_t w = s->width, h = s->height;
	int i;

	if (w < 128 || h < 128 || w > 4096 || h > 4096 || (w & 1) || (h & 1) || w * h > 4096 * 2304 || s->bitrate < 100000 ||
	    s->bitrate > 100000000 || s->gop == 0 || s->gop > 0xffff) {
		return EINVAL;
	}
	for (i = 0; i < SESSIONS && session[i].used; i++) {
	}
	if (i == SESSIONS) {
		return EBUSY;
	}
	if (!firmware_start()) {
		return ENXIO;
	}
	session[i].used = true;
	session[i].width = w;
	session[i].height = h;
	session[i].stride = (w + 63) & ~63u;
	session[i].lines = (h + 15) & ~15u;
	session[i].frames = 0;
	session[i].instance = ~0u;
	session[i].owner = proc_selfpid();

	struct chunk *stream = mem_get(AT(i, AT_STREAM), STREAM_BYTES);
	if (stream == NULL || mem_get(AT(i, AT_INSTANCE), INSTANCE_BYTES) == NULL ||
	    mem_get(AT(i, AT_SOURCE), session[i].stride * session[i].lines * 3 / 2) == NULL) {
		goto no_memory;
	}
	wr(mfc, 0xf038, rd(mfc, 0xf038) & ~0x1eu);
	wr(mfc, 0xf00c, 20 /* H.264 encoder */ | 1 << 16);
	wr(mfc, 0xf014, AT(i, AT_INSTANCE));
	wr(mfc, 0xf018, INSTANCE_BYTES);
	if (command("open", CMD_OPEN, CMD_OPEN) != CMD_OPEN) {
		goto failed;
	}
	session[i].instance = rd(mfc, 0xf070) & 0xffff;

	for (uint32_t n = 0; n < sizeof(address) / sizeof(address[0]); n++) {
		wr(mfc, address[n], n < sizeof(value) / sizeof(value[0]) ? value[n] : 0);
	}
	wr(mfc, 0xf778, w);
	wr(mfc, 0xf77c, h);
	wr(mfc, 0xf020, 0x10);                                                  /* NV12 */
	wr(mfc, 0xf784, 0);
	wr(mfc, 0xf798, 0x4000 | 1 << 8 | 1 << 9 | 1 << 20 | 28);               /* rate control by picture and macroblock */
	wr(mfc, 0xfa20, 10000u << 16 | 10000 / 60);
	wr(mfc, 0xfa24, s->bitrate);
	wr(mfc, 0xf7a4, 2);                                                     /* variable */
	wr(mfc, 0xf7c4, 1u << 31 | (s->full_range ? 1u << 25 : 0) | 1u << 24 |
	    (s->primaries & 0xff) << 16 | (s->transfer & 0xff) << 8 | (s->matrix & 0xff));
	wr(mfc, 0xfa0c, 1u << 19 | s->gop);
	wr(mfc, 0xf788, (w * h > 2100000 ? 51u : 42u) << 8 | 2);                /* level 4.2 or 5.1, High */
	wr(mfc, 0xfb54, 1u | 1 << 12 | 1 << 13);                                /* CABAC, 8x8 transform */
	wr(mfc, 0xf79c, 46 << 8 | 10);
	wr(mfc, 0xf7a0, 0x2e0a2e0a);
	wr(mfc, 0xf794, 28u << 24 | 28 << 16 | 28 << 8 | 28);
	wr(mfc, 0xf9ec, session[i].stride);
	wr(mfc, 0xf9f0, session[i].stride);
	wr(mfc, 0xf9f8, AT(i, AT_STREAM));
	wr(mfc, 0xf9fc, STREAM_BYTES);
	wr(mfc, 0xfa58, 0);
	wr(mfc, 0xf008, session[i].instance);
	wr(mfc, 0xf03c, 200000000);
	if (command("header", CMD_HEADER, CMD_HEADER) != CMD_HEADER) {
		goto failed;
	}
	uint32_t bytes = rd(mfc, 0xfa80), pictures = rd(mfc, 0xf890);
	uint32_t scratch = (rd(mfc, 0xf894) + 255) & ~255u, luma_least = rd(mfc, 0xf898), chroma_least = rd(mfc, 0xf89c);
	if (bytes == 0 || bytes > sizeof(s->header) || pictures == 0 || pictures > 16 || scratch > 0x1000000) {
		printf("zuma mfc: header %u bytes, %u pictures, scratch %u\n", bytes, pictures, scratch);
		goto failed;
	}
	clean(stream->kva, sizeof(s->header));
	memcpy(s->header, (void *)stream->kva, bytes);
	s->header_size = bytes;

	uint32_t mw = (w + 15) / 16, mh = (h + 15) / 16, area = ((w + 63) & ~63u) * ((h + 31) & ~31u);
	uint32_t luma = (area + 127) & ~63u, chroma = (area / 2 + 127) & ~63u;
	uint32_t motion = ((mw + 3) * (mh + 3) * 8 + (mw * mh + 63) / 64 * 32 + (mh * 64 + 2304) * (mw + 7) / 8 + 255) & ~255u;
	if (luma_least > 0x4000000 || chroma_least > 0x4000000) {
		goto failed;
	}
	luma = MAX(luma, (luma_least + 63) & ~63u);
	chroma = MAX(chroma, (chroma_least + 63) & ~63u);
	uint64_t total = scratch + (uint64_t)pictures * ((uint64_t)luma + chroma + motion) + 0x1000;
	if (total > CODEC_MOST || mem_get(AT(i, AT_CODEC), (uint32_t)total) == NULL) {
		goto no_memory;
	}
	uint32_t at = AT(i, AT_CODEC);
	wr(mfc, 0xf98c, at);
	wr(mfc, 0xf990, scratch);
	at += scratch;
	for (uint32_t n = 0; n < pictures; n++, at += luma) {
		wr(mfc, 0xf8c0 + 4 * n, at);
	}
	for (uint32_t n = 0; n < pictures; n++, at += chroma) {
		wr(mfc, 0xf904 + 4 * n, at);
	}
	for (uint32_t n = 0; n < pictures; n++, at += motion) {
		wr(mfc, 0xf948 + 4 * n, at);
	}
	wr(mfc, 0xf994, at);
	wr(mfc, 0xf998, at);
	wr(mfc, 0xf008, session[i].instance);
	if (command("buffers", CMD_BUFFERS, CMD_BUFFERS) != CMD_BUFFERS) {
		goto failed;
	}
	s->session = (uint32_t)i;
	printf("zuma mfc: session %d: H.264 %ux%u, %u kb/s, %u pictures, %llu KB\n", i, w, h, s->bitrate / 1000, pictures,
	    total >> 10);
	return 0;

failed:
	session_close(i);
	return EIO;
no_memory:
	session_close(i);
	return ENOMEM;
}

static int
session_frame(struct mfc_frame *f)
{
	uint32_t i = f->session;

	if (i >= SESSIONS || !session[i].used || session[i].owner != proc_selfpid()) {
		return EINVAL;
	}
	if (!running || session[i].instance == ~0u) {
		return ENXIO;
	}
	struct chunk *source = mem_get(AT(i, AT_SOURCE), 1), *stream = mem_get(AT(i, AT_STREAM), 1);
	uint32_t stride = session[i].stride, w = session[i].width, h = session[i].height;
	vm_offset_t to = source->kva;
	int error = 0;

	for (int plane = 0; plane < 2; plane++) {
		uint32_t rows = plane ? h / 2 : h;

		if (f->stride[plane] < w || f->stride[plane] > 0x10000) {
			return EINVAL;
		}
		if (f->stride[plane] == stride) {
			error = copyin((user_addr_t)f->plane[plane], (void *)to, (vm_size_t)stride * (rows - 1) + w);
		} else {
			for (uint32_t y = 0; y < rows && error == 0; y++) {
				error = copyin((user_addr_t)f->plane[plane] + (uint64_t)y * f->stride[plane],
				    (void *)(to + (vm_size_t)y * stride), w);
			}
		}
		if (error != 0) {
			return error;
		}
		to += (vm_size_t)stride * session[i].lines;
	}
	clean(source->kva, source->size);

	wr(mfc, 0xf9e0, AT(i, AT_SOURCE));
	wr(mfc, 0xf9e4, AT(i, AT_SOURCE) + stride * session[i].lines);
	wr(mfc, 0xf9e8, 0);
	wr(mfc, 0xf9f8, AT(i, AT_STREAM));
	wr(mfc, 0xf9fc, STREAM_BYTES);
	wr(mfc, 0xfa58, 0);
	wr(mfc, 0xfa1c, f->force_key || session[i].frames == 0 ? 1 : 0);
	wr(mfc, 0xfa68, MIN(MAX(f->delta, 40), 10000));
	wr(mfc, 0xfa30, session[i].frames);
	wr(mfc, 0xf03c, 200000000);
	wr(mfc, 0xf008, session[i].instance);
	if (command("frame", CMD_FRAME, REPLY_FRAME) != REPLY_FRAME) {
		return EIO;
	}
	session[i].frames++;
	f->size = rd(mfc, 0xfa80);
	f->type = rd(mfc, 0xfa84);
	if (f->size > STREAM_BYTES || f->size > f->out_size) {
		return EMSGSIZE;
	}
	clean(stream->kva, f->size);
	return f->size ? copyout((void *)stream->kva, (user_addr_t)f->out, f->size) : 0;
}

/* ---- the developer's calls (mfc=9) ---- */

struct mfc_dev_reg { uint32_t region, off, value, write; };
struct mfc_dev_mem { uint32_t iova, size; uint64_t user; uint32_t op; uint32_t pad; };   /* op 0 allocate, 1 to the block, 2 from it */
#define MFC_DEV_POWER   _IOWR('M', 1, uint32_t)
#define MFC_DEV_REG     _IOWR('M', 2, struct mfc_dev_reg)
#define MFC_DEV_MEM     _IOWR('M', 3, struct mfc_dev_mem)

static int
dev_mem(struct mfc_dev_mem *m)
{
	if (m->op == 0) {
		if (!mmu_tables() || (m->iova & PAGE_MASK) || m->size == 0 || (uint64_t)m->iova + m->size > 0x20000000ULL) {
			return EINVAL;
		}
		return mem_get(m->iova, m->size) != NULL ? 0 : ENOMEM;
	}
	for (int i = 0; i < CHUNKS; i++) {
		if (chunk[i].size != 0 && m->iova >= chunk[i].iova && m->size <= chunk[i].size &&
		    m->iova - chunk[i].iova <= chunk[i].size - m->size) {
			vm_offset_t kva = chunk[i].kva + (m->iova - chunk[i].iova);
			int e;

			if (m->op == 1) {
				e = copyin((user_addr_t)m->user, (void *)kva, m->size);
				clean(kva, m->size);
			} else {
				clean(kva, m->size);
				e = copyout((void *)kva, (user_addr_t)m->user, m->size);
			}
			return e;
		}
	}
	return EINVAL;
}

static int
mfc_ioctl(__unused dev_t dev, u_long cmd, caddr_t data, __unused int flag, __unused struct proc *p)
{
	int error = ENOTTY;

	if (cmd != MFC_OPEN && cmd != MFC_FRAME && cmd != MFC_CLOSE &&
	    (mode != 9 || !kauth_cred_issuser(kauth_cred_get()))) {
		return EPERM;
	}
	lck_mtx_lock(&mfc_lock);
	switch (cmd) {
	case MFC_OPEN:
		error = session_open((struct mfc_session *)data);
		break;
	case MFC_FRAME:
		error = session_frame((struct mfc_frame *)data);
		break;
	case MFC_CLOSE: {
		uint32_t i = *(uint32_t *)data;
		error = i < SESSIONS && session[i].used && session[i].owner == proc_selfpid() ? 0 : EINVAL;
		if (error == 0) {
			session_close((int)i);
		}
		break;
	}
	case MFC_DEV_POWER: {
		uint32_t on = *(uint32_t *)data;
		error = (on && !mmu_tables()) || !mfc_power(on != 0) ? EIO : 0;
		if (error == 0 && on == 2 && !mmu_on()) {
			error = ENXIO;
		}
		break;
	}
	case MFC_DEV_REG: {
		struct mfc_dev_reg *r = (struct mfc_dev_reg *)data;
		volatile uint8_t *base = r->region == 0 ? mfc : r->region == 1 ? mmu : r->region == 2 ? cmu : NULL;

		if (base == NULL || (r->off & 3) || r->off >= (r->region == 2 ? 0x8000u : 0x10000u)) {
			error = EINVAL;
		} else if (!powered) {
			error = ENXIO;
		} else {
			if (r->write) {
				wr(base, r->off, r->value);
			}
			r->value = rd(base, r->off);
			error = 0;
		}
		break;
	}
	case MFC_DEV_MEM:
		error = dev_mem((struct mfc_dev_mem *)data);
		break;
	}
	lck_mtx_unlock(&mfc_lock);
	return error;
}

static int
mfc_open(__unused dev_t dev, __unused int flags, __unused int type, __unused struct proc *p)
{
	return 0;
}

/* the last user is gone (also one that died) */
static int
mfc_close(__unused dev_t dev, __unused int flags, __unused int type, __unused struct proc *p)
{
	lck_mtx_lock(&mfc_lock);
	for (int i = 0; i < SESSIONS; i++) {
		session_close(i);
	}
	lck_mtx_unlock(&mfc_lock);
	return 0;
}

static const struct cdevsw mfc_cdevsw = {
	.d_open = mfc_open, .d_close = mfc_close, .d_read = eno_rdwrt, .d_write = eno_rdwrt, .d_ioctl = mfc_ioctl,
	.d_stop = eno_stop, .d_reset = eno_reset, .d_select = eno_select, .d_mmap = eno_mmap, .d_strategy = eno_strat, .d_type = 0
};

static void
mfc_start(__unused thread_call_param_t p0, __unused thread_call_param_t p1)
{
	int major = cdevsw_add(-1, &mfc_cdevsw);

	if (major < 0 || devfs_make_node(makedev(major, 0), DEVFS_CHAR, UID_ROOT, GID_WHEEL, 0666, "hakios-mfc") == NULL) {
		printf("zuma mfc: no /dev/hakios-mfc\n");
		return;
	}
	printf("zuma mfc: /dev/hakios-mfc (mfc=%u); the power domain's status 0x%x\n", mode,
	    rd(pmu, PMU_MFC_STATUS & 0xfff));
}

__startup_func
static void
mfc_init(void)
{
	static thread_call_t start;
	uint64_t deadline;

	if (!PE_parse_boot_argn("mfc", &mode, sizeof(mode)) || mode == 0) {
		return;
	}
	mfc = (volatile uint8_t *)ml_io_map(MFC_PHYS, 0x10000);
	mmu = (volatile uint8_t *)ml_io_map(MFC_SYSMMU_PHYS, 0x10000);
	cmu = (volatile uint8_t *)ml_io_map(MFC_CMU_PHYS, 0x8000);
	pmu = (volatile uint8_t *)ml_io_map(PMU_MFC_STATUS & ~0xfffULL, 0x1000);
	if (!mfc || !mmu || !cmu || !pmu) {
		printf("zuma mfc: could not map its registers\n");
		return;
	}
	start = thread_call_allocate(mfc_start, NULL);
	clock_interval_to_deadline(2, NSEC_PER_SEC, &deadline);
	thread_call_enter_delayed(start, deadline);
}
STARTUP(EARLY_BOOT, STARTUP_RANK_LAST, mfc_init);
