/*
 * The kernel's log across a restart, on the Tensor G4 phones (caiman). Included by zuma_usb_net.c.
 *
 * The phone has no serial port, and a freeze left nothing to read: the message buffer is gone with the memory's contents
 * as far as the next kernel knows. The vendor device tree reserves 4 MiB at 0xfd3ff000 for exactly this (ramoops_mem);
 * nothing else of ours is there. A thread copies what the message buffer gained every 100 ms into a ring in it, and the
 * next boot puts that aside before it starts its own: kern.hakios.lastlog.
 *
 * A panic: loader_return() (arch/arm64/kernel/loader_return.c) goes back to the UEFI loader that other boards have and
 * this one has not, which left the last picture standing and the phone dead. With the hook here the panic's text goes
 * into the ring and the phone restarts; two panics in a row within 90 s of a boot end in the bootloader instead.
 *
 * A freeze: the chip's watchdog (watchdog_cl0, as Google's s3c2410_wdt.c sets it up), fed by the same thread, restarts the
 * phone after ZL_WDT_SECONDS without it (boot-arg zwdt=0: not armed). And crumbs: hakios_crumb() notes a step about to be
 * taken (a clock asked for, the GPU kicked) in a second ring, in memory before the step is taken; the last of them are
 * written out with the next boot's lastlog.
 */
#include <sys/msgbuf.h>
#include <stdatomic.h>
#include <kern/cpu_number.h>

extern vm_offset_t ml_io_map_wcomb(vm_offset_t phys_addr, vm_size_t size);
extern boolean_t ml_set_interrupts_enabled(boolean_t enable);
extern void (*hakios_panic_restart_hook)(void);
extern char *debug_buf_base, *debug_buf_ptr;

#define ZL_PA           0xfd500000UL    /* (inside ramoops_mem, on a 1 MiB line) */
#define ZL_SIZE         0x100000
#define ZL_RING         (512 * 1024)
#define ZL_RING_AT      0x1000
#define ZL_MAGIC        0x676f4c7a73693148ULL

enum { ZL_RUNNING = 1, ZL_CLEAN = 2, ZL_PANIC = 3 };

struct zl_head {
	uint64_t magic;
	uint64_t written;               /* bytes ever put into the ring */
	uint64_t beat_ms;               /* the uptime at the thread's last look */
	uint32_t state;
	uint32_t early;                 /* panics in a row within 90 s of a boot */
};

struct zl_crumb {
	uint64_t at;                    /* mach_absolute_time */
	uint32_t cpu, what, a, b;
};

#define ZL_CRUMBS_AT    0x90000
#define ZL_CRUMBS       1024            /* (a power of two) */
#define ZL_CRUMBS_TOLD  200

#define ZL_WDT_PA       0x10060000UL
#define ZL_WTCON        0x00
#define ZL_WTDAT        0x04
#define ZL_WTCNT        0x08
#define ZL_PMU          0x15460000UL
#define ZL_NONCPU_OUT   (ZL_PMU + 0x1220)       /* bit 4: the counter counts */
#define ZL_NONCPU_INT   (ZL_PMU + 0x1244)       /* bit 2: its reset goes out */
#define ZL_WDT_SECONDS  20

void hakios_crumb(uint32_t what, uint32_t a, uint32_t b);
static volatile struct zl_crumb *zl_crumbs;
static _Atomic uint32_t zl_crumb_next;
static vm_offset_t zl_wdt;
static uint32_t zl_wdt_count;
static volatile bool zl_wdt_starve;     /* (a test: not fed any more) */
static volatile struct zl_head *zl;
static volatile uint8_t *zl_ring;
static int zl_bufx;                     /* how far into the message buffer we have copied */
static uint32_t zl_early_before;
static char *zl_last;                   /* the boot before this one's, oldest first */
static uint32_t zl_last_len;
static char zl_verdict[160];

static uint64_t
zl_uptime_ms(void)
{
	uint64_t ns;

	absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
	return ns / NSEC_PER_MSEC;
}

