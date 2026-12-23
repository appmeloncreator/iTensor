/*
 * libhakios-sms.dylib: the Pixel 9 Pro's texts in the Messages app, inside imagent (iOS 27). Ported from Jesvi-iOS's
 * RedwoodSMS (userland/src/sms_bridge.m, MIT) with the PDU codec of omamobile's sms_codec.py (MIT).
 *
 * There is no CommCenter: texts travel over the modem's own IMS (zuma_modem.c).
 *  - in: kern.hakios.modem_sms_in gives the oldest received message (service centre + TPDU, hex). It is written to
 *    /var/mobile/Library/SMS/hakios-in first, then taken from the kernel (kern.hakios.modem_sms_pop), then decoded
 *    (parts of a long text wait there for the rest) and handed to -[IMDTelephonyServiceSession
 *    _processReceivedSMSMessage:storageContext:receivedViaRelay:serviceName:completionBlock:] as a BlastDoorSMSMessage,
 *    so it lands in Messages with the usual notification.
 *  - out: -[IMDTelephonyServiceSession sendMessage:toChat:style:account:] of the SMS session: the text is cut into
 *    SMS-SUBMIT parts, each written to kern.hakios.modem_sms_send and waited for; then "Delivered"
 *    (didSendMessage:forChat:style:account:forceDate:) or "Not Delivered" (didReceiveError:forMessageID:forceError:account:).
 * Log: /var/mobile/Library/Logs/hakios-sms.log -- never a message's text or number.
 */
#import <Foundation/Foundation.h>
#import <objc/runtime.h>
#import <objc/message.h>
#include <sys/sysctl.h>
#include <sys/stat.h>
#include <unistd.h>
#include <os/log.h>
extern void *os_transaction_create(const char *description);
static void *keep_alive;

static NSString *const InDir = @"/var/mobile/Library/SMS/hakios-in";

static void slog(NSString *fmt, ...) NS_FORMAT_FUNCTION(1, 2);
static void slog(NSString *fmt, ...)
{
	va_list ap;
	va_start(ap, fmt);
	NSString *s = [[NSString alloc] initWithFormat:fmt arguments:ap];
	va_end(ap);
	os_log(OS_LOG_DEFAULT, "hakios-sms: %{public}s", s.UTF8String);
	static NSDateFormatter *df;
	if (!df) {
		df = [NSDateFormatter new];
		df.dateFormat = @"MM-dd HH:mm:ss";
	}
	FILE *f = fopen("/var/mobile/Library/Logs/hakios-sms.log", "a");
	if (f) {
		fprintf(f, "%s %s\n", [[df stringFromDate:[NSDate date]] UTF8String], s.UTF8String);
		fclose(f);
	}
}

/* ---------------- the codec (3GPP TS 23.038 / 23.040) ---------------- */
static NSString *const GSM = @"@£$¥èéùìòÇ\nØø\rÅåΔ_ΦΓΛΩΠΨΣΘΞ\x1bÆæßÉ !\"#¤%&'()*+,-./0123456789:;<=>?¡ABCDEFGHIJKLMNOPQRSTUVWXYZÄÖÑÜ§¿abcdefghijklmnopqrstuvwxyzäöñüà";

static NSString *
gsm_ext(int v)
{
	switch (v) {
	case 10: return @"\f";
	case 20: return @"^";
	case 40: return @"{";
	case 41: return @"}";
	case 47: return @"\\";
	case 60: return @"[";
	case 61: return @"~";
	case 62: return @"]";
	case 64: return @"|";
	case 101: return @"€";
	default: return @"\uFFFD";
	}
}

/* septets [skip, count) of DATA */
static NSString *
unpack7(const uint8_t *d, size_t len, int count, int skip)
{
	NSMutableString *out = [NSMutableString string];
	BOOL esc = NO;
	for (int i = skip; i < count; i++) {
		int bit = i * 7, byte = bit / 8, sh = bit % 8;
		if ((size_t)byte >= len) {
			break;
		}
		int v = d[byte] >> sh;
		if (sh > 1 && (size_t)byte + 1 < len) {
			v |= d[byte + 1] << (8 - sh);
		}
		v &= 0x7f;
		if (esc) {
			[out appendString:gsm_ext(v)];
			esc = NO;
		} else if (v == 27) {
			esc = YES;
		} else {
			[out appendString:[GSM substringWithRange:NSMakeRange(v, 1)]];
		}
	}
	return out;
}

/* GSM septet values of TEXT, or nil when a character has none */
static NSArray<NSArray<NSNumber *> *> *
gsm_units(NSString *text)
{
	static NSDictionary *ext;
	if (!ext) {
		ext = @{ @"\f": @10, @"^": @20, @"{": @40, @"}": @41, @"\\": @47, @"[": @60, @"~": @61, @"]": @62, @"|": @64, @"€": @101 };
	}
	NSMutableArray *u = [NSMutableArray array];
	__block BOOL ok = YES;
	[text enumerateSubstringsInRange:NSMakeRange(0, text.length) options:NSStringEnumerationByComposedCharacterSequences
	    usingBlock:^(NSString *c, NSRange r, NSRange er, BOOL *stop) {
		NSRange f = c.length == 1 ? [GSM rangeOfString:c] : NSMakeRange(NSNotFound, 0);
		if (f.location != NSNotFound && f.location != 27) {
			[u addObject:@[ @(f.location) ]];
		} else if (ext[c]) {
			[u addObject:@[ @27, ext[c] ]];
		} else {
			ok = NO;
			*stop = YES;
		}
	}];
	return ok ? u : nil;
}

static NSData *
address_bytes(NSString *num)
{
	BOOL intl = [num hasPrefix:@"+"];
	NSString *d = intl ? [num substringFromIndex:1] : num;
	NSMutableData *m = [NSMutableData data];
	uint8_t h[2] = { (uint8_t)d.length, intl ? 0x91 : 0x81 };
	[m appendBytes:h length:2];
	for (NSUInteger i = 0; i < d.length; i += 2) {
		int lo = [d characterAtIndex:i] - '0';
		int hi = i + 1 < d.length ? [d characterAtIndex:i + 1] - '0' : 15;
		uint8_t b = (uint8_t)(hi << 4 | lo);
		[m appendBytes:&b length:1];
	}
	return m;
}

/* the number as omamobile's number(): +1 for 10-digit US numbers; nil when not a phone number */
static NSString *
normal_number(NSString *v)
{
	NSMutableString *s = [NSMutableString string];
	for (NSUInteger i = 0; i < v.length; i++) {
		unichar c = [v characterAtIndex:i];
		if ((c >= '0' && c <= '9') || (c == '+' && s.length == 0)) {
			[s appendFormat:@"%C", c];
		}
	}
	NSString *digits = [s hasPrefix:@"+"] ? [s substringFromIndex:1] : s;
	if (![s hasPrefix:@"+"] && digits.length == 10 && [digits characterAtIndex:0] >= '2') {
		return [@"+1" stringByAppendingString:digits];
	}
	if (![s hasPrefix:@"+"] && digits.length == 11 && [digits hasPrefix:@"1"]) {
		return [@"+" stringByAppendingString:digits];
	}
	return digits.length >= 3 && digits.length <= 15 ? s : nil;
}

