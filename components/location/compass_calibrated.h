/*
 * The legacy compass of iOS (CLCompass6, in locationd and in CoreMotion, the same code in both) given a field that needs
 * no calibration any more: backboardd has taken the phone's own magnets off it (userland/src/hid_hub.h). Left to itself
 * its calibrator (CLCompassCalibratorAKM and its Kalman filter) starts from nothing in every process, says no heading
 * until the phone has been waved about, and then took off an offset of its own that was not there: 12-18, a heading of
 * 183 degrees where the field says 94, the field 78 uT strong.
 *
 * Its first field is not the measured one but the last it trusted, turned along by the gyroscope: the fusion, which
 * corrects the gyroscope by the compass, was given the gyroscope's own word, learnt a drift that was not there and ran on
 * with it (12-18: a degree a second, the phone lying still). The second is what was measured; it is given for the first.
 *
 * One function gives out what it found (bool, the calibrator and the sample to fill). It is wrapped: while it runs, the
 * calibrator's three field vectors have its offset added back, the offset is 0 and the level is "calibrated"; then
 * everything is put back as it was, so that the calibrator goes on undisturbed. Only while the field is one the earth
 * can have: otherwise its own word stands.
 */
#include <libkern/OSCacheControl.h>
#include <mach/mach.h>
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#define COMPASS_EARTH_LEAST     20.0f   /* uT */
#define COMPASS_EARTH_MOST      70.0f
#define COMPASS_LEVEL           4       /* of 1 to 5: an accuracy between 25 (3) and 10 degrees (5) */

/* the calibrator */
#define COMPASS_AT_FIELD        0x508   /* the field it trusts, turned by the gyroscope (three floats), */
#define COMPASS_AT_SMOOTH       0x520   /* the one measured, smoothed, */
#define COMPASS_AT_SMOOTH2      0x538   /* and once more */
#define COMPASS_AT_OFFSET       0x548   /* what was taken off */
#define COMPASS_AT_LEVEL        0x554   /* int */

__attribute__((used)) static uintptr_t compass_rest;    /* the wrapped function, after the four instructions replaced */
extern bool compass_original(char *calibrator, void *sample) __asm__("_hakios_compass_original");

/* COMPASS_FRAME: the stack its first instructions take */
#define COMPASS_STRING2(x)      #x
#define COMPASS_STRING(x)       COMPASS_STRING2(x)
__asm__(".text\n"
    ".p2align 2\n"
    ".private_extern _hakios_compass_original\n"
    ".globl _hakios_compass_original\n"
    "_hakios_compass_original:\n"
    "	hint	#27\n"                                          /* pacibsp */
    "	stp	d15, d14, [sp, #-" COMPASS_STRING(COMPASS_FRAME) "]!\n"
    "	stp	d13, d12, [sp, #0x10]\n"
    "	stp	d11, d10, [sp, #0x20]\n"
    "	adrp	x16, _compass_rest@PAGE\n"
    "	ldr	x16, [x16, _compass_rest@PAGEOFF]\n"
    "	br	x16\n");

static bool
compass_calibrated(char *calibrator, void *sample)
{
	static const unsigned fields[3] = { COMPASS_AT_FIELD, COMPASS_AT_SMOOTH, COMPASS_AT_SMOOTH2 };
	float was[3][3], offset[3], field[3], strength;
	int level;
	bool answer;

	memcpy(offset, calibrator + COMPASS_AT_OFFSET, sizeof(offset));
	memcpy(&level, calibrator + COMPASS_AT_LEVEL, sizeof(level));
	for (unsigned f = 0; f < 3; f++) {
		memcpy(was[f], calibrator + fields[f], sizeof(was[f]));
	}
	for (unsigned a = 0; a < 3; a++) {
		field[a] = was[1][a] + offset[a];
	}
	strength = sqrtf(field[0] * field[0] + field[1] * field[1] + field[2] * field[2]);
	if (!(strength >= COMPASS_EARTH_LEAST && strength <= COMPASS_EARTH_MOST)) {
		return compass_original(calibrator, sample);
	}
	for (unsigned f = 0; f < 3; f++) {
		for (unsigned a = 0; a < 3; a++) {
			field[a] = was[f == 0 ? 1 : f][a] + offset[a];
		}
		memcpy(calibrator + fields[f], field, sizeof(field));
	}
	memset(calibrator + COMPASS_AT_OFFSET, 0, sizeof(offset));
	memcpy(calibrator + COMPASS_AT_LEVEL, &(int){ COMPASS_LEVEL }, sizeof(int));
	answer = compass_original(calibrator, sample);
	for (unsigned f = 0; f < 3; f++) {
		memcpy(calibrator + fields[f], was[f], sizeof(was[f]));
	}
	memcpy(calibrator + COMPASS_AT_OFFSET, offset, sizeof(offset));
	memcpy(calibrator + COMPASS_AT_LEVEL, &level, sizeof(level));
	return answer;
}

/* Wrap the function at AT, if its first four instructions are the expected ones. */
static bool
compass_calibrated_start(uintptr_t function)
{
	const uint32_t expected[4] = { 0xd503237f, 0x6db83bef - ((COMPASS_FRAME - 0x80) / 8 << 15), 0x6d0133ed, 0x6d022beb };
	uint32_t words[4] = { 0x58000050, 0xd61f0200 };         /* ldr x16, the address after these two; br x16 */
	uint32_t *at = (uint32_t *)function;
	vm_address_t page = (vm_address_t)at & ~(vm_address_t)(vm_page_size - 1);
	vm_size_t length = ((vm_address_t)(at + 4) - page + vm_page_size - 1) & ~(vm_size_t)(vm_page_size - 1);
	uintptr_t to = (uintptr_t)compass_calibrated;

	if (memcmp(at, expected, sizeof(expected)) != 0 ||
	    vm_protect(mach_task_self(), page, length, FALSE, VM_PROT_READ | VM_PROT_WRITE | VM_PROT_COPY) != KERN_SUCCESS) {
		return false;
	}
	compass_rest = (uintptr_t)(at + 4);
	memcpy(&words[2], &to, sizeof(to));
	memcpy(at, words, sizeof(words));
	vm_protect(mach_task_self(), page, length, FALSE, VM_PROT_READ | VM_PROT_EXECUTE);
	sys_icache_invalidate(at, sizeof(words));
	return true;
}
