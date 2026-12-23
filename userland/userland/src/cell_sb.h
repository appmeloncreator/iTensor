/*
 * The status bar's cellular icon from the Pixel's own modem (12-21; after Jesvi-iOS userland/src/cell_sb.h, MIT).
 * Included by inject_sb.c.
 *
 * There is no CommCenter (Apple's baseband daemon has no Apple baseband to talk to), so SpringBoard's
 * STTelephonyStateProvider answers "no cellular" and the status bar shows none. The kernel's modem driver
 * (zuma_modem.c) keeps what the modem itself reports in kern.hakios.cellular_* : the SIM's state, the signal's bars,
 * the registration (1 home, 5 roaming) and the radio technology. Every three seconds they are read here, and on a
 * change the provider's observers (the status bar's data provider among them) are told: cellular telephony present,
 * the SIM in slot 1, and slot 1's subscription with the modem's bars and registration. Nothing is made up: until
 * the modem registers the status bar says so. Boot-arg cellbar=0: not hooked. Also hides the satellite glyph
 * (no satellite radio here); cellsat=0 keeps it.
 */
#include <time.h>

/* its messages also go to /var/tmp/hk-cell.log (SpringBoard's stderr is not kept anywhere) */
static void
cell_say(const char *format, ...)
{
	char line[512];
	va_list ap;
	int n, fd;

	va_start(ap, format);
	n = vsnprintf(line, sizeof(line), format, ap);
	va_end(ap);
	if (n > (int)sizeof(line) - 1) {
		n = sizeof(line) - 1;
	}
	say("%s", line);
	if ((fd = open("/var/tmp/hk-cell.log", O_WRONLY | O_CREAT | O_APPEND, 0644)) >= 0) {
		(void)write(fd, line, (size_t)n);
		close(fd);
	}
}

static struct {
	int sim, bars, reg, rat, radio;
} cell_state = { -1, -1, -1, -1, -1 };
static unsigned long cell_reg_registered = ~0UL, cell_reg_roaming = ~0UL, cell_reg_searching = ~0UL, cell_reg_not = ~0UL;
static unsigned long cell_data_lte = ~0UL, cell_data_nr = ~0UL, cell_data_none = ~0UL;
static id cell_provider;
static BOOL (*cell_orig_has_telephony)(id, SEL);
static BOOL (*cell_orig_radio_active)(id, SEL);
static BOOL (*cell_orig_radio_dead)(id, SEL);
static BOOL (*cell_orig_sim_present)(id, SEL, long);
static id (*cell_orig_subscription)(id, SEL, long);

static int
cell_sysctl(const char *name)
{
	int v = -1;
	size_t n = sizeof(v);

	return sysctlbyname(name, &v, &n, NULL, 0) == 0 ? v : -1;
}

static int
cell_read(void)
{
	typeof(cell_state) s;

	s.sim = cell_sysctl("kern.hakios.cellular_sim");
	s.bars = cell_sysctl("kern.hakios.cellular_bars");
	s.reg = cell_sysctl("kern.hakios.cellular_registered");
	s.rat = cell_sysctl("kern.hakios.cellular_rat");
	s.radio = cell_sysctl("kern.hakios.modem_radio");
	if (s.bars > 4) {
		s.bars = 4;
	}
	int changed = memcmp(&s, &cell_state, sizeof(s)) != 0;
	cell_state = s;
	return changed;
}

/* the enum value whose debug name contains `word` (e.g. "Registered", "LTE") */
static unsigned long
cell_enum_named(const char *function, const char *word, const char *not_word)
{
	id (*name_of)(unsigned long) = (id (*)(unsigned long))dlsym(RTLD_DEFAULT, function);

	if (name_of == NULL) {
		cell_say("hakios: cellular: %s not found\n", function);
		return ~0UL;
	}
	for (unsigned long v = 0; v < 32; v++) {
		id name = name_of(v);
		const char *c = name ? ((const char *(*)(id, SEL))objc_msgSend)(name, sel_registerName("UTF8String")) : NULL;

		if (c != NULL && strcasestr(c, word) != NULL && (not_word == NULL || strcasestr(c, not_word) == NULL)) {
			return v;
		}
	}
	return ~0UL;
}