/* SMS-SUBMIT parts for TEXT to NUM (7-bit when every character is GSM, else UCS-2; concatenated past one part) */
static NSArray<NSData *> *
submit_pdus(NSString *num, NSString *text)
{
	NSArray *g = gsm_units(text);
	NSMutableArray<NSArray<NSNumber *> *> *units = [NSMutableArray array];
	if (g) {
		[units addObjectsFromArray:g];
	} else {
		NSData *u16 = [text dataUsingEncoding:NSUTF16BigEndianStringEncoding];
		const uint8_t *b = u16.bytes;
		/* (surrogate pairs kept together: one unit of 4 bytes) */
		for (NSUInteger i = 0; i + 1 < u16.length;) {
			uint16_t w = (uint16_t)(b[i] << 8 | b[i + 1]);
			NSUInteger n = (w >= 0xd800 && w < 0xdc00 && i + 3 < u16.length) ? 4 : 2;
			NSMutableArray *one = [NSMutableArray array];
			for (NSUInteger k = 0; k < n; k++) {
				[one addObject:@(b[i + k])];
			}
			[units addObject:one];
			i += n;
		}
	}
	NSUInteger total = 0;
	for (NSArray *u in units) {
		total += u.count;
	}
	NSUInteger single = g ? 160 : 140, limit = total <= single ? single : (g ? 153 : 134);
	NSMutableArray<NSMutableArray<NSNumber *> *> *parts = [NSMutableArray arrayWithObject:[NSMutableArray array]];
	for (NSArray *u in units) {
		if (parts.lastObject.count + u.count > limit) {
			[parts addObject:[NSMutableArray array]];
		}
		[parts.lastObject addObjectsFromArray:u];
	}
	if (parts.count > 10) {
		return nil;
	}
	uint8_t ref = (uint8_t)arc4random_uniform(256);
	NSData *addr = address_bytes(num);
	NSMutableArray *out = [NSMutableArray array];
	for (NSUInteger i = 0; i < parts.count; i++) {
		NSArray *part = parts[i];
		NSMutableData *pdu = [NSMutableData data];
		BOOL udh = parts.count > 1;
		uint8_t h[2] = { udh ? 0x41 : 0x01, 0 };
		[pdu appendBytes:h length:2];
		[pdu appendData:addr];
		uint8_t udhb[6] = { 5, 0, 3, ref, (uint8_t)parts.count, (uint8_t)(i + 1) };
		if (g) {
			int skip = udh ? 7 : 0;         /* (6 header bytes = 48 bits = 7 septets with fill) */
			int count = skip + (int)part.count;
			NSMutableData *body = [NSMutableData dataWithLength:(count * 7 + 7) / 8];
			uint8_t *bb = body.mutableBytes;
			if (udh) {
				memcpy(bb, udhb, 6);
			}
			for (NSUInteger k = 0; k < part.count; k++) {
				int bit = (int)(skip + k) * 7, v = [part[k] intValue];
				bb[bit / 8] |= (uint8_t)(v << (bit % 8));
				if (bit % 8 > 1) {
					bb[bit / 8 + 1] |= (uint8_t)(v >> (8 - bit % 8));
				}
			}
			uint8_t t[3] = { 0, 0, (uint8_t)count };
			[pdu appendBytes:t length:3];
			[pdu appendData:body];
		} else {
			NSMutableData *body = [NSMutableData data];
			if (udh) {
				[body appendBytes:udhb length:6];
			}
			for (NSNumber *n in part) {
				uint8_t c = (uint8_t)n.intValue;
				[body appendBytes:&c length:1];
			}
			uint8_t t[3] = { 0, 8, (uint8_t)body.length };
			[pdu appendBytes:t length:3];
			[pdu appendData:body];
		}
		[out addObject:pdu];
	}
	return out;
}

/* SMS-DELIVER (after the service centre's address): sender, time, text, concatenation (ref, total, seq) */
static NSDictionary *
deliver_decode(const uint8_t *p, size_t len)
{
	if (len < 3 || (p[0] & 3) != 0) {
		return nil;
	}
	uint8_t first = p[0], n = p[1], toa = p[2];
	size_t pos = 3, size = (n + 1) / 2;
	if (pos + size + 10 > len) {
		return nil;
	}
	NSString *sender;
	if ((toa & 0x70) == 0x50) {
		sender = unpack7(p + pos, size, n * 4 / 7, 0);
	} else {
		NSMutableString *s = [NSMutableString string];
		for (size_t i = 0; i < size; i++) {
			[s appendFormat:@"%x%x", p[pos + i] & 15, p[pos + i] >> 4];
		}
		sender = [s substringToIndex:MIN((NSUInteger)n, s.length)];
		if ((toa & 0x70) == 0x10) {
			sender = [@"+" stringByAppendingString:sender];
		}
	}
	pos += size;
	uint8_t dcs = p[pos + 1];
	pos += 2;
	const uint8_t *st = p + pos;
	pos += 7;
#define BCD(x) (((x) & 15) * 10 + ((x) >> 4))
	NSDateComponents *dc = [NSDateComponents new];
	dc.year = 2000 + BCD(st[0]);
	dc.month = BCD(st[1]);
	dc.day = BCD(st[2]);
	dc.hour = BCD(st[3]);
	dc.minute = BCD(st[4]);
	dc.second = BCD(st[5]);
	int zq = BCD(st[6] & 0xf7) * 15 * 60;
	dc.timeZone = [NSTimeZone timeZoneForSecondsFromGMT:(st[6] & 8) ? -zq : zq];
	NSDate *date = [[NSCalendar calendarWithIdentifier:NSCalendarIdentifierGregorian] dateFromComponents:dc] ?: [NSDate date];
	if (pos >= len) {
		return nil;
	}
	uint8_t udl = p[pos];
	const uint8_t *data = p + pos + 1;
	size_t dlen = len - pos - 1;
	size_t header = 0;
	int cref = -1, ctot = 0, cseq = 0, dport = -1;
	if ((first & 0x40) && dlen > 0) {
		header = data[0] + 1;
		if (header > dlen) {
			return nil;
		}
		for (size_t i = 1; i + 2 <= header;) {
			uint8_t tag = data[i], sz = data[i + 1];
			const uint8_t *v = data + i + 2;
			if (i + 2 + sz > header) {
				break;
			}
			if (tag == 0 && sz == 3) {
				cref = v[0], ctot = v[1], cseq = v[2];
			} else if (tag == 8 && sz == 4) {
				cref = v[0] << 8 | v[1], ctot = v[2], cseq = v[3];
			} else if (tag == 5 && sz == 4) {
				dport = v[0] << 8 | v[1];
			} else if (tag == 4 && sz == 2) {
				dport = v[0];
			}
			i += 2 + sz;
		}
	}
	int alphabet = (dcs & 0xc0) == 0 ? (dcs >> 2) & 3 : ((dcs & 0xf0) == 0xe0 ? 2 : ((dcs & 0xf0) == 0xf0 && (dcs & 4)) ? 1 : 0);
	NSString *text;
	if (alphabet == 0) {
		text = unpack7(data, dlen, udl, (int)((header * 8 + 6) / 7));
	} else if (alphabet == 2) {
		size_t l = MIN((size_t)udl, dlen);
		text = l > header ? [[NSString alloc] initWithBytes:data + header length:(l - header) & ~1u encoding:NSUTF16BigEndianStringEncoding] : @"";
	} else {
		text = @"(a multimedia or binary message this phone cannot show yet)";
	}
	NSMutableDictionary *r = [@{ @"sender": sender ?: @"", @"date": date, @"text": text ?: @"" } mutableCopy];
	if (alphabet == 1 && dport == 2948) {      /* a WAP push (an MMS notification): its bytes, after the header */
		size_t l = MIN((size_t)udl, dlen);
		r[@"wap"] = l > header ? [NSData dataWithBytes:data + header length:l - header] : [NSData data];
	}
	if (cref >= 0 && ctot > 1 && cseq >= 1 && cseq <= ctot) {
		r[@"ref"] = @(cref);
		r[@"total"] = @(ctot);
		r[@"seq"] = @(cseq);
	}
	return r;
}

