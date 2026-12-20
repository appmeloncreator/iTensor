/*
 * CoreMotion's fused motion (CMDeviceMotion: attitude, gravity, heading) in an application, on a phone without Apple's
 * motion coprocessor. Part of libhakios-statusbar.dylib (the system's applications), and alone libhakios-motion.dylib
 * (the installed ones, @installed in etc/inject.conf), which links CoreMotion: a game's comes with its engine, opened
 * after the constructors ran, and would be missed.
 *
 * CoreMotion picks its sensor fusion by what the iPhone model has (CLPlatformInfo::queryMotionCaps(), a table in its
 * code; an iPhone12,1's word is 0x49600a1bf4618b76). Three of the bits say that the coprocessor does it:
 *     4   the 6 axis fusion   (CLSensorFusionService6AxisSPU)
 *     5   the 9 axis one      (CLSensorFusionService9AxisSPU; with bit 4 clear, the 6 axis one too waits for it)
 *     6   with bit 5: the coprocessor's compass, CLCompass7, which asserts bit 5
 * Those wait for a HID service {0xff0c, 5} that is not here ("Service for device with usage pair {65292, 5} is not
 * ready"), so an application was never given any: the Compass application's dial stood still while locationd's heading
 * turned (12-18). Without the three CoreMotion does the fusion in the process, as it does on older iPhones, from the
 * accelerometer, gyroscope and compass services that are here (inject.c): CLSensorFusionService6Axis/9Axis, CLCompass6.
 *
 * The word is a variable that CoreMotion fills once; it is changed when the first CMMotionManager is made, before any
 * service is. Nothing is done unless the function that gives it has the expected instructions and the word the expected
 * value: another build, or another model, is left alone.
 */
#include <fcntl.h>
#include <objc/runtime.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define COMPASS_FRAME           0xa0
#include "../../components/location/compass_calibrated.h"

extern const void *_dyld_get_shared_cache_range(size_t *length);

#define CACHE_BASE              0x180000000UL
#define CM_MOTION_CAPS_FN       0x1a87535bcUL   /* CLPlatformInfo::motionCaps(), unslid */
#define CM_MOTION_CAPS          0x1ee1597c0UL   /* what it gives */
#define CM_COMPASS_OUT          0x1a88e7860UL   /* what its compass calibrator found, for compass_calibrated.h */
#define CM_COMPASS_STEEP        0x1a8865064UL   /* adrp x8; ldr s4, [x8, #0xfd0]: how far from straight down the field must be */
#define CM_COMPASS_ONCE         0x1a88be8b8UL   /* b.ne: past the correction by the compass, unless one is asked for */
#define CAPS_IPHONE12_1         0x49600a1bf4618b76ULL
#define CAPS_COPROCESSOR        0x70ULL

static id (*original_init)(id, SEL);

/* N instructions at ADDRESS changed to WORDS, if they are the EXPECTED ones. */
static void
code_change(uintptr_t address, const uint32_t *expected, const uint32_t *words, size_t n)
{
	uint32_t *at = (uint32_t *)address;
	vm_address_t page = (vm_address_t)at & ~(vm_address_t)(vm_page_size - 1);

	if (memcmp(at, expected, n * sizeof(*at)) != 0 ||
	    vm_protect(mach_task_self(), page, vm_page_size, FALSE, VM_PROT_READ | VM_PROT_WRITE | VM_PROT_COPY) != KERN_SUCCESS) {
		return;
	}
	memcpy(at, words, n * sizeof(*at));
	vm_protect(mach_task_self(), page, vm_page_size, FALSE, VM_PROT_READ | VM_PROT_EXECUTE);
	sys_icache_invalidate(at, n * sizeof(*at));
}

/*
 * The 9 axis fusion takes the compass only while the field is 10 degrees or more off the vertical ("n and g are too
 * close"). Beside a computer, flat on a desk, it was 8 to 12 (12-18): the heading then ran on the gyroscope alone and
 * on the drift the fusion believed it has, a degree a second, until the phone was tilted elsewhere. 3.6 degrees
 * (a sine of 1/16) instead: a rough heading there, but one that stays. locationd has the same (inject_locationd_gnss.c).
 */
static void
compass_steep_fix(uintptr_t slide)
{
	static const uint32_t expected[2] = { 0x9022c7a8, 0xbd4fd104 };
	static const uint32_t words[2] = { 0x52a7b008, 0x1e270104 };   /* mov w8, #0x3d800000; fmov s4, w8 */

	code_change(CM_COMPASS_STEEP + slide, expected, words, 2);
}

/*
 * The same fusion corrects the attitude by the compass until it fits once, then no more until its calibrator says that
 * the field was adjusted, which ours never is: what the gyroscope's drift is thought to be then ran on for good. The
 * branch past the correction is taken out: every compass sample corrects.
 */
static void
compass_always_fix(uintptr_t slide)
{
	static const uint32_t expected[1] = { 0x54000ae1 }, words[1] = { 0xd503201f };

	code_change(CM_COMPASS_ONCE + slide, expected, words, 1);
}

static void
motion_caps_fix(void)
{
	/* adrp x8; ldr x8, [x8, #0x7b8]; cmn x8, #1; b.ne; adrp x8; add x8, x8, #0x711; ldur x0, [x8, #0xaf] */
	static const uint32_t expected[7] = { 0xd022d028, 0xf943dd08, 0xb100051f, 0x540000c1, 0xd022d028, 0x911c4508, 0xf84af100 };
	size_t length = 0;
	uintptr_t slide = (uintptr_t)_dyld_get_shared_cache_range(&length) - CACHE_BASE;
	const uint32_t *code = (const uint32_t *)(CM_MOTION_CAPS_FN + slide);
	volatile uint64_t *caps = (volatile uint64_t *)(CM_MOTION_CAPS + slide);
	const char *said = "not this build's CoreMotion: left alone";
	char line[160];
	int console;

	if (memcmp(code, expected, sizeof(expected)) == 0) {
		uint64_t word = ((uint64_t (*)(void))code)();

		if (word == CAPS_IPHONE12_1 && *caps == word) {
			*caps = word & ~CAPS_COPROCESSOR;
			compass_steep_fix(slide);
			compass_always_fix(slide);
			said = compass_calibrated_start(CM_COMPASS_OUT + slide) ? "fused motion without the coprocessor" :
			    "fused motion without the coprocessor, its compass left alone";
		} else {
			said = "another model's capabilities: left alone";
		}
	}
	console = open("/dev/console", O_WRONLY | O_CLOEXEC);
	if (console >= 0) {
		snprintf(line, sizeof(line), "hakios: CoreMotion in %s: %s\n", getprogname(), said);
		(void)write(console, line, strlen(line));
		close(console);
	}
}

static id
motion_manager_init(id self, SEL selector)
{
	static bool done;

	if (!__atomic_test_and_set(&done, __ATOMIC_ACQ_REL)) {
		motion_caps_fix();
	}
	return original_init(self, selector);
}

__attribute__((constructor))
static void
motion_caps_init(void)
{
	Class manager = objc_getClass("CMMotionManager");      /* (none: the program does not link CoreMotion) */
	Method m = manager != Nil ? class_getInstanceMethod(manager, sel_registerName("init")) : NULL;

	if (m != NULL && m != class_getInstanceMethod(objc_getClass("NSObject"), sel_registerName("init"))) {
		original_init = (id (*)(id, SEL))method_getImplementation(m);
		method_setImplementation(m, (IMP)motion_manager_init);
	}
}