static BOOL cell_has_telephony(id self, SEL sel) { cell_provider = self; return YES; }
static BOOL cell_radio_active(id self, SEL sel) { cell_provider = self; return cell_state.radio != 0; }
static BOOL cell_radio_dead(id self, SEL sel) { return NO; }

static BOOL
cell_sim_present(id self, SEL sel, long slot)
{
	cell_provider = self;
	return slot == 1 ? cell_state.sim == 5 : cell_orig_sim_present(self, sel, slot);   /* (5: the card ready) */
}

static void
cell_set(id o, const char *setter, id value)
{
	SEL s = sel_registerName(setter);

	if (((BOOL (*)(id, SEL, SEL))objc_msgSend)(o, sel_registerName("respondsToSelector:"), s)) {
		((void (*)(id, SEL, id))objc_msgSend)(o, s, value);
	}
}

static void
cell_set_n(id o, const char *setter, unsigned long value)
{
	SEL s = sel_registerName(setter);

	if (((BOOL (*)(id, SEL, SEL))objc_msgSend)(o, sel_registerName("respondsToSelector:"), s)) {
		((void (*)(id, SEL, unsigned long))objc_msgSend)(o, s, value);
	}
}

static id
cell_nsstring(const char *c)
{
	return ((id (*)(Class, SEL, const char *))objc_msgSend)(objc_getClass("NSString"), sel_registerName("stringWithUTF8String:"), c);
}

static id
cell_subscription(id self, SEL sel, long slot)
{
	Class mutable_class = objc_getClass("STMutableTelephonySubscriptionInfo");
	id info;
	bool registered = cell_state.reg == 1 || cell_state.reg == 5;
	unsigned long reg;

	cell_provider = self;
	if (slot != 1 || mutable_class == Nil || cell_state.sim != 5) {
		return cell_orig_subscription(self, sel, slot);
	}
	info = ((id (*)(id, SEL))objc_msgSend)(((id (*)(Class, SEL))objc_msgSend)(mutable_class, sel_registerName("alloc")),
	    sel_registerName("init"));
	if (info == nil) {
		return cell_orig_subscription(self, sel, slot);
	}
	cell_set(info, "setIdentifier:", cell_nsstring("hakios-modem-slot1"));
	cell_set(info, "setSIMLabel:", cell_nsstring("Primary"));
	cell_set(info, "setShortSIMLabel:", cell_nsstring("P"));
	cell_set(info, "setSIMStatus:", cell_nsstring("kCTSIMSupportSIMStatusReady"));
	reg = cell_state.reg == 5 ? cell_reg_roaming : registered ? cell_reg_registered :
	    cell_state.radio == 1 ? cell_reg_searching : cell_reg_not;
	if (reg == ~0UL && registered) {
		reg = cell_reg_registered;
	}
	if (reg != ~0UL) {
		cell_set_n(info, "setRegistrationStatus:", reg);
		cell_set_n(info, "setCellularRegistrationStatus:", reg);
	}
	{
		unsigned long data = !registered ? cell_data_none : cell_state.rat == 20 ? cell_data_nr : cell_data_lte;

		if (data != ~0UL) {
			cell_set_n(info, "setDataConnectionType:", data);
		}
	}
	cell_set_n(info, "setSignalStrengthBars:", cell_state.radio == 1 && cell_state.bars > 0 ? (unsigned long)cell_state.bars : 0);
	cell_set_n(info, "setMaxSignalStrengthBars:", 4);
	cell_set(info, "setOperatorName:", cell_nsstring(registered ? "Verizon" : ""));
	cell_set(info, "setLastKnownNetworkCountryCode:", cell_nsstring("us"));
	return info;
}