/* ---------------- iOS: BlastDoor's message, as Jesvi's rw_make ---------------- */
static id g_obj(id self, SEL _cmd) { return objc_getAssociatedObject(self, (const void *)_cmd); }
static long g_int(id self, SEL _cmd) { return [objc_getAssociatedObject(self, (const void *)_cmd) longValue]; }
static BOOL g_bool(id self, SEL _cmd) { return [objc_getAssociatedObject(self, (const void *)_cmd) boolValue]; }

static id
fake(const char *base, NSDictionary *values)
{
	Class sup = objc_getClass(base);
	if (!sup) {
		slog(@"no class %s", base);
		return nil;
	}
	char name[128];
	snprintf(name, sizeof(name), "HK_%s", base);
	Class sub = objc_getClass(name);
	if (!sub) {
		sub = objc_allocateClassPair(sup, name, 0);
		unsigned n = 0;
		Method *ms = class_copyMethodList(sup, &n);
		for (unsigned i = 0; i < n; i++) {
			SEL sel = method_getName(ms[i]);
			const char *t = method_getTypeEncoding(ms[i]);
			if (method_getNumberOfArguments(ms[i]) != 2 || !t || sel == @selector(init) || sel == @selector(description) ||
			    sel == sel_registerName("dealloc") || sel_getName(sel)[0] == '.') {
				continue;
			}
			IMP imp = t[0] == '@' ? (IMP)g_obj : t[0] == 'B' ? (IMP)g_bool : (t[0] == 'q' || t[0] == 'Q') ? (IMP)g_int : NULL;
			if (imp) {
				class_addMethod(sub, sel, imp, t);
			}
		}
		free(ms);
		objc_registerClassPair(sub);
	}
	id o = ((id (*)(Class, SEL))objc_msgSend)(sub, @selector(alloc));     /* (Swift wrappers: their -init traps) */
	for (NSString *k in values) {
		objc_setAssociatedObject(o, (const void *)NSSelectorFromString(k), values[k], OBJC_ASSOCIATION_RETAIN_NONATOMIC);
	}
	return o;
}

static id
sms_session(void)
{
	Class ac = objc_getClass("IMDAccountController");
	id c = ac ? ((id (*)(Class, SEL))objc_msgSend)(ac, sel_registerName("sharedAccountController")) : nil;
	return c ? ((id (*)(id, SEL, id))objc_msgSend)(c, sel_registerName("anySessionForServiceName:"), @"SMS") : nil;
}

static BOOL
deliver_to_messages(NSString *from, NSDate *date, NSString *text)
{
	id session = sms_session();
	SEL proc = sel_registerName("_processReceivedSMSMessage:storageContext:receivedViaRelay:serviceName:completionBlock:");
	if (!session || ![session respondsToSelector:proc]) {
		slog(@"no SMS session (or no receive entry point) in imagent yet");
		return NO;
	}
	id plain = fake("BlastDoorSMSCTPartPlain", @{ @"plainTextContentBody": text });
	id wrap = fake("BlastDoorSMSCTPartContentWrapper", @{ @"type": @0, @"plain": plain });
	id part = fake("BlastDoorSMSCTPart", @{ @"content": wrap, @"contentType": @"text/plain" });
	id msg = fake("BlastDoorSMSMessage", @{ @"GUID": [[NSUUID UUID] UUIDString], @"sender": from, @"date": date, @"items": @[ part ],
	    @"version": @"1", @"countryCode": @"us", @"recipients": @[], @"type": @0 });
	if (!msg) {
		return NO;
	}
	@try {
		((void (*)(id, SEL, id, id, BOOL, id, id))objc_msgSend)(session, proc, msg, nil, NO, @"SMS", ^(void) {
		});
	} @catch (NSException *e) {
		slog(@"the receive entry point threw %@", e.name);
		return NO;
	}
	slog(@"delivered a text (%lu characters) to Messages", (unsigned long)text.length);
	return YES;
}


/* ---------------- MMS (OMA MMS 1.2 encapsulation, WSP) ---------------- */
static NSString *const MmsDir = @"/var/mobile/Library/SMS/hakios-mms";
static NSString *const MMSC = @"http://mms.vtext.com/servlets/mms";
static dispatch_queue_t mms_q;

static BOOL
uintvar(const uint8_t *p, size_t len, size_t *o, size_t *out)
{
	size_t v = 0;
	for (int i = 0; i < 5 && *o < len; i++) {
		uint8_t b = p[(*o)++];
		v = v << 7 | (b & 0x7f);
		if (!(b & 0x80)) {
			*out = v;
			return YES;
		}
	}
	return NO;
}

static NSString *
mms_text(const uint8_t *p, size_t len, size_t *o)
{
	if (*o < len && p[*o] == 0x7f) {
		(*o)++;
	}
	size_t st = *o;
	while (*o < len && p[*o] != 0) {
		(*o)++;
	}
	NSString *t = [[NSString alloc] initWithBytes:p + st length:*o - st encoding:NSUTF8StringEncoding] ?:
	    [[NSString alloc] initWithBytes:p + st length:*o - st encoding:NSISOLatin1StringEncoding];
	if (*o < len) {
		(*o)++;
	}
	return t ?: @"";
}

/* a value's length when it is in the value-length form (or 0 with *o unmoved) */
static BOOL
value_length(const uint8_t *p, size_t len, size_t *o, size_t *vl)
{
	if (*o >= len) {
		return NO;
	}
	if (p[*o] < 0x1f) {
		*vl = p[(*o)++];
		return YES;
	}
	if (p[*o] == 0x1f) {
		(*o)++;
		return uintvar(p, len, o, vl);
	}
	return NO;
}

static void
skip_value(const uint8_t *p, size_t len, size_t *o)
{
	size_t vl;
	if (*o >= len) {
		return;
	}
	if (value_length(p, len, o, &vl)) {
		*o += vl;
	} else if (p[*o] >= 0x80) {
		(*o)++;
	} else {
		mms_text(p, len, o);
	}
}

static NSString *
encoded_string(const uint8_t *p, size_t len, size_t *o)
{
	size_t vl, st;
	if (value_length(p, len, o, &vl)) {
		st = *o;
		size_t k = *o;
		if (k < len && p[k] >= 0x80) {
			k++;            /* charset (short) */
		} else if (k < len && p[k] < 0x1f) {
			k += 1 + p[k];  /* charset (long) */
		}
		size_t e = MIN(st + vl, len);
		NSString *t = k < e ? [[NSString alloc] initWithBytes:p + k length:(e - k) - (p[e - 1] == 0 ? 1 : 0) encoding:NSUTF8StringEncoding] : @"";
		*o = e;
		return t ?: @"";
	}
	return mms_text(p, len, o);
}

static NSString *
media_name(uint8_t code)
{
	switch (code & 0x7f) {
	case 0x03: return @"text/plain";
	case 0x07: return @"text/x-vCard";
	case 0x1d: return @"image/gif";
	case 0x1e: return @"image/jpeg";
	case 0x1f: return @"image/tiff";
	case 0x20: return @"image/png";
	case 0x21: return @"image/vnd.wap.wbmp";
	case 0x23: return @"application/vnd.wap.multipart.mixed";
	case 0x33: return @"application/vnd.wap.multipart.related";
	case 0x3e: return @"application/vnd.wap.multipart.alternative";
	default: return @"application/octet-stream";
	}
}