static void
zl_put(char c)
{
	uint64_t at = zl->written;

	zl_ring[at % ZL_RING] = (uint8_t)c;
	zl->written = at + 1;
}

/* What the message buffer gained since the last look. (Read without its lock: a panic may hold it, and a torn line is no harm.) */
static void
zl_catch_up(void)
{
	const struct msgbuf *mb = msgbufp;
	int end;

	if (mb == NULL || mb->msg_bufc == NULL || mb->msg_size <= 0) {
		return;
	}
	end = mb->msg_bufx;
	if (end < 0 || end > mb->msg_size || zl_bufx > mb->msg_size) {
		return;
	}
	while (zl_bufx != end) {
		if (zl_bufx >= mb->msg_size) {
			zl_bufx = 0;
			continue;
		}
		if (mb->msg_bufc[zl_bufx] != 0) {
			zl_put(mb->msg_bufc[zl_bufx]);
		}
		zl_bufx++;
	}
	zl->beat_ms = zl_uptime_ms();
	__asm__ volatile ("dsb sy");
}

static void
zl_say(const char *s)
{
	while (*s != 0) {
		zl_put(*s++);
	}
}

/* what: four letters, e.g. 'dvfs'. Any context: no lock, no print. */
void
hakios_crumb(uint32_t what, uint32_t a, uint32_t b)
{
	volatile struct zl_crumb *c;

	if (zl_crumbs == NULL) {
		return;
	}
	c = &zl_crumbs[atomic_fetch_add_explicit(&zl_crumb_next, 1, memory_order_relaxed) & (ZL_CRUMBS - 1)];
	c->at = mach_absolute_time();
	c->cpu = (uint32_t)cpu_number();
	c->what = what;
	c->a = a;
	c->b = b;
	__asm__ volatile ("dsb sy");
}

/* The crumbs of the boot before, oldest first, at the end of its log. */
static uint32_t
zl_tell_crumbs(char *out, uint32_t room)
{
	uint32_t newest = 0, n = 0;

	for (uint32_t i = 1; i < ZL_CRUMBS; i++) {
		if (zl_crumbs[i].at > zl_crumbs[newest].at) {
			newest = i;
		}
	}
	n += (uint32_t)scnprintf(out + n, room - n, "\n--- last steps ---\n");
	for (uint32_t k = ZL_CRUMBS_TOLD; k-- > 0;) {
		volatile struct zl_crumb *c = &zl_crumbs[(newest - k) & (ZL_CRUMBS - 1)];
		uint64_t ns;

		if (c->at == 0) {
			continue;
		}
		absolutetime_to_nanoseconds(c->at, &ns);
		n += (uint32_t)scnprintf(out + n, room - n, "%llu.%06llu cpu%u %c%c%c%c %u %u\n", ns / NSEC_PER_SEC, ns % NSEC_PER_SEC / 1000,
		    c->cpu, (c->what >> 24) & 0x7f, (c->what >> 16) & 0x7f, (c->what >> 8) & 0x7f, c->what & 0x7f, c->a, c->b);
	}
	return n;
}

static void
zl_wdt_feed(void)
{
	if (zl_wdt != 0 && !zl_wdt_starve) {
		*(volatile uint32_t *)(zl_wdt + ZL_WTCNT) = zl_wdt_count;
	}
}