/* the provider's observers are told, as CoreTelephony's callbacks would */
static void
cell_notify(void)
{
	id provider = cell_provider;
	Ivar iv;
	id table;

	if (provider == nil || (iv = class_getInstanceVariable(object_getClass(provider), "_observers")) == NULL ||
	    (table = object_getIvar(provider, iv)) == nil) {
		return;
	}
	id all = ((id (*)(id, SEL))objc_msgSend)(table, sel_registerName("allObjects"));
	long n = ((long (*)(id, SEL))objc_msgSend)(all, sel_registerName("count"));
	SEL subscription = sel_registerName("subscriptionInfoDidChangeForStateProvider:slot:");
	SEL state = sel_registerName("stateDidChangeForStateProvider:enabled:inactiveEnabled:");

	for (long i = 0; i < n; i++) {
		id o = ((id (*)(id, SEL, long))objc_msgSend)(all, sel_registerName("objectAtIndex:"), i);

		if (((BOOL (*)(id, SEL, SEL))objc_msgSend)(o, sel_registerName("respondsToSelector:"), state)) {
			((void (*)(id, SEL, id, BOOL, BOOL))objc_msgSend)(o, state, provider, YES, NO);
		}
		if (((BOOL (*)(id, SEL, SEL))objc_msgSend)(o, sel_registerName("respondsToSelector:"), subscription)) {
			((void (*)(id, SEL, id, long))objc_msgSend)(o, subscription, provider, 1);
		}
	}
	cell_say("hakios: cellular: sim %d, radio %d, %d bars, registration %d, technology %d; %ld observers told\n", cell_state.sim,
	    cell_state.radio, cell_state.bars, cell_state.reg, cell_state.rat, n);
}

static void
cell_tick(void *context)
{
	static id told;

	(void)context;
	if (cell_read() || (cell_provider != nil && cell_provider != told)) {
		cell_notify();
		told = cell_provider;
	}
	dispatch_after_f(dispatch_time(DISPATCH_TIME_NOW, 3 * NSEC_PER_SEC), dispatch_get_main_queue(), NULL, cell_tick);
}

static BOOL cell_no(id self, SEL _cmd) { (void)self; (void)_cmd; return NO; }

static void
cell_hide_satellite(void)
{
	struct { const char *cls, *sel; } off[] = {
		{ "STStewieStatusDomainData", "isStewieActive" },
		{ "STStewieStatusDomainData", "isStewieConnected" },
		{ "STTelephonyStatusDomainData", "isUsingStewieForSOS" },
	};
	unsigned done = 0;

	for (unsigned i = 0; i < sizeof(off) / sizeof(off[0]); i++) {
		Class c = objc_getClass(off[i].cls);
		Method m = c != Nil ? class_getInstanceMethod(c, sel_registerName(off[i].sel)) : NULL;

		if (m != NULL && method_getTypeEncoding(m) != NULL && method_getTypeEncoding(m)[0] == 'B') {
			method_setImplementation(m, (IMP)cell_no);
			done++;
		}
	}
	cell_say("hakios: cellular: satellite glyph off (%u of 3 answers)\n", done);
}

static bool
cell_bootarg(const char *word)
{
	char args[1024];
	size_t size = sizeof(args) - 1;

	if (sysctlbyname("kern.bootargs", args, &size, NULL, 0) != 0) {
		return false;
	}
	args[size < sizeof(args) ? size : sizeof(args) - 1] = 0;
	return strstr(args, word) != NULL;
}

/* the methods a class has, into the log (iOS 27 renamed what Jesvi's iOS had) */
static void
cell_dump(const char *name)
{
	Class c = objc_getClass(name);
	unsigned n = 0;
	Method *list;

	if (c == Nil) {
		cell_say("hakios: cellular: no class %s\n", name);
		return;
	}
	list = class_copyMethodList(c, &n);
	cell_say("hakios: cellular: %s: %u methods\n", name, n);
	for (unsigned i = 0; i < n; i++) {
		cell_say("hakios: cellular:   -%s %s\n", sel_getName(method_getName(list[i])), method_getTypeEncoding(list[i]) ?: "");
	}
	free(list);
	list = class_copyMethodList(object_getClass((id)c), &n);
	for (unsigned i = 0; i < n; i++) {
		cell_say("hakios: cellular:   +%s\n", sel_getName(method_getName(list[i])));
	}
	free(list);
}