/* a content-type value: the media type and its charset (106 utf-8 when not said) */
static NSString *
content_type(const uint8_t *p, size_t len, size_t *o, unsigned *charset)
{
	size_t vl;
	*charset = 106;
	if (*o >= len) {
		return @"";
	}
	if (p[*o] >= 0x80) {
		return media_name(p[(*o)++]);
	}
	if (!value_length(p, len, o, &vl)) {
		return mms_text(p, len, o);
	}
	size_t e = MIN(*o + vl, len);
	NSString *m = p[*o] >= 0x80 ? media_name(p[(*o)++]) : mms_text(p, e, o);
	while (*o < e) {
		uint8_t param = p[(*o)++];
		if (param == 0x81) {    /* charset */
			if (*o < e && p[*o] >= 0x80) {
				*charset = p[(*o)++] & 0x7f;
			} else if (*o < e && p[*o] < 0x1f) {
				unsigned n = p[(*o)++], v = 0;
				for (unsigned i = 0; i < n && *o < e; i++) {
					v = v << 8 | p[(*o)++];
				}
				*charset = v;
			}
		} else if (param >= 0x80) {
			skip_value(p, e, o);
		} else {
			(*o)--;
			mms_text(p, e, o);      /* (a textual parameter name and its value) */
			skip_value(p, e, o);
		}
	}
	*o = e;
	return m;
}

/* the PDU's headers up to (and with) the content type; the body's offset */
static NSDictionary *
mms_headers(NSData *d, size_t *body)
{
	const uint8_t *p = d.bytes;
	size_t len = d.length, o = 0;
	NSMutableDictionary *h = [NSMutableDictionary dictionary];
	while (o < len) {
		uint8_t f = p[o];
		if (f < 0x80) {         /* an application header: name and value as text */
			mms_text(p, len, &o);
			mms_text(p, len, &o);
			continue;
		}
		o++;
		switch (f & 0x7f) {
		case 0x0c: h[@"type"] = @(o < len ? p[o++] : 0); break;
		case 0x18: h[@"tid"] = mms_text(p, len, &o); break;
		case 0x03: h[@"location"] = mms_text(p, len, &o); break;
		case 0x12: h[@"status"] = @(o < len ? p[o++] : 0); break;       /* response-status */
		case 0x16: h[@"subject"] = encoded_string(p, len, &o); break;
		case 0x05: {
			size_t vl;
			if (value_length(p, len, &o, &vl)) {
				unsigned long long v = 0;
				for (size_t i = 0; i < vl && o < len; i++) {
					v = v << 8 | p[o++];
				}
				h[@"date"] = [NSDate dateWithTimeIntervalSince1970:(double)v];
			}
			break;
		}
		case 0x09: {            /* from: value-length, 0x80 then the address */
			size_t vl;
			if (value_length(p, len, &o, &vl)) {
				size_t e = MIN(o + vl, len);
				if (o < e && p[o] == 0x80) {
					o++;
					h[@"from"] = encoded_string(p, e, &o);
				}
				o = e;
			}
			break;
		}
		case 0x04: {
			unsigned cs;
			h[@"ctype"] = content_type(p, len, &o, &cs);
			*body = o;
			return h;
		}
		default:
			skip_value(p, len, &o);
			break;
		}
	}
	*body = len;
	return h;
}

/* "+15551234567/TYPE=PLMN" -> "+15551234567" */
static NSString *
plmn_number(NSString *a)
{
	NSRange r = [a rangeOfString:@"/TYPE="];
	return r.location == NSNotFound ? a : [a substringToIndex:r.location];
}

/* a multipart body: [{type, data, charset}] */
static NSArray *
mms_parts(NSData *d, size_t at)
{
	const uint8_t *p = d.bytes;
	size_t len = d.length, o = at, n = 0;
	NSMutableArray *parts = [NSMutableArray array];
	if (!uintvar(p, len, &o, &n)) {
		return parts;
	}
	for (size_t i = 0; i < n && o < len; i++) {
		size_t hl = 0, dl = 0;
		if (!uintvar(p, len, &o, &hl) || !uintvar(p, len, &o, &dl) || o + hl + dl > len) {
			break;
		}
		size_t ho = o;
		unsigned cs = 106;
		NSString *ct = content_type(p, o + hl, &ho, &cs);
		o += hl;
		[parts addObject:@{ @"type": ct.lowercaseString, @"data": [d subdataWithRange:NSMakeRange(o, dl)], @"charset": @(cs) }];
		o += dl;
	}
	return parts;
}

static NSData *
wait_file(NSString *base, int seconds, int *status)
{
	NSString *done = [base stringByAppendingString:@".done"], *body = [base stringByAppendingString:@".body"];
	for (int i = 0; i < seconds * 2; i++) {
		NSString *d = [NSString stringWithContentsOfFile:done encoding:NSUTF8StringEncoding error:nil];
		if (d.length) {
			*status = d.intValue;
			NSData *b = [NSData dataWithContentsOfFile:body];
			[[NSFileManager defaultManager] removeItemAtPath:done error:nil];
			[[NSFileManager defaultManager] removeItemAtPath:body error:nil];
			return b ?: [NSData data];
		}
		usleep(500000);
	}
	*status = -9;
	return nil;
}

static NSData *
mms_http(NSString *url, NSData *pdu, int *status)
{
	NSString *id = [[NSUUID UUID] UUIDString];
	NSString *base = [MmsDir stringByAppendingPathComponent:id];
	[[NSFileManager defaultManager] createDirectoryAtPath:MmsDir withIntermediateDirectories:YES attributes:nil error:nil];
	if (pdu) {
		[pdu writeToFile:[base stringByAppendingString:@".pdu"] atomically:YES];
	}
	NSString *req = [base stringByAppendingString:pdu ? @".post" : @".get"];
	NSString *tmp = [base stringByAppendingString:@".req-tmp"];
	[[url stringByAppendingString:@"\n"] writeToFile:tmp atomically:NO encoding:NSUTF8StringEncoding error:nil];
	rename(tmp.fileSystemRepresentation, req.fileSystemRepresentation);
	return wait_file(base, 150, status);
}

static NSMutableData *
pdu_start(uint8_t type, NSString *tid)
{
	NSMutableData *m = [NSMutableData data];
	uint8_t h[2] = { 0x8c, type };
	[m appendBytes:h length:2];
	uint8_t t = 0x98;
	[m appendBytes:&t length:1];
	[m appendData:[tid dataUsingEncoding:NSUTF8StringEncoding]];
	uint8_t z[3] = { 0, 0x8d, 0x92 };       /* version 1.2 */
	[m appendBytes:z length:3];
	return m;
}

static void
put_uintvar(NSMutableData *m, size_t v)
{
	uint8_t b[5];
	int n = 0;
	do {
		b[4 - n] = (uint8_t)(v & 0x7f) | (n ? 0x80 : 0);
		v >>= 7;
		n++;
	} while (v && n < 5);
	[m appendBytes:b + 5 - n length:(NSUInteger)n];
}

/* forward */
static BOOL deliver_mms(NSString *from, NSDate *date, NSString *text, NSArray *images);

