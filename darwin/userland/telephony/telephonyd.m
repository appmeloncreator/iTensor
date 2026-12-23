/*
 * caiman-telephonyd: the Pixel 9 Pro's telephony call provider -- the part of Apple's CommCenter that iOS's call
 * system talks to. Ported from Jesvi-iOS's redwood-telephonyd (tools/cellular/telephonyd/telephonyd.m, MIT,
 * (c) the Jesvi-iOS authors): it registers with CallKit under CommCenter's identity (signing identifier and
 * application-identifier com.apple.coretelephony, com.apple.callkit private-provider-api), so callservicesd takes it
 * as THE telephony provider: the Phone app, Contacts, Recents, Siri and the call screen use it as on an iPhone.
 *
 * The network side here is the Exynos 5400's own VoLTE (zuma_modem.c), not a SIP stack:
 *   kern.hakios.modem_call_state  "STATE SEQ ID": idle/incoming/dialing/alerting/active/held/ended, a change count
 *   kern.hakios.modem_call        "a" answer, "h" hang up, "d<number>" dial
 * One call at a time (the kernel's state is one call). Numbers are never logged.
 * Log: /var/mobile/Library/Logs/caiman-telephonyd.log
 */
#import <Foundation/Foundation.h>
#import <CallKit/CallKit.h>
#import <AVFoundation/AVFoundation.h>
#include <sys/sysctl.h>
#include <errno.h>
#include <unistd.h>

static void tlog(NSString *fmt, ...) NS_FORMAT_FUNCTION(1, 2);
static void tlog(NSString *fmt, ...)
{
	va_list ap;
	va_start(ap, fmt);
	NSString *s = [[NSString alloc] initWithFormat:fmt arguments:ap];
	va_end(ap);
	static NSDateFormatter *df;
	if (!df) {
		df = [NSDateFormatter new];
		df.dateFormat = @"MM-dd HH:mm:ss.SSS";
	}
	FILE *f = fopen("/var/mobile/Library/Logs/caiman-telephonyd.log", "a");
	if (f) {
		fprintf(f, "%s %s\n", [[df stringFromDate:[NSDate date]] UTF8String], s.UTF8String);
		fclose(f);
	}
}

static BOOL modem_state(char *st, size_t stlen, unsigned *seq)
{
	char buf[64] = { 0 };
	size_t len = sizeof(buf) - 1;
	if (sysctlbyname("kern.hakios.modem_call_state", buf, &len, NULL, 0) != 0) {
		return NO;
	}
	char s[24] = { 0 };
	unsigned q = 0, id = 0;
	if (sscanf(buf, "%23s %u %u", s, &q, &id) < 2) {
		return NO;
	}
	strlcpy(st, s, stlen);
	*seq = q;
	return YES;
}

static int modem_cmd(const char *cmd, const char *what)
{
	int r = sysctlbyname("kern.hakios.modem_call", NULL, NULL, (void *)cmd, strlen(cmd) + 1);
	tlog(@"-> %s: %d%s", what, r, r ? [NSString stringWithFormat:@" (errno %d)", errno].UTF8String : "");
	return r;
}

@interface TD : NSObject <CXProviderDelegate, CXCallObserverDelegate>
@property (strong) CXProvider *provider;
@property (strong) CXCallObserver *observer;
@property (strong) NSUUID *call;                /* the one call iOS knows, if any */
@property BOOL outgoing, connectingReported, connectedReported, answered;
@property (strong) CXAnswerCallAction *answer;
@property (strong) NSDate *answerAt, *dialAt;
@property unsigned seq, dialSeq;
@property (copy) NSString *state;
@property (strong) NSMutableSet<NSUUID *> *finished;
@end

static int td_registered;

@implementation TD