static void
cell_hook(void *context)
{
	Class provider = objc_getClass("STTelephonyStateProvider");
	struct { const char *sel; IMP ours; void **orig; } hooks[] = {
		{ "hasCellularTelephony", (IMP)cell_has_telephony, (void **)&cell_orig_has_telephony },
		{ "isCellularRadioCapabilityActive", (IMP)cell_radio_active, (void **)&cell_orig_radio_active },
		{ "isRadioModuleDead", (IMP)cell_radio_dead, (void **)&cell_orig_radio_dead },
		{ "isSIMPresentForSlot:", (IMP)cell_sim_present, (void **)&cell_orig_sim_present },
		{ "subscriptionInfoForSlot:", (IMP)cell_subscription, (void **)&cell_orig_subscription },
	};
	static bool satellite_done;

	(void)context;
	if (!satellite_done && !cell_bootarg("cellsat=0")) {
		satellite_done = true;
		cell_hide_satellite();
	}
	if (provider == Nil || objc_getClass("STMutableTelephonySubscriptionInfo") == Nil) {
		static int tries;

		if (++tries < 120) {
			dispatch_after_f(dispatch_time(DISPATCH_TIME_NOW, NSEC_PER_SEC / 2), dispatch_get_main_queue(), NULL, cell_hook);
		} else {
			cell_say("hakios: cellular: no STTelephonyStateProvider here; status bar left alone\n");
		}
		return;
	}
	{
		static const char *names[] = { "STTelephonyStateProvider", "STMutableTelephonySubscriptionInfo",
		    "STTelephonyStatusDomainDataProvider", "STMutableTelephonyStatusDomainSIMInfo", "STMutableTelephonyStatusDomainData" };

		for (unsigned i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
			cell_dump(names[i]);
		}
	}
	for (unsigned i = 0; i < sizeof(hooks) / sizeof(hooks[0]); i++) {
		if (class_getInstanceMethod(provider, sel_registerName(hooks[i].sel)) == NULL) {
			cell_say("hakios: cellular: -[STTelephonyStateProvider %s] missing; status bar left alone\n", hooks[i].sel);
			return;
		}
	}
	cell_reg_registered = cell_enum_named("STTelephonyRegistrationStatusDebugName", "registered", "not");
	cell_reg_not = cell_enum_named("STTelephonyRegistrationStatusDebugName", "notregistered", NULL);
	cell_reg_searching = cell_enum_named("STTelephonyRegistrationStatusDebugName", "search", NULL);
	cell_reg_roaming = cell_enum_named("STTelephonyRegistrationStatusDebugName", "roam", NULL);
	cell_data_lte = cell_enum_named("STTelephonyDataConnectionTypeDebugName", "lteConnection", "Plus");
	cell_data_nr = cell_enum_named("STTelephonyDataConnectionTypeDebugName", "NR", "NSA");
	cell_data_none = cell_enum_named("STTelephonyDataConnectionTypeDebugName", "none", NULL);
	for (unsigned i = 0; i < sizeof(hooks) / sizeof(hooks[0]); i++) {
		Method m = class_getInstanceMethod(provider, sel_registerName(hooks[i].sel));

		*hooks[i].orig = (void *)method_setImplementation(m, hooks[i].ours);
	}
	cell_say("hakios: cellular: status bar follows kern.hakios.cellular_* (registered=%ld, searching=%ld, LTE=%ld)\n",
	    (long)cell_reg_registered, (long)cell_reg_searching, (long)cell_data_lte);
	cell_tick(NULL);
}

static void
cell_start(void)
{
	if (cell_bootarg("cellbar=0")) {
		return;
	}
	cell_say("hakios: cellular: start in %s[%d]\n", getprogname(), getpid());
	dispatch_async_f(dispatch_get_main_queue(), NULL, cell_hook);   /* as early as SpringBoard's main queue runs */
}