/* an MMS notification (the WAP push's bytes): fetched, acknowledged, put in Messages */
static void
mms_notified(NSData *wap, NSString *pushSender, NSDate *pushDate)
{
	const uint8_t *p = wap.bytes;
	size_t len = wap.length, o = 2, hl = 0;
	if (len < 4 || p[1] != 0x06 || !uintvar(p, len, &o, &hl) || o + hl > len) {
		slog(@"MMS: a push of a layout not known (%lu bytes)", (unsigned long)len);
		return;
	}
	NSData *pdu = [wap subdataWithRange:NSMakeRange(o + hl, len - o - hl)];
	size_t b;
	NSDictionary *n = mms_headers(pdu, &b);
	if ([n[@"type"] intValue] != 0x82 || ![n[@"location"] length]) {
		slog(@"MMS: a push that is not a notification (type 0x%x)", [n[@"type"] intValue]);
		return;
	}
	NSString *loc = n[@"location"], *tid = n[@"tid"] ?: @"";
	{
		/* the download server's domain only (its last two labels), port given or not: never the path or ID */
		NSURL *u = [NSURL URLWithString:loc];
		NSArray *lab = [u.host componentsSeparatedByString:@"."];
		BOOL numeric = u.host.length && [[u.host stringByTrimmingCharactersInSet:[NSCharacterSet characterSetWithCharactersInString:@"0123456789."]] length] == 0;
		NSString *dom = numeric ? @"(a numeric address)" : lab.count >= 2 ? [[lab subarrayWithRange:NSMakeRange(lab.count - 2, 2)] componentsJoinedByString:@"."] : @"?";
		slog(@"MMS: notified; download server domain %@ (same host as the MMSC: %s), scheme %@, port %@; fetching", dom,
		    [u.host caseInsensitiveCompare:@"mms.vtext.com"] == NSOrderedSame ? "yes" : "no", u.scheme ?: @"?", u.port ?: @"default");
	}
	dispatch_async(mms_q, ^{
		int st = 0;
		NSData *conf = mms_http(loc, nil, &st);
		if (st != 200 || conf.length < 10) {
			slog(@"MMS: fetch failed (HTTP %d, %lu bytes); notification kept for a retry", st, (unsigned long)conf.length);
			{
				NSString *pd = [MmsDir stringByAppendingPathComponent:@"pending"];
				[[NSFileManager defaultManager] createDirectoryAtPath:pd withIntermediateDirectories:YES attributes:nil error:nil];
				[@{ @"wap": wap, @"sender": pushSender ?: @"", @"date": pushDate ?: [NSDate date] }
				    writeToFile:[pd stringByAppendingPathComponent:[[[NSUUID UUID] UUIDString] stringByAppendingString:@".plist"]] atomically:YES];
			}
			dispatch_async(dispatch_get_main_queue(), ^{
				deliver_mms(pushSender, pushDate, @"(a picture message could not be downloaded)", @[]);
			});
			return;
		}
		size_t bo;
		NSDictionary *h = mms_headers(conf, &bo);
		NSArray *parts = mms_parts(conf, bo);
		NSMutableString *text = [NSMutableString string];
		NSMutableArray *images = [NSMutableArray array];
		for (NSDictionary *pt in parts) {
			NSString *t = pt[@"type"];
			if ([t hasPrefix:@"text/plain"]) {
				unsigned cs = [pt[@"charset"] unsignedIntValue];
				NSString *s = [[NSString alloc] initWithData:pt[@"data"] encoding:(cs == 1000 || cs == 1015) ? NSUTF16BigEndianStringEncoding : NSUTF8StringEncoding];
				if (s.length) {
					[text appendString:s];
				}
			} else if ([t hasPrefix:@"image/"] || [t hasPrefix:@"video/"] || [t hasPrefix:@"audio/"]) {
				[images addObject:pt];
			}
		}
		if ([h[@"subject"] length] && !text.length) {
			[text appendString:h[@"subject"]];
		}
		NSString *from = h[@"from"] ? plmn_number(h[@"from"]) : pushSender;
		slog(@"MMS: fetched (%lu parts: %lu media, %lu characters)", (unsigned long)parts.count, (unsigned long)images.count, (unsigned long)text.length);
		/* m-notifyresp.ind: retrieved */
		NSMutableData *ack = pdu_start(0x83, tid);
		uint8_t s2[2] = { 0x95, 0x81 };
		[ack appendBytes:s2 length:2];
		int ast = 0;
		mms_http(MMSC, ack, &ast);
		slog(@"MMS: acknowledged (HTTP %d)", ast);
		dispatch_async(dispatch_get_main_queue(), ^{
			deliver_mms(from, h[@"date"] ?: pushDate, text, images);
		});
	});
}

/* JPEG of an image file, at most ~1 MB */
#import <ImageIO/ImageIO.h>
static NSData *
jpeg_of(NSString *path)
{
	NSError *re = nil;
	NSData *raw = [NSData dataWithContentsOfFile:path options:0 error:&re];
	if (!raw.length) {
		slog(@"send: the .%@ file could not be read (%@ %ld)", path.pathExtension.lowercaseString, re.domain, (long)re.code);
		return nil;
	}
	CGImageSourceRef src = CGImageSourceCreateWithData((__bridge CFDataRef)raw, NULL);
	if (!src || CGImageSourceGetCount(src) == 0) {
		slog(@"send: ImageIO could not decode the .%@ file (%lu bytes, status %d)", path.pathExtension.lowercaseString,
		    (unsigned long)raw.length, src ? (int)CGImageSourceGetStatus(src) : -99);
		if (src) {
			CFRelease(src);
		}
		return nil;
	}
	NSData *best = nil;
	int sizes[3] = { 1600, 1200, 800 };
	double quality[3] = { 0.75, 0.65, 0.55 };
	for (int i = 0; i < 3; i++) {
		NSDictionary *o = @{ (id)kCGImageSourceCreateThumbnailFromImageAlways: @YES, (id)kCGImageSourceThumbnailMaxPixelSize: @(sizes[i]),
			(id)kCGImageSourceCreateThumbnailWithTransform: @YES };
		CGImageRef img = CGImageSourceCreateThumbnailAtIndex(src, 0, (__bridge CFDictionaryRef)o);
		if (!img) {
			break;
		}
		NSMutableData *out = [NSMutableData data];
		CGImageDestinationRef dst = CGImageDestinationCreateWithData((__bridge CFMutableDataRef)out, CFSTR("public.jpeg"), 1, NULL);
		CGImageDestinationAddImage(dst, img, (__bridge CFDictionaryRef)@{ (id)kCGImageDestinationLossyCompressionQuality: @(quality[i]) });
		CGImageDestinationFinalize(dst);
		CFRelease(dst);
		CGImageRelease(img);
		best = out;
		if (out.length <= 1000 * 1000) {
			break;
		}
	}
	CFRelease(src);
	return best;
}