- (instancetype)init
{
	if (!(self = [super init])) {
		return nil;
	}
	CXProviderConfiguration *c = [[CXProviderConfiguration alloc] init];
	@try {
		[c setValue:@"Phone" forKey:@"localizedName"];
	} @catch (NSException *e) {
	}
	c.supportsVideo = NO;
	c.maximumCallGroups = 1;
	c.maximumCallsPerCallGroup = 1;
	c.includesCallsInRecents = YES;
	c.supportedHandleTypes = [NSSet setWithObject:@(CXHandleTypePhoneNumber)];
	@try {
		[c setValue:@YES forKey:@"supportsAudioOnly"];
		[c setValue:@YES forKey:@"supportsRinging"];
	} @catch (NSException *e) {
	}
	_provider = [[CXProvider alloc] initWithConfiguration:c];
	[_provider setDelegate:self queue:nil];
	_observer = [CXCallObserver new];
	[_observer setDelegate:self queue:nil];
	_finished = [NSMutableSet new];
	_state = @"idle";
	char st[24];
	unsigned q = 0;
	if (modem_state(st, sizeof(st), &q)) {
		_seq = q;               /* (what happened before we started is not ours) */
		_state = [NSString stringWithUTF8String:st];
	}
	return self;
}

- (CXCallUpdate *)update:(NSString *)number
{
	CXCallUpdate *u = [CXCallUpdate new];
	if (number.length) {
		u.remoteHandle = [[CXHandle alloc] initWithType:CXHandleTypePhoneNumber value:number];
	}
	u.hasVideo = NO;
	u.supportsHolding = NO;
	u.supportsGrouping = NO;
	u.supportsUngrouping = NO;
	u.supportsDTMF = NO;
	@try {
		[u setValue:@"us" forKey:@"ISOCountryCode"];
	} @catch (NSException *e) {
	}
	return u;
}

- (void)endCall:(CXCallEndedReason)r why:(NSString *)why
{
	NSUUID *u = self.call;
	if (!u) {
		return;
	}
	self.call = nil;
	if (self.answer) {
		[self.answer fail];
		self.answer = nil;
	}
	if ([self.finished containsObject:u]) {
		return;
	}
	[self.finished addObject:u];
	tlog(@"call ended (%@) -> reason %ld", why, (long)r);
	[self.provider reportCallWithUUID:u endedAtDate:[NSDate date] reason:r];
}

- (void)tick
{
	/* an answer the network never confirmed, a dial the modem never took */
	if (self.answer) {
		NSTimeInterval t = -[self.answerAt timeIntervalSinceNow];
		if (t > 15) {
			tlog(@"answer not confirmed in 15 s: failed");
			[self.answer fail];
			self.answer = nil;
			modem_cmd("h", "hang up");
		} else if ([self.state isEqualToString:@"incoming"] && fmod(t, 3.0) < 0.16 && t > 1) {
			modem_cmd("a", "answer (again)");   /* (the modem's early ring sometimes takes a second answer) */
		}
	}
	if (self.dialAt && self.call && self.outgoing && !self.connectingReported && -[self.dialAt timeIntervalSinceNow] > 20) {
		self.dialAt = nil;
		[self endCall:CXCallEndedReasonFailed why:@"the modem never started the call"];
	}

	char st[24];
	unsigned q = 0;
	if (!modem_state(st, sizeof(st), &q) || q == self.seq) {
		return;
	}
	NSString *s = [NSString stringWithUTF8String:st];
	tlog(@"modem: %@ -> %@ (%u)", self.state, s, q);
	self.seq = q;
	self.state = s;

	if ([s isEqualToString:@"incoming"]) {
		if (self.call) {
			return;
		}
		NSUUID *u = [NSUUID UUID];
		self.call = u;
		self.outgoing = NO;
		self.answered = NO;
		/* (12-22) the caller's number from the modem's ring, for the call screen and Recents: never logged */
		char num[40] = { 0 };
		size_t nlen = sizeof(num) - 1;
		NSString *caller = nil;
		if (sysctlbyname("kern.hakios.modem_call_number", num, &nlen, NULL, 0) == 0 && num[0]) {
			caller = [NSString stringWithUTF8String:num];
		}
		tlog(@"incoming call: caller %@", caller.length ? @"known" : @"not given");
		[self.provider reportNewIncomingCallWithUUID:u update:[self update:caller] completion:^(NSError *e) {
			if (!e) {
				tlog(@"incoming call ringing on iOS");
				return;
			}
			tlog(@"iOS did not ring it (%@): declining", e.localizedDescription);
			[self.finished addObject:u];
			if ([self.call isEqual:u]) {
				self.call = nil;
			}
			modem_cmd("h", "decline");
		}];
	} else if ([s isEqualToString:@"dialing"] || [s isEqualToString:@"alerting"]) {
		if (self.call && self.outgoing && !self.connectingReported) {
			self.connectingReported = YES;
			[self.provider reportOutgoingCallWithUUID:self.call startedConnectingAtDate:[NSDate date]];
		}
	} else if ([s isEqualToString:@"active"]) {
		if (!self.call) {
			return;
		}
		if (self.outgoing) {
			if (!self.connectingReported) {
				self.connectingReported = YES;
				[self.provider reportOutgoingCallWithUUID:self.call startedConnectingAtDate:[NSDate date]];
			}
			if (!self.connectedReported) {
				self.connectedReported = YES;
				[self.provider reportOutgoingCallWithUUID:self.call connectedAtDate:[NSDate date]];
				tlog(@"outgoing call connected");
			}
		} else if (self.answer) {
			[self.answer fulfillWithDateConnected:[NSDate date]];
			self.answer = nil;
			self.answered = YES;
			tlog(@"incoming call answered");
		}
	} else if ([s isEqualToString:@"ended"] || [s isEqualToString:@"idle"]) {
		if (!self.call) {
			return;
		}
		CXCallEndedReason r = CXCallEndedReasonRemoteEnded;
		if (!self.outgoing && !self.answered && !self.answer) {
			r = CXCallEndedReasonUnanswered;
		} else if (self.outgoing && !self.connectedReported) {
			r = CXCallEndedReasonFailed;
		}
		[self endCall:r why:@"the network ended it"];
	}
}

