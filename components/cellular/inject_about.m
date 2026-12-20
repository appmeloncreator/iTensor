/*
 * libhakios-about.dylib, in Settings: the phone's IMEI on General > About.
 *
 * iOS draws its own IMEI rows only with CommCenter's SIM slots and the "cellular-data" capability, neither of which is
 * here (no iPhone baseband): so the row is added with the page's own helper (PSGAboutDataSource's
 * _addKey:localizedString:value:isCopyable:) where an iPhone has it, right after the Bluetooth address. The number is the
 * one the kernel has from the phone's bootloader (kern.hakios.cellular_imei: for root, and for who holds
 * com.apple.coretelephony.Identity.get, as Settings does). It goes nowhere else and is never written to a log.
 * (A key of our own, not Apple's "ModemIMEI": that one's menu asks for a SIM slot, and there is none.)
 */
#import <Foundation/Foundation.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <sys/sysctl.h>
#include <unistd.h>

#define ABOUT "/System/Library/PreferenceBundles/AboutSettings.bundle/AboutSettings"
#define ROW @"HakiosIMEI"

static void (*add_key)(id, SEL, id, id, bool);

/* (Settings runs as mobile and cannot write to the console: NSLog, read with oslog) */
static NSString *
the_imei(void)
{
	char text[32] = "";
	size_t size = sizeof(text) - 1;
	NSString *number = nil;

	if (sysctlbyname("kern.hakios.cellular_imei", text, &size, NULL, 0) == 0 && strlen(text) == 15 &&
	    strspn(text, "0123456789") == 15) {
		/* as an iPhone shows it: 35 000000 000000 0 */
		number = [NSString stringWithFormat:@"%.2s %.6s %.6s %.1s", text, text + 2, text + 8, text + 14];
	}
	memset_s(text, sizeof(text), 0, sizeof(text));
	return number;
}

static void
add_key_here(id self, SEL selector, id key, id title, bool copyable)
{
	NSString *number;

	add_key(self, selector, key, title, copyable);
	if ([key isKindOfClass:[NSString class]] && [key isEqualToString:@"BTMACAddress"] && (number = the_imei()) != nil) {
		((void (*)(id, SEL, id, id, id, bool))objc_msgSend)(self, sel_registerName("_addKey:localizedString:value:isCopyable:"),
		    ROW, @"IMEI", number, true);
		NSLog(@"hakios: about: the IMEI's row added");
	}
}

static void
marker(__unused id self, __unused SEL selector)
{
}

__attribute__((constructor))
static void
hakios_about_init(void)
{
	Class source;
	Method add, add_value;

	if (strcmp(getprogname(), "Preferences") != 0) {
		return;
	}
	(void)dlopen(ABOUT, RTLD_LAZY);         /* (Settings opens the same one when the page is first shown) */
	source = objc_getClass("PSGAboutDataSource");
	add = source ? class_getInstanceMethod(source, sel_registerName("_addKey:localizedString:isCopyable:")) : NULL;
	add_value = source ? class_getInstanceMethod(source, sel_registerName("_addKey:localizedString:value:isCopyable:")) : NULL;
	if (add == NULL || add_value == NULL || strcmp(method_getTypeEncoding(add), "v36@0:8@16@24B32") != 0 ||
	    strcmp(method_getTypeEncoding(add_value), "v44@0:8@16@24@32B40") != 0) {
		NSLog(@"hakios: about: the page is not as known: left alone");
		return;
	}
	if (!class_addMethod(source, sel_registerName("hakios_about"), (IMP)marker, "v16@0:8")) {
		return;                         /* (in here twice: one row is enough) */
	}
	add_key = (void (*)(id, SEL, id, id, bool))method_getImplementation(add);
	method_setImplementation(add, (IMP)add_key_here);
}