/* m-send.req: text and JPEGs to one number; YES when the MMSC said OK */
static BOOL
mms_send(NSString *to, NSString *text, NSArray<NSData *> *jpegs)
{
	NSString *tid = [NSString stringWithFormat:@"T%08x%08x", arc4random(), arc4random()];
	NSMutableData *m = pdu_start(0x80, tid);
	uint8_t from[3] = { 0x89, 0x01, 0x81 };    /* from: insert-address-token */
	[m appendBytes:from length:3];
	uint8_t toh = 0x97;
	[m appendBytes:&toh length:1];
	[m appendData:[[to stringByAppendingString:@"/TYPE=PLMN"] dataUsingEncoding:NSUTF8StringEncoding]];
	uint8_t ct[3] = { 0, 0x84, 0xa3 };          /* content type: multipart.mixed */
	[m appendBytes:ct length:3];
	NSUInteger count = jpegs.count + (text.length ? 1 : 0);
	put_uintvar(m, count);
	NSUInteger k = 0;
	for (NSData *j in jpegs) {
		NSMutableData *hd = [NSMutableData data];
		uint8_t t = 0x9e;                       /* image/jpeg */
		[hd appendBytes:&t length:1];
		uint8_t cl = 0x8e;                      /* content-location */
		[hd appendBytes:&cl length:1];
		[hd appendData:[[NSString stringWithFormat:@"image%lu.jpg", (unsigned long)k++] dataUsingEncoding:NSUTF8StringEncoding]];
		uint8_t z = 0;
		[hd appendBytes:&z length:1];
		put_uintvar(m, hd.length);
		put_uintvar(m, j.length);
		[m appendData:hd];
		[m appendData:j];
	}
	if (text.length) {
		NSData *td = [text dataUsingEncoding:NSUTF8StringEncoding];
		uint8_t hd[13] = { 0x03, 0x83, 0x81, 0xea, 0x8e, 't', 'e', 'x', 't', '.', 't', 'x', 't' };
		uint8_t z = 0;
		put_uintvar(m, sizeof(hd) + 1);
		put_uintvar(m, td.length);
		[m appendBytes:hd length:sizeof(hd)];
		[m appendBytes:&z length:1];
		[m appendData:td];
	}
	int st = 0;
	NSData *conf = mms_http(MMSC, m, &st);
	size_t bo;
	NSDictionary *h = conf.length ? mms_headers(conf, &bo) : nil;
	int rs = [h[@"status"] intValue];
	slog(@"MMS: sent %lu bytes: HTTP %d, response status 0x%x", (unsigned long)m.length, st, rs);
	return st == 200 && rs == 0x80;
}

static BOOL
deliver_mms(NSString *from, NSDate *date, NSString *text, NSArray *images)
{
	if (!images.count) {
		return deliver_to_messages(from, date, text.length ? text : @" ");
	}
	id session = sms_session();
	SEL proc = sel_registerName("_processReceivedSMSMessage:storageContext:receivedViaRelay:serviceName:completionBlock:");
	if (!session || ![session respondsToSelector:proc]) {
		return NO;
	}
	NSMutableArray *items = [NSMutableArray array];
	long atype = 2;         /* the content wrapper's attachment kind (plain 0, smil 1, attachment 2); a file overrides */
	NSString *ov = [NSString stringWithContentsOfFile:@"/var/mobile/Library/SMS/hakios-mms-attach-type" encoding:NSUTF8StringEncoding error:nil];
	if (ov.length) {
		atype = ov.integerValue;
	}
	NSUInteger k = 0;
	for (NSDictionary *im in images) {
		NSString *ext = [im[@"type"] containsString:@"png"] ? @"png" : [im[@"type"] containsString:@"gif"] ? @"gif" :
		    [im[@"type"] hasPrefix:@"video/"] ? @"mp4" : @"jpg";
		NSString *name = [NSString stringWithFormat:@"image%lu.%@", (unsigned long)k++, ext];
		id att = fake("BlastDoorSMSCTPartAttachment", @{ @"contentData": im[@"data"] });
		if (!att) {
			att = fake("_TtC9BlastDoor28BlastDoorSMSCTPartAttachment", @{ @"contentData": im[@"data"] });
		}
		id wrap = fake("BlastDoorSMSCTPartContentWrapper", @{ @"type": @(atype), @"attachment": att ?: [NSNull null] });
		[items addObject:fake("BlastDoorSMSCTPart", @{ @"content": wrap, @"contentType": im[@"type"], @"contentLocation": name, @"contentId": name })];
	}
	if (text.length) {
		id plain = fake("BlastDoorSMSCTPartPlain", @{ @"plainTextContentBody": text });
		id wrap = fake("BlastDoorSMSCTPartContentWrapper", @{ @"type": @0, @"plain": plain });
		[items addObject:fake("BlastDoorSMSCTPart", @{ @"content": wrap, @"contentType": @"text/plain" })];
	}
	id msg = fake("BlastDoorSMSMessage", @{ @"GUID": [[NSUUID UUID] UUIDString], @"sender": from ?: @"", @"date": date ?: [NSDate date],
	    @"items": items, @"version": @"1", @"countryCode": @"us", @"recipients": @[], @"type": @0,
	    @"contentType": @"application/vnd.wap.multipart.mixed" });
	@try {
		((void (*)(id, SEL, id, id, BOOL, id, id))objc_msgSend)(session, proc, msg, nil, NO, @"SMS", ^(void) {
		});
	} @catch (NSException *e) {
		slog(@"MMS: the receive entry point threw %@", e.name);
		return NO;
	}
	slog(@"MMS: delivered to Messages (%lu media, %lu characters)", (unsigned long)images.count, (unsigned long)text.length);
	return YES;
}

/* ---------------- in: kernel -> disk -> Messages ---------------- */
static NSData *
from_hex(NSString *h)
{
	NSMutableData *d = [NSMutableData dataWithCapacity:h.length / 2];
	for (NSUInteger i = 0; i + 1 < h.length; i += 2) {
		unsigned v = 0;
		sscanf([[h substringWithRange:NSMakeRange(i, 2)] UTF8String], "%2x", &v);
		uint8_t b = (uint8_t)v;
		[d appendBytes:&b length:1];
	}
	return d;
}

static void
take_from_kernel(void)
{
	for (int round = 0; round < 16; round++) {
		char buf[700] = { 0 };
		size_t len = sizeof(buf) - 1;
		if (sysctlbyname("kern.hakios.modem_sms_in", buf, &len, NULL, 0) != 0 || buf[0] == 0) {
			return;
		}
		unsigned seq = 0;
		char hex[600] = { 0 };
		if (sscanf(buf, "%u %599s", &seq, hex) != 2) {
			return;
		}
		NSString *path = [InDir stringByAppendingFormat:@"/%.0f-%u.sms", [[NSDate date] timeIntervalSince1970] * 1000, seq];
		NSString *tmp = [path stringByAppendingString:@".tmp"];
		int fd = open(tmp.fileSystemRepresentation, O_WRONLY | O_CREAT | O_TRUNC, 0600);
		if (fd < 0) {
			slog(@"cannot keep a received text (errno %d): left in the kernel", errno);
			return;
		}
		write(fd, hex, strlen(hex));
		fsync(fd);
		close(fd);
		rename(tmp.fileSystemRepresentation, path.fileSystemRepresentation);
		memset(hex, 0, sizeof(hex));
		memset(buf, 0, sizeof(buf));
		int s = (int)seq;
		if (sysctlbyname("kern.hakios.modem_sms_pop", NULL, NULL, &s, sizeof(s)) != 0) {
			slog(@"pop %u: errno %d", seq, errno);
			return;
		}
		slog(@"a received text kept (seq %u)", seq);
	}
}