/* ---- CallKit ---- */
- (void)providerDidBegin:(CXProvider *)p
{
	td_registered = 1;
	tlog(@"provider registered as the telephony provider");
}

- (void)providerDidReset:(CXProvider *)p
{
	tlog(@"provider reset by iOS: ending the call");
	if (self.call) {
		modem_cmd("h", "hang up");
		[self.finished addObject:self.call];
	}
	self.call = nil;
	self.answer = nil;
}

- (void)provider:(CXProvider *)p performStartCallAction:(CXStartCallAction *)a
{
	if (self.call) {
		tlog(@"dial refused: a call is already up");
		[a fail];
		return;
	}
	char cmd[40] = "d";
	size_t n = 1;
	for (const char *c = a.handle.value.UTF8String; c && *c && n < sizeof(cmd) - 1; c++) {
		if ((*c >= '0' && *c <= '9') || *c == '+' || *c == '*' || *c == '#') {
			cmd[n++] = *c;
		}
	}
	cmd[n] = 0;
	tlog(@"dial (%u digits)", (unsigned)(n - 1));
	if (n < 2) {
		[a fail];
		return;
	}
	self.call = a.callUUID;
	self.outgoing = YES;
	self.connectingReported = NO;
	self.connectedReported = NO;
	self.dialAt = [NSDate date];
	if (access("/var/mobile/telephonyd.test", F_OK) == 0) {
		/* test: the whole iOS path, nothing to the radio; connected after 2 s, ends itself after 25 s */
		memset(cmd, 0, sizeof(cmd));
		tlog(@"TEST dial: not sent to the modem");
		[a fulfillWithDateStarted:[NSDate date]];
		[p reportOutgoingCallWithUUID:a.callUUID startedConnectingAtDate:[NSDate date]];
		self.connectingReported = YES;
		NSUUID *tu = a.callUUID;
		dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC), dispatch_get_main_queue(), ^{
			if ([tu isEqual:self.call]) {
				self.connectedReported = YES;
				[self.provider reportOutgoingCallWithUUID:tu connectedAtDate:[NSDate date]];
				tlog(@"TEST call connected");
			}
		});
		dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 25 * NSEC_PER_SEC), dispatch_get_main_queue(), ^{
			if ([tu isEqual:self.call]) {
				[self endCall:CXCallEndedReasonRemoteEnded why:@"test"];
			}
		});
		return;
	}
	int r = modem_cmd(cmd, "dial");
	memset(cmd, 0, sizeof(cmd));
	if (r != 0) {
		self.call = nil;
		[a fail];
		return;
	}
	[a fulfillWithDateStarted:[NSDate date]];
	[p reportCallWithUUID:a.callUUID updated:[self update:a.handle.value]];
}

