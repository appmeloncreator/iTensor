/*
 * libhakios-mmsgate: iOS asks CommCenter's carrier bundle whether MMS is on; there is no CommCenter here, so every
 * "MMS enabled / supported and configured" question is answered yes (the bridge in imagent carries the MMS).
 */
#import <Foundation/Foundation.h>
#import <objc/runtime.h>

static BOOL yes_imp(id self, SEL _cmd, ...) { return YES; }

static void
force(const char *cls, const char *sel, BOOL meta)
{
	Class c = objc_getClass(cls);
	if (!c) {
		return;
	}
	if (meta) {
		c = object_getClass(c);
	}
	Method m = class_getInstanceMethod(c, sel_registerName(sel));
	if (m) {
		method_setImplementation(m, (IMP)yes_imp);
	}
}

static void
apply(void)
{
	force("IMCTSMSUtilities", "IMMMSEnabledForPhoneNumber:simID:", YES);
	force("IMCTSMSUtilities", "IMMMSSupportedAndConfiguredForPhoneNumber:simID:", YES);
	force("IMCTSMSUtilitiesManager", "mmsEnabledForPhoneNumber:simID:", NO);
	force("IMCTSMSUtilitiesManager", "mmsDefaultEnabledForPhoneNumber:simID:", NO);
	force("IMServiceImpl", "mmsEnabled", YES);
	force("IMServiceImpl", "mmsEnabledforPhoneNumber:simID:", YES);
	force("CKSOSUtilities", "isMMSEnabled", NO);
	force("IMDServiceReachabilityBaseDelegate", "isMMSEnabledForContext:", NO);
	force("IMDServiceReachabilityDelegatePrivate", "isMMSEnabledForContext:", NO);
}

static void
loaded(const struct mach_header *mh, intptr_t slide)
{
	apply();
}

__attribute__((constructor)) static void
init(void)
{
	extern void _dyld_register_func_for_add_image(void (*)(const struct mach_header *, intptr_t));
	_dyld_register_func_for_add_image(loaded);   /* (frameworks loaded later get it too) */
}