static void
zl_wdt_arm(void)
{
	uint32_t wanted = 1, before, after, con;
	vm_offset_t va;

	PE_parse_boot_argn("zwdt", &wanted, sizeof(wanted));
	if (wanted == 0 || (va = ml_io_map(ZL_WDT_PA, 0x1000)) == 0) {
		return;
	}
	/* the slowest count: the clock / 256 / 128, with no reset yet, to see how fast that is */
	con = (0xffu << 8) | (3u << 3) | (1u << 16);
	*(volatile uint32_t *)(va + ZL_WTCON) = con;
	*(volatile uint32_t *)(va + ZL_WTDAT) = 0xffff;
	*(volatile uint32_t *)(va + ZL_WTCNT) = 0xffff;
	zu_smc(ZU_SMC_PMU_SEC_REG, ZL_NONCPU_OUT, 1, zu_smc(ZU_SMC_PMU_SEC_REG, ZL_NONCPU_OUT, 0, 0) | 0x10);
	*(volatile uint32_t *)(va + ZL_WTCON) = con | (1u << 5);
	before = *(volatile uint32_t *)(va + ZL_WTCNT);
	delay(200000);
	after = *(volatile uint32_t *)(va + ZL_WTCNT);
	if (after >= before || (before - after) * 5 * ZL_WDT_SECONDS > 0xffff) {
		printf("lastlog: the watchdog counts %#x to %#x in 200 ms: not armed\n", before, after);
		*(volatile uint32_t *)(va + ZL_WTCON) = con;
		return;
	}
	zl_wdt_count = (before - after) * 5 * ZL_WDT_SECONDS;
	*(volatile uint32_t *)(va + ZL_WTDAT) = zl_wdt_count;
	*(volatile uint32_t *)(va + ZL_WTCNT) = zl_wdt_count;
	zu_smc(ZU_SMC_PMU_SEC_REG, ZL_NONCPU_INT, 1, zu_smc(ZU_SMC_PMU_SEC_REG, ZL_NONCPU_INT, 0, 0) | 4);
	*(volatile uint32_t *)(va + ZL_WTCON) = con | (1u << 5) | 1u;
	zl_wdt = va;
	printf("lastlog: the watchdog counts %u a second: armed, %u s (WTCON %#x, PMU out %#llx int %#llx)\n", (before - after) * 5,
	    ZL_WDT_SECONDS, *(volatile uint32_t *)(va + ZL_WTCON), zu_smc(ZU_SMC_PMU_SEC_REG, ZL_NONCPU_OUT, 0, 0),
	    zu_smc(ZU_SMC_PMU_SEC_REG, ZL_NONCPU_INT, 0, 0));
}

/* A restart or power off that was asked for (zu_power). */
static void
zl_clean(void)
{
	if (zl != NULL && zl->state != ZL_PANIC) {
		zl_catch_up();
		zl->state = ZL_CLEAN;
		__asm__ volatile ("dsb sy");
	}
}

/* No locks, no printf: the rest of the kernel is not to be relied on here. */
static void
zl_panic_restart(void)
{
	static volatile int entered;
	bool early = zl_uptime_ms() < 90000, loader = false;

	(void)ml_set_interrupts_enabled(FALSE);
	if (zl != NULL && !entered) {
		entered = 1;
		zl->state = ZL_PANIC;
		zl_catch_up();
		zl_say("\n--- panic ---\n");
		if (debug_buf_base != NULL && debug_buf_ptr > debug_buf_base && (size_t)(debug_buf_ptr - debug_buf_base) < 256 * 1024) {
			for (const char *c = debug_buf_base; c < debug_buf_ptr; c++) {
				if (*c != 0) {
					zl_put(*c);
				}
			}
		}
		zl->early = early ? zl_early_before + 1 : 0;
		loader = zl->early >= 2;
		__asm__ volatile ("dsb sy");
	}
	zu_smc(ZU_SMC_PMU_SEC_REG, ZU_PMU_REBOOT_CMD, 1, loader ? ZU_REBOOT_BOOTLOADER : 0);
	zu_smc(ZU_PSCI_SYSTEM_RESET2, 0, 0, 0);
	zu_smc(ZU_PSCI_SYSTEM_RESET, 0, 0, 0);
}

static void
zl_thread(__unused void *parameter, __unused wait_result_t result)
{
	static int event;

	zl_wdt_arm();
	for (;;) {
		zl_wdt_feed();
		zl_catch_up();
		assert_wait_timeout((event_t)&event, THREAD_UNINT, 100, NSEC_PER_MSEC);
		(void)thread_block(THREAD_CONTINUE_NULL);
	}
}