- (void)provider:(CXProvider *)p performAnswerCallAction:(CXAnswerCallAction *)a
{
	if (![a.callUUID isEqual:self.call]) {
		[a fail];
		return;
	}
	self.answer = a;
	self.answerAt = [NSDate date];
	if ([self.state isEqualToString:@"active"]) {   /* (already up) */
		[a fulfillWithDateConnected:[NSDate date]];
		self.answer = nil;
		self.answered = YES;
		return;
	}
	modem_cmd("a", "answer");
}

- (void)provider:(CXProvider *)p performEndCallAction:(CXEndCallAction *)a
{
	[self.finished addObject:a.callUUID];
	if ([a.callUUID isEqual:self.call]) {
		if (self.answer) {
			[self.answer fail];
			self.answer = nil;
		}
		modem_cmd("h", "hang up");
		self.call = nil;
	}
	[a fulfillWithDateEnded:[NSDate date]];
}

- (void)provider:(CXProvider *)p performSetHeldCallAction:(CXSetHeldCallAction *)a
{
	tlog(@"hold asked: not supported yet");
	[a fail];
}

- (void)provider:(CXProvider *)p performSetMutedCallAction:(CXSetMutedCallAction *)a
{
	tlog(@"mute %d asked (not wired to the modem yet)", a.muted);
	[a fulfill];
}

- (void)provider:(CXProvider *)p performPlayDTMFCallAction:(CXPlayDTMFCallAction *)a
{
	tlog(@"DTMF asked: not supported yet");
	[a fulfill];
}

- (void)provider:(CXProvider *)p performSetGroupCallAction:(CXSetGroupCallAction *)a
{
	[a fail];
}

- (void)provider:(CXProvider *)p timedOutPerformingAction:(CXAction *)a
{
	tlog(@"iOS timed out an action: %@", NSStringFromClass([a class]));
}

- (void)provider:(CXProvider *)p didActivateAudioSession:(AVAudioSession *)s
{
	tlog(@"call audio session on (the voice goes modem <-> AoC directly)");
}

- (void)provider:(CXProvider *)p didDeactivateAudioSession:(AVAudioSession *)s
{
	tlog(@"call audio session off");
}

/* safety net: a call iOS has ended must not stay up at the network */
- (void)callObserver:(CXCallObserver *)o callChanged:(CXCall *)c
{
	if (!c.hasEnded || [self.finished containsObject:c.UUID] || ![c.UUID isEqual:self.call]) {
		return;
	}
	[self.finished addObject:c.UUID];
	tlog(@"call ended by iOS without an end action: hanging up");
	modem_cmd("h", "hang up");
	self.call = nil;
}
@end

/* CallKit must take us as the telephony provider within 30 s; if not, exit non-zero and launchd starts us again */
static void td_watchdog(void)
{
	dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 30 * NSEC_PER_SEC), dispatch_get_main_queue(), ^{
		if (td_registered) {
			return;
		}
		tlog(@"not registered as the telephony provider after 30 s: starting again");
		exit(1);
	});
}

int main(void)
{
	@autoreleasepool {
		tlog(@"caiman-telephonyd starting (pid %d)", getpid());
		td_watchdog();
		static TD *td;
		td = [TD new];
		[NSTimer scheduledTimerWithTimeInterval:0.15 repeats:YES block:^(NSTimer *t) {
			[td tick];
		}];
		[[NSRunLoop mainRunLoop] run];
	}
	return 0;
}
