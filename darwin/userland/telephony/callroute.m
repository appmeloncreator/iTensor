/*
 * libhakios-callroute.dylib: the call's audio route on caiman, as iOS's call system sees it. After Jesvi-iOS's
 * phone_speaker_hook (userland/src/phone_dial.h, MIT): our audio plug-in has no receiver port iOS knows, so iOS saw one
 * route (neither receiver nor speaker): the call screen greyed its Speaker button, and callservicesd's
 * CSDProximityController never switched the proximity sensor on ("Proximity detection should be 0 since isReceiver: 0,
 * isSpeaker: 0"), so the screen stayed on at the ear.
 *
 * In callservicesd and InCallService, TURouteController offers two routes: "iPhone" (the receiver: the earpiece) and
 * "Speaker". The truth is the kernel's kern.hakios.aoc_voice_route (0 earpiece, 1 speakers; zuma_aoc.c switches the
 * amplifiers at once and starts every call on the earpiece); picking a route writes it and posts com.hakios.call.route,
 * on which every process with this library tells its route controllers' delegates that the routes changed (so
 * callservicesd re-decides the proximity sensor). Loaded by the kernel's library insertion (kern.exec_inject, set up by
 * /var/jb/hakios-phone.sh).
 */
#import <Foundation/Foundation.h>
#import <objc/runtime.h>
#import <objc/message.h>
#include <notify.h>
#include <sys/sysctl.h>
#include <os/log.h>

#define NOTE "com.hakios.call.route"

static id rt_rcv, rt_spk;
static int rt_local;                    /* (when the kernel has no aoc_voice_route) */
static NSHashTable *rt_controllers;

static int
rt_get(void)
{
	int v = 0;
	size_t len = sizeof(v);
	if (sysctlbyname("kern.hakios.aoc_voice_route", &v, &len, NULL, 0) != 0) {
		return rt_local;
	}
	return v ? 1 : 0;
}

static id
rt_make(NSString *uid, NSString *name, BOOL speaker)
{
	id r = ((id (*)(id, SEL, id, id))objc_msgSend)([objc_getClass("TURoute") alloc], sel_registerName("initWithUniqueIdentifier:name:"), uid, name);
	((void (*)(id, SEL, BOOL))objc_msgSend)(r, sel_registerName(speaker ? "setSpeaker:" : "setReceiver:"), YES);
	@try {
		((void (*)(id, SEL, long long))objc_msgSend)(r, sel_registerName("setDeviceType:"), speaker ? 2 : 1);
	} @catch (NSException *e) {
	}
	return r;
}

static void
rt_refresh(void)
{
	if (!rt_rcv) {
		rt_rcv = rt_make(@"com.hakios.route.receiver", @"iPhone", NO);
		rt_spk = rt_make(@"com.hakios.route.speaker", @"Speaker", YES);
	}
	int s = rt_get();
	((void (*)(id, SEL, BOOL))objc_msgSend)(rt_rcv, sel_registerName("setCurrentlyPicked:"), !s);
	((void (*)(id, SEL, BOOL))objc_msgSend)(rt_spk, sel_registerName("setCurrentlyPicked:"), s);
}

static void
rt_seen(id controller)
{
	@synchronized (rt_controllers) {
		[rt_controllers addObject:controller];
	}
}

/* every route controller's delegates told the routes changed (each on the controller's own queue) */
static void
rt_tell(void)
{
	NSArray *cs;
	@synchronized (rt_controllers) {
		cs = rt_controllers.allObjects;
	}
	static const char *sels[] = { "routesChangedForRouteController:", "pickedRouteChangedForRouteController:" };
	for (id c in cs) {
		void (^tell)(void) = ^{
			NSHashTable *d = nil;
			@try {
				d = [c valueForKey:@"delegates"];
			} @catch (NSException *e) {
			}
			for (id del in d.allObjects) {
				for (unsigned i = 0; i < sizeof(sels) / sizeof(sels[0]); i++) {
					SEL s = sel_registerName(sels[i]);
					if ([del respondsToSelector:s]) {
						((void (*)(id, SEL, id))objc_msgSend)(del, s, c);
					}
				}
			}
		};
		dispatch_queue_t q = nil;
		@try {
			q = [c valueForKey:@"queue"];
		} @catch (NSException *e) {
		}
		dispatch_async(q ?: dispatch_get_main_queue(), tell);
	}
}