static void
process_inbox(void)
{
	NSFileManager *fm = [NSFileManager defaultManager];
	/* (12-22) kept MMS notifications fetched again when ~/Library/SMS/hakios-mms/retry appears */
	if ([fm fileExistsAtPath:[MmsDir stringByAppendingPathComponent:@"retry"]]) {
		[fm removeItemAtPath:[MmsDir stringByAppendingPathComponent:@"retry"] error:nil];
		NSString *pd = [MmsDir stringByAppendingPathComponent:@"pending"];
		for (NSString *f in [fm contentsOfDirectoryAtPath:pd error:nil]) {
			NSString *fp = [pd stringByAppendingPathComponent:f];
			NSDictionary *d = [NSDictionary dictionaryWithContentsOfFile:fp];
			[fm removeItemAtPath:fp error:nil];
			if ([d[@"wap"] isKindOfClass:[NSData class]]) {
				slog(@"MMS: retrying a kept notification");
				mms_notified(d[@"wap"], d[@"sender"], d[@"date"]);
			}
		}
	}
	NSArray *names = [[fm contentsOfDirectoryAtPath:InDir error:nil] sortedArrayUsingSelector:@selector(compare:)];
	NSMutableDictionary<NSString *, NSMutableDictionary *> *groups = [NSMutableDictionary dictionary];
	for (NSString *name in names) {
		if (![name hasSuffix:@".sms"]) {
			continue;
		}
		NSString *path = [InDir stringByAppendingPathComponent:name];
		NSString *hex = [NSString stringWithContentsOfFile:path encoding:NSUTF8StringEncoding error:nil];
		NSData *raw = from_hex(hex ?: @"");
		const uint8_t *b = raw.bytes;
		NSDictionary *m = (raw.length > 1 && b[0] <= 12 && raw.length > 1u + b[0]) ? deliver_decode(b + 1 + b[0], raw.length - 1 - b[0]) : nil;
		if (!m) {
			slog(@"a received message could not be read: kept as %@.bad", name);
			[fm moveItemAtPath:path toPath:[path stringByAppendingString:@".bad"] error:nil];
			continue;
		}
		if (!m[@"ref"] && m[@"wap"]) {
			[fm removeItemAtPath:path error:nil];
			mms_notified(m[@"wap"], m[@"sender"], m[@"date"]);
			continue;
		}
		if (!m[@"ref"]) {
			if (deliver_to_messages(m[@"sender"], m[@"date"], m[@"text"])) {
				[fm removeItemAtPath:path error:nil];
			}
			continue;
		}
		NSString *key = [NSString stringWithFormat:@"%@/%@/%@", m[@"sender"], m[@"ref"], m[@"total"]];
		NSMutableDictionary *g = groups[key] ?: (groups[key] = [NSMutableDictionary dictionary]);
		g[m[@"seq"]] = @{ @"m": m, @"path": path };
	}
	for (NSString *key in groups) {
		NSMutableDictionary *g = groups[key];
		NSDictionary *any = g.allValues.firstObject[@"m"];
		int total = [any[@"total"] intValue];
		NSMutableString *text = [NSMutableString string];
		BOOL complete = YES;
		NSDate *date = nil, *oldest = [NSDate date];
		for (int i = 1; i <= total; i++) {
			NSDictionary *e = g[@(i)];
			if (!e) {
				complete = NO;
				break;
			}
			[text appendString:e[@"m"][@"text"]];
			if (i == 1) {
				date = e[@"m"][@"date"];
			}
		}
		for (NSDictionary *e in g.allValues) {
			NSDictionary *at = [fm attributesOfItemAtPath:e[@"path"] error:nil];
			if (at.fileModificationDate && [at.fileModificationDate compare:oldest] == NSOrderedAscending) {
				oldest = at.fileModificationDate;
			}
		}
		if (!complete && -[oldest timeIntervalSinceNow] < 600) {
			continue;               /* (the rest may still come: up to 10 minutes) */
		}
		if (!complete) {
			NSMutableString *t = [NSMutableString string];
			for (NSNumber *k in [g.allKeys sortedArrayUsingSelector:@selector(compare:)]) {
				[t appendString:g[k][@"m"][@"text"]];
			}
			text = [[t stringByAppendingString:@" (part of this text never came)"] mutableCopy];
			date = any[@"date"];
		}
		if (any[@"wap"]) {
			if (!complete) {
				for (NSDictionary *e in g.allValues) {
					[fm removeItemAtPath:e[@"path"] error:nil];
				}
				slog(@"MMS: a notification never came whole: dropped");
				continue;
			}
			NSMutableData *w = [NSMutableData data];
			for (int i = 1; i <= total; i++) {
				[w appendData:g[@(i)][@"m"][@"wap"] ?: [NSData data]];
			}
			for (NSDictionary *e in g.allValues) {
				[fm removeItemAtPath:e[@"path"] error:nil];
			}
			mms_notified(w, any[@"sender"], any[@"date"]);
			continue;
		}
		if (deliver_to_messages(any[@"sender"], date ?: [NSDate date], text)) {
			for (NSDictionary *e in g.allValues) {
				[fm removeItemAtPath:e[@"path"] error:nil];
			}
		}
	}
}

/* ---------------- out: Messages -> kernel ---------------- */
static int
kernel_send_one(NSData *pdu)
{
	NSMutableString *h = [NSMutableString stringWithCapacity:pdu.length * 2];
	const uint8_t *b = pdu.bytes;
	for (NSUInteger i = 0; i < pdu.length; i++) {
		[h appendFormat:@"%02x", b[i]];
	}
	const char *s = h.UTF8String;
	for (int busy = 0; sysctlbyname("kern.hakios.modem_sms_send", NULL, NULL, (void *)s, strlen(s) + 1) != 0; busy++) {
		if (errno != EBUSY || busy > 90) {
			return -1;
		}
		sleep(1);
	}
	unsigned seq0 = 0, st = 1, cause = 0;
	for (int i = 0; i < 950; i++) {             /* (up to 95 s: the modem's own answer can take long) */
		char buf[64] = { 0 };
		size_t len = sizeof(buf) - 1;
		usleep(100000);
		if (sysctlbyname("kern.hakios.modem_sms_send", buf, &len, NULL, 0) != 0) {
			continue;
		}
		sscanf(buf, "%u %u %u", &seq0, &st, &cause);
		if (st == 2) {
			return 0;
		}
		if (st == 3) {
			slog(@"the network refused a part (cause %u)", cause);
			return -1;
		}
	}
	slog(@"no answer for a part in 95 s");
	return -1;
}

static void (*orig_send)(id, SEL, id, id, unsigned char, id);
static dispatch_queue_t send_q;

static NSString *
item_text(id item)
{
	id body = [item respondsToSelector:sel_registerName("body")] ? ((id (*)(id, SEL))objc_msgSend)(item, sel_registerName("body")) : nil;
	NSString *t = [body respondsToSelector:@selector(string)] ? [body string] : nil;
	if (!t.length && [item respondsToSelector:sel_registerName("plainBody")]) {
		t = ((id (*)(id, SEL))objc_msgSend)(item, sel_registerName("plainBody"));
	}
	/* (an attachment's placeholder character dropped) */
	return [t stringByReplacingOccurrencesOfString:@"\uFFFC" withString:@""];
}