static void
zl_init(void)
{
	vm_offset_t va = ml_io_map_wcomb(ZL_PA, ZL_SIZE);
	thread_t thread;

	if (va == 0) {
		return;
	}
	zl = (volatile struct zl_head *)va;
	zl_ring = (volatile uint8_t *)va + ZL_RING_AT;
	zl_crumbs = (volatile struct zl_crumb *)(va + ZL_CRUMBS_AT);
	if (zl->magic == ZL_MAGIC) {
		uint64_t end = zl->written, from = end > ZL_RING ? end - ZL_RING : 0;

		zl_early_before = zl->state == ZL_PANIC && zl->early < 16 ? zl->early : 0;
		zl_last = (char *)kalloc_data((vm_size_t)(end - from) + ZL_CRUMBS_TOLD * 64 + 64, Z_WAITOK);
		if (zl_last != NULL) {
			for (uint64_t at = from; at < end; at++) {
				zl_last[zl_last_len++] = (char)zl_ring[at % ZL_RING];
			}
			zl_last_len += zl_tell_crumbs(zl_last + zl_last_len, ZL_CRUMBS_TOLD * 64 + 63);
			zl_last[zl_last_len++] = 0;
		}
		snprintf(zl_verdict, sizeof(zl_verdict), "the boot before this one ended %s, %llu.%03llu s up; %u bytes of its log kept",
		    zl->state == ZL_PANIC ? "in a PANIC" : zl->state == ZL_CLEAN ? "as asked" : "WITHOUT A WORD (a freeze, or the power key held)",
		    zl->beat_ms / 1000, zl->beat_ms % 1000, zl_last_len);
	} else {
		snprintf(zl_verdict, sizeof(zl_verdict), "nothing kept from the boot before this one (magic %#llx)", zl->magic);
	}
	printf("lastlog: %s\n", zl_verdict);
	zl->magic = 0;
	zl->written = 0;
	zl->beat_ms = 0;
	zl->state = ZL_RUNNING;
	zl->early = 0;
	for (unsigned i = 0; i < ZL_CRUMBS; i++) {
		zl_crumbs[i].at = 0;
	}
	__asm__ volatile ("dsb sy");
	zl->magic = ZL_MAGIC;
	hakios_panic_restart_hook = zl_panic_restart;
	if (kernel_thread_start(zl_thread, NULL, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	}
}

static int
zl_last_sysctl SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	if (zl_last == NULL) {
		return SYSCTL_OUT(req, "", 1);
	}
	return SYSCTL_OUT(req, zl_last, zl_last_len);
}

SYSCTL_PROC(_kern_hakios, OID_AUTO, lastlog, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED, NULL, 0, zl_last_sysctl, "A",
    "the end of the log of the boot before this one");
SYSCTL_STRING(_kern_hakios, OID_AUTO, lastlog_verdict, CTLFLAG_RD | CTLFLAG_LOCKED, zl_verdict, 0, "how that boot ended");

/* kern.hakios.panic_test=1 (root): a panic, to see the log of it come back. */
static int
zl_panic_sysctl SYSCTL_HANDLER_ARGS
{
#pragma unused(arg1, arg2)
	int value = 0, error = sysctl_handle_int(oidp, &value, 0, req);

	if (error || req->newptr == USER_ADDR_NULL) {
		return error;
	}
	if (proc_suser(current_proc()) != 0) {
		return EPERM;
	}
	if (value == 1) {
		panic("panic_test: asked for through kern.hakios.panic_test");
	}
	if (value == 2) {
		zl_wdt_starve = true;
		return 0;
	}
	return EINVAL;
}

SYSCTL_PROC(_kern_hakios, OID_AUTO, panic_test, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, NULL, 0, zl_panic_sysctl, "I",
    "root: 1 panics the kernel; 2 stops feeding the watchdog");