static void
rt_set(int speaker)
{
	int v = speaker ? 1 : 0;
	if (sysctlbyname("kern.hakios.aoc_voice_route", NULL, NULL, &v, sizeof(v)) != 0) {
		rt_local = v;
	}
	os_log(OS_LOG_DEFAULT, "hakios-callroute: %{public}s picked in %{public}s", v ? "speaker" : "receiver", getprogname());
	rt_refresh();
	notify_post(NOTE);
}

static id h_routes(id self, SEL _cmd)
{
	rt_seen(self);
	rt_refresh();
	return @[ rt_rcv, rt_spk ];
}
static id h_picked(id self, SEL _cmd) { rt_seen(self); rt_refresh(); return rt_get() ? rt_spk : rt_rcv; }
static id h_spk(id self, SEL _cmd) { rt_seen(self); rt_refresh(); return rt_spk; }
static id h_rcv(id self, SEL _cmd) { rt_seen(self); rt_refresh(); return rt_rcv; }
static id h_by_id(id self, SEL _cmd)
{
	rt_seen(self);
	rt_refresh();
	return @{ @"com.hakios.route.receiver": rt_rcv, @"com.hakios.route.speaker": rt_spk };
}
static BOOL h_yes(id self, SEL _cmd) { return YES; }
static BOOL h_no(id self, SEL _cmd) { return NO; }
static void h_pick(id self, SEL _cmd, id route)
{
	rt_seen(self);
	rt_set(route && ((BOOL (*)(id, SEL))objc_msgSend)(route, sel_registerName("isSpeaker")));
}
static void h_pick_p(id self, SEL _cmd, id route, long long prov) { h_pick(self, _cmd, route); }
static void h_pick_id(id self, SEL _cmd, id ident)
{
	rt_seen(self);
	rt_set([ident isKindOfClass:[NSString class]] && [(NSString *)ident containsString:@"speaker"]);
}
static void h_pick_id_p(id self, SEL _cmd, id ident, long long prov) { h_pick_id(self, _cmd, ident); }

static void
rt_hook(void)
{
	static int tries;
	Class rc = objc_getClass("TURouteController");
	if (!rc || !objc_getClass("TURoute")) {
		if (tries++ < 40) {
			dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 500 * NSEC_PER_MSEC), dispatch_get_main_queue(), ^{ rt_hook(); });
		}
		return;
	}
	struct { const char *sel; IMP imp; } h[] = {
		{ "routes", (IMP)h_routes }, { "pickedRoute", (IMP)h_picked }, { "speakerRoute", (IMP)h_spk },
		{ "receiverRoute", (IMP)h_rcv }, { "routesByUniqueIdentifier", (IMP)h_by_id },
		{ "hasOnlyBuiltInRoutes", (IMP)h_yes }, { "areAuxiliaryRoutesAvailable", (IMP)h_no },
		{ "pickRoute:", (IMP)h_pick }, { "pickRoute:routeSelectionProvenance:", (IMP)h_pick_p },
		{ "pickRouteWithUniqueIdentifier:", (IMP)h_pick_id },
		{ "pickRouteWithUniqueIdentifier:routeSelectionProvenance:", (IMP)h_pick_id_p },
		{ "pickRouteWhenAvailableWithUniqueIdentifier:", (IMP)h_pick_id },
		{ "pickRouteWhenAvailableWithUniqueIdentifier:routeSelectionProvenance:", (IMP)h_pick_id_p },
	};
	unsigned n = 0;
	for (unsigned i = 0; i < sizeof(h) / sizeof(h[0]); i++) {
		Method m = class_getInstanceMethod(rc, sel_registerName(h[i].sel));
		if (m) {
			method_setImplementation(m, h[i].imp);
			n++;
		}
	}
	int tok;
	notify_register_dispatch(NOTE, &tok, dispatch_get_main_queue(), ^(int t) {
		(void)t;
		rt_refresh();
		rt_tell();
	});
	os_log(OS_LOG_DEFAULT, "hakios-callroute: in %{public}s, %u methods, route %d", getprogname(), n, rt_get());
}

__attribute__((constructor))
static void
rt_init(void)
{
	const char *p = getprogname();
	if (!p || (strcmp(p, "callservicesd") && strcmp(p, "InCallService"))) {
		return;
	}
	rt_controllers = [NSHashTable weakObjectsHashTable];
	dispatch_async(dispatch_get_main_queue(), ^{ rt_hook(); });
}