static void
h_send(id self, SEL _cmd, id item, id chat, unsigned char style, id account)
{
	if (![NSStringFromClass([self class]) isEqualToString:@"SMSServiceSession"]) {
		orig_send(self, _cmd, item, chat, style, account);
		return;
	}
	NSString *chatID = [chat isKindOfClass:[NSString class]] ? chat :
	    ([chat respondsToSelector:sel_registerName("chatIdentifier")] ? ((id (*)(id, SEL))objc_msgSend)(chat, sel_registerName("chatIdentifier")) : nil);
	NSString *guid = [item respondsToSelector:sel_registerName("guid")] ? ((id (*)(id, SEL))objc_msgSend)(item, sel_registerName("guid")) : nil;
	NSString *text = item_text(item);
	NSString *to = normal_number(chatID ?: @"");
	/* pictures: the item's file transfers -> an MMS */
	NSMutableArray *files = [NSMutableArray array];
	NSArray *tg = [item respondsToSelector:sel_registerName("fileTransferGUIDs")] ? ((id (*)(id, SEL))objc_msgSend)(item, sel_registerName("fileTransferGUIDs")) : nil;
	Class ftc = objc_getClass("IMDFileTransferCenter");
	id center = ftc ? ((id (*)(Class, SEL))objc_msgSend)(ftc, sel_registerName("sharedInstance")) : nil;
	for (NSString *g in tg) {
		id t = center ? ((id (*)(id, SEL, id))objc_msgSend)(center, sel_registerName("transferForGUID:"), g) : nil;
		NSString *lp = nil;
		const char *sels[] = { "localPath", "localURL", "temporaryHighQualityLocalURL", "originalLocalURL", "_localPath" };
		for (int k = 0; k < 5 && !lp.length; k++) {
			SEL sl = sel_registerName(sels[k]);
			if (![t respondsToSelector:sl]) {
				continue;
			}
			id v = ((id (*)(id, SEL))objc_msgSend)(t, sl);
			lp = [v isKindOfClass:[NSURL class]] ? [v path] : [v isKindOfClass:[NSString class]] ? v : nil;
		}
		lp = [lp stringByExpandingTildeInPath];
		BOOL ex = lp.length && [[NSFileManager defaultManager] fileExistsAtPath:lp];
		slog(@"send: attachment: transfer %s (%@), path %s, file %s, type .%@", t ? "found" : "missing", t ? NSStringFromClass([t class]) : @"-",
		    lp.length ? "given" : "none", ex ? "there" : "not there", lp.pathExtension.lowercaseString ?: @"");
		if (ex) {
			[files addObject:lp];
		}
	}
	if (tg.count && !files.count) {
		slog(@"send: %lu attachment(s), center %s, no file found", (unsigned long)tg.count, center ? "there" : "missing");
	}
	if (style == 45 && guid && to && files.count) {
		slog(@"send: an MMS with %lu file(s), %lu characters", (unsigned long)files.count, (unsigned long)text.length);
		dispatch_async(mms_q, ^{
			NSMutableArray *jp = [NSMutableArray array];
			/* (12-22) Messages hands the transfer over while its file is still being written: wait for it to fill */
			for (NSString *f in files) {
				unsigned long long sz = 0, last = 0;
				for (int w = 0; w < 40; w++) {
					sz = [[[NSFileManager defaultManager] attributesOfItemAtPath:f error:nil] fileSize];
					if (sz > 0 && sz == last) {
						break;
					}
					last = sz;
					usleep(500000);
				}
				slog(@"send: the file has %llu bytes", sz);
			}
			for (NSString *f in files) {
				NSData *j = jpeg_of(f);
				if (j) {
					[jp addObject:j];
				}
			}
			BOOL ok = jp.count > 0 && mms_send(to, text, jp);
			if (!jp.count) {
				slog(@"send: no picture could be made a JPEG");
			}
			dispatch_async(dispatch_get_main_queue(), ^{
				if (ok) {
					id when = [item respondsToSelector:sel_registerName("time")] ? ((id (*)(id, SEL))objc_msgSend)(item, sel_registerName("time")) : nil;
					((void (*)(id, SEL, id, id, unsigned char, id, id))objc_msgSend)(self,
					    sel_registerName("didSendMessage:forChat:style:account:forceDate:"), item, chatID, style, account, when);
				} else {
					((void (*)(id, SEL, unsigned int, id, BOOL, id))objc_msgSend)(self,
					    sel_registerName("didReceiveError:forMessageID:forceError:account:"), 4, guid, YES, account);
				}
				slog(@"send: MMS %s", ok ? "sent" : "failed (Not Delivered)");
			});
		});
		return;
	}
	if (style != 45 || !guid || !text.length || !to) {      /* (45 '-': a one-to-one chat) */
		slog(@"send: not a plain one-to-one text (style %u, text %d, number %d): left to iOS", style, text.length > 0, to != nil);
		orig_send(self, _cmd, item, chat, style, account);
		return;
	}
	NSArray *pdus = submit_pdus(to, text);
	slog(@"send: %lu characters in %lu part(s)", (unsigned long)text.length, (unsigned long)pdus.count);
	dispatch_async(send_q, ^{
		BOOL ok = pdus.count > 0;
		for (NSData *p in pdus) {
			if (!ok || kernel_send_one(p) != 0) {
				ok = NO;
				break;
			}
		}
		dispatch_async(dispatch_get_main_queue(), ^{
			if (ok) {
				id when = [item respondsToSelector:sel_registerName("time")] ? ((id (*)(id, SEL))objc_msgSend)(item, sel_registerName("time")) : nil;
				((void (*)(id, SEL, id, id, unsigned char, id, id))objc_msgSend)(self,
				    sel_registerName("didSendMessage:forChat:style:account:forceDate:"), item, chatID, style, account, when);
				slog(@"send: sent");
			} else {
				((void (*)(id, SEL, unsigned int, id, BOOL, id))objc_msgSend)(self,
				    sel_registerName("didReceiveError:forMessageID:forceError:account:"), 4, guid, YES, account);
				slog(@"send: failed (Not Delivered)");
			}
		});
	});
}

/* ---------------- start ---------------- */
static void
tick(void *ctx)
{
	(void)ctx;
	@autoreleasepool {
		@try {
			take_from_kernel();
			process_inbox();
		} @catch (NSException *e) {
			slog(@"tick threw %@", e.name);
		}
	}
	dispatch_after_f(dispatch_time(DISPATCH_TIME_NOW, NSEC_PER_SEC), dispatch_get_main_queue(), NULL, tick);
}

static void
install(void *ctx)
{
	(void)ctx;
	Class c = objc_getClass("IMDTelephonyServiceSession");
	Method m = c ? class_getInstanceMethod(c, sel_registerName("sendMessage:toChat:style:account:")) : NULL;
	if (!m) {
		slog(@"IMDTelephonyServiceSession not there yet; again in 5 s");
		dispatch_after_f(dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC), dispatch_get_main_queue(), NULL, install);
		return;
	}
	if (!orig_send) {
		orig_send = (void (*)(id, SEL, id, id, unsigned char, id))method_setImplementation(m, (IMP)h_send);
	}
	slog(@"send hook installed; SMS session %s", sms_session() ? "there" : "not yet");
	tick(NULL);
}

__attribute__((constructor))
static void
init_bridge(void)
{
	if (strcmp(getprogname(), "imagent")) {
		return;
	}
	[[NSFileManager defaultManager] createDirectoryAtPath:InDir withIntermediateDirectories:YES attributes:nil error:nil];
	send_q = dispatch_queue_create("hakios.sms.send", DISPATCH_QUEUE_SERIAL);
	mms_q = dispatch_queue_create("hakios.mms", DISPATCH_QUEUE_SERIAL);
	slog(@"libhakios-sms in imagent (pid %d)", getpid());
	keep_alive = os_transaction_create("com.hakios.sms: texts arrive while Messages is closed");   /* (imagent stays up) */
	dispatch_after_f(dispatch_time(DISPATCH_TIME_NOW, 3 * NSEC_PER_SEC), dispatch_get_main_queue(), NULL, install);
}
