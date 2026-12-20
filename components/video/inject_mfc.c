/*
 * H.264 encoding by the Tensor G4's own encoder (/dev/hakios-mfc, drivers/board/zuma_mfc.c), in the processes that run
 * VideoToolbox's sessions. Apple's software encoder (H264SW.videocodec) stays the encoder VideoToolbox knows: its
 * properties, its sessions and everything this file does not take are its own. Only the pictures go to the hardware, by
 * four entries of its function tables: StartSession, EncodeFrame, CompleteFrames and Invalidate.
 *
 * The pictures keep the screen's own colours (Display P3), which the video says: the recorder asks for BT.709, and
 * VideoToolbox then converted each picture in software, 19 ms of processor time (my_encode_frame).
 *
 * A picture that is not NV12, or a phone without the driver: Apple's encoder does it as before.
 *
 * The addresses are iOS 27.2 (24B119), iPhone12,1's shared cache; each entry is compared with what it must hold first.
 */
#include <CoreFoundation/CoreFoundation.h>
#include <CoreMedia/CoreMedia.h>
#include <CoreVideo/CoreVideo.h>
#include <dispatch/dispatch.h>
#include <dlfcn.h>
#include <libkern/OSCacheControl.h>
#include <errno.h>
#include <fcntl.h>
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <os/lock.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

struct mfc_session {
	uint32_t width, height, bitrate, gop, full_range, primaries, transfer, matrix, session, header_size;
	uint8_t header[256];
};
struct mfc_frame {
	uint32_t session, force_key, delta, stride[2], size;
	uint64_t plane[2], out;
	uint32_t out_size, type;
};
#define MFC_OPEN        _IOWR('M', 10, struct mfc_session)
#define MFC_FRAME       _IOWR('M', 11, struct mfc_frame)
#define MFC_CLOSE       _IOW('M', 12, uint32_t)

#define ANCHOR          0x18edc3074ull          /* VTVideoEncoderGetClassID, to learn the cache's slide */
enum { START, ENCODE, COMPLETE, INVALIDATE, COPY_PROPERTY, ENTRIES };
static const struct { uint64_t at, holds; } entry[ENTRIES] = {
	{ 0x26d5aba48, 0x24669efec }, { 0x26d5aba50, 0x24669f360 }, { 0x26d5aba58, 0x24669e9c8 },
	{ 0x26d5abb08, 0x24669c4bc }, { 0x26d5abb20, 0x24669c644 },
};
static void *original[ENTRIES];

typedef OSStatus (*start_fn)(CFTypeRef, void *, CMVideoDimensions);
typedef OSStatus (*encode_fn)(CFTypeRef, void *, CVPixelBufferRef, const CMTime *, const CMTime *, CFDictionaryRef, uint32_t *);
typedef OSStatus (*complete_fn)(CFTypeRef, const CMTime *);
typedef OSStatus (*invalidate_fn)(CFTypeRef);
typedef OSStatus (*copy_property_fn)(CFTypeRef, CFStringRef, CFAllocatorRef, void *);
static OSStatus (*emit)(void *session, void *frame, OSStatus status, uint32_t flags, CMSampleBufferRef sample);

#define OUT_BYTES       0x200000u
struct encoder {
	CFTypeRef object;
	void *session;
	int fd;                                 /* -1: not asked yet; -2: Apple's encoder does this session */
	uint32_t handle;
	OSType format;
	size_t width, height;
	CMVideoFormatDescriptionRef description;
	dispatch_queue_t queue;                 /* one picture after the other, beside whoever draws them */
	dispatch_semaphore_t room;
	uint8_t *out;
	CMTime last;
	uint64_t frames, bytes, ticks;
};
static struct encoder *all[8];
static os_unfair_lock lock = OS_UNFAIR_LOCK_INIT;

static void
say(const char *format, ...)
{
	char text[256];
	va_list arguments;
	int fd = open("/dev/console", O_WRONLY | O_NOCTTY);

	if (fd < 0) {
		return;
	}
	va_start(arguments, format);
	vsnprintf(text, sizeof(text), format, arguments);
	va_end(arguments);
	dprintf(fd, "hakios: %s[%d]: mfc: %s\n", getprogname(), getpid(), text);
	close(fd);
}

static struct encoder *
find(CFTypeRef object, bool take)
{
	struct encoder *e = NULL;

	os_unfair_lock_lock(&lock);
	for (int i = 0; i < 8; i++) {
		if (all[i] != NULL && all[i]->object == object) {
			e = all[i];
			if (take) {
				all[i] = NULL;
			}
			break;
		}
	}
	os_unfair_lock_unlock(&lock);
	return e;
}

static double
number(CFTypeRef object, const char *name, double otherwise)
{
	CFStringRef key = CFStringCreateWithCString(NULL, name, kCFStringEncodingUTF8);
	CFTypeRef value = NULL;
	double result = otherwise;

	if (((copy_property_fn)original[COPY_PROPERTY])(object, key, NULL, &value) == 0 && value != NULL) {
		double n;
		if (CFGetTypeID(value) == CFNumberGetTypeID() && CFNumberGetValue(value, kCFNumberDoubleType, &n) && n > 0) {
			result = n;
		}
		CFRelease(value);
	}
	CFRelease(key);
	return result;
}

static uint32_t
colour(CVPixelBufferRef picture, CFStringRef key, int (*code)(CFStringRef), uint32_t otherwise)
{
	CFTypeRef value = CVBufferCopyAttachment(picture, key, NULL);
	int n = value != NULL && CFGetTypeID(value) == CFStringGetTypeID() ? code(value) : 2;

	if (value != NULL) {
		CFRelease(value);
	}
	return n > 0 && n < 256 && n != 2 /* not known */ ? (uint32_t)n : otherwise;
}

static bool
open_hardware(struct encoder *e, CVPixelBufferRef picture)
{
	struct mfc_session s = { 0 };
	const uint8_t *set[2] = { NULL, NULL };
	size_t size[2] = { 0, 0 }, sets = 0;

	e->format = CVPixelBufferGetPixelFormatType(picture);
	e->width = CVPixelBufferGetWidth(picture);
	e->height = CVPixelBufferGetHeight(picture);
	if (e->format != kCVPixelFormatType_420YpCbCr8BiPlanarFullRange &&
	    e->format != kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange) {
		say("pictures of format 0x%x: Apple's encoder", (unsigned)e->format);
		return false;
	}
	e->fd = open("/dev/hakios-mfc", O_RDWR | O_CLOEXEC);
	if (e->fd < 0) {
		say("/dev/hakios-mfc: %s", strerror(errno));
		return false;
	}
	s.width = (uint32_t)e->width;
	s.height = (uint32_t)e->height;
	s.full_range = e->format == kCVPixelFormatType_420YpCbCr8BiPlanarFullRange;
	s.primaries = colour(picture, kCVImageBufferColorPrimariesKey, CVColorPrimariesGetIntegerCodePointForString, 1);
	s.transfer = colour(picture, kCVImageBufferTransferFunctionKey, CVTransferFunctionGetIntegerCodePointForString, 1);
	s.matrix = colour(picture, kCVImageBufferYCbCrMatrixKey, CVYCbCrMatrixGetIntegerCodePointForString, 1);
	/* what was asked for is meant for Apple's encoder and its B pictures: at least 0.09 bits a pixel at 60 a second */
	double asked = number(e->object, "AverageBitRate", 0), least = (double)e->width * e->height * 60 * 0.09;
	s.bitrate = (uint32_t)(asked > least ? asked : least);
	if (s.bitrate > 80000000) {
		s.bitrate = 80000000;
	}
	double gop = number(e->object, "MaxKeyFrameInterval", 120);
	s.gop = gop >= 1 && gop <= 240 ? (uint32_t)gop : 120;
	if (ioctl(e->fd, MFC_OPEN, &s) != 0) {
		say("%zux%zu: %s", e->width, e->height, strerror(errno));
		close(e->fd);
		return false;
	}
	e->handle = s.session;
	for (uint32_t i = 0; i + 3 < s.header_size && sets < 2; i++) {
		if (s.header[i] == 0 && s.header[i + 1] == 0 && s.header[i + 2] == 1) {
			uint32_t end = i + 3;
			while (end < s.header_size && !(end + 2 < s.header_size && s.header[end] == 0 &&
			    s.header[end + 1] == 0 && s.header[end + 2] <= 1)) {
				end++;
			}
			set[sets] = s.header + i + 3;
			size[sets++] = end - (i + 3);
			i = end - 1;
		}
	}
	e->out = malloc(OUT_BYTES);
	OSStatus status = sets == 2 && e->out != NULL ?
	    CMVideoFormatDescriptionCreateFromH264ParameterSets(NULL, 2, set, size, 4, &e->description) : -1;
	if (status != 0) {
		say("its header (%u bytes, %zu sets): %d", s.header_size, sets, (int)status);
		ioctl(e->fd, MFC_CLOSE, &e->handle);
		close(e->fd);
		return false;
	}
	e->queue = dispatch_queue_create("hakios.mfc", dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL,
	    QOS_CLASS_USER_INTERACTIVE, 0));
	e->room = dispatch_semaphore_create(3);
	e->last = kCMTimeInvalid;
	say("%zux%zu in hardware, %u kb/s (asked %.0f), a key picture every %u, colours %u/%u/%u", e->width, e->height,
	    s.bitrate / 1000, asked / 1000, s.gop, s.primaries, s.transfer, s.matrix);
	return true;
}

/* the encoder's start codes to lengths; the parameter sets live in the format description */
static CMSampleBufferRef
sample(struct encoder *e, uint32_t size, CMTime time, CMTime duration)
{
	uint8_t *data = malloc(size + 64);
	size_t used = 0;
	bool key = false;
	CMBlockBufferRef block = NULL;
	CMSampleBufferRef result = NULL;

	for (uint32_t i = 0; data != NULL && i + 3 < size;) {
		if (e->out[i] != 0 || e->out[i + 1] != 0 || e->out[i + 2] != 1) {
			i++;
			continue;
		}
		uint32_t from = i + 3, end = size;
		for (const uint8_t *p = e->out + from; (p = memchr(p, 1, (size_t)(e->out + size - p))) != NULL; p++) {
			if (p >= e->out + from + 2 && p[-1] == 0 && p[-2] == 0) {
				end = (uint32_t)(p - 2 - e->out);
				break;
			}
		}
		uint32_t last = end;
		while (end != size && last > from && e->out[last - 1] == 0) {
			last--;
		}
		uint8_t kind = e->out[from] & 0x1f;
		uint32_t length = last - from;
		if (kind != 7 && kind != 8 && kind != 9 && length > 0 && used + 4 + length <= size + 64) {
			uint32_t big = __builtin_bswap32(length);
			memcpy(data + used, &big, 4);
			memcpy(data + used + 4, e->out + from, length);
			used += 4 + length;
			key |= kind == 5;
		}
		i = end;
	}
	if (used == 0 || CMBlockBufferCreateWithMemoryBlock(NULL, data, used, kCFAllocatorMalloc, NULL, 0, used, 0, &block) != 0) {
		free(data);
		return NULL;
	}
	CMSampleTimingInfo timing = { duration, time, kCMTimeInvalid };
	if (CMSampleBufferCreate(NULL, block, true, NULL, NULL, e->description, 1, 1, &timing, 1, &used, &result) == 0 && !key) {
		CFArrayRef list = CMSampleBufferGetSampleAttachmentsArray(result, true);
		if (list != NULL && CFArrayGetCount(list) > 0) {
			CFMutableDictionaryRef one = (CFMutableDictionaryRef)CFArrayGetValueAtIndex(list, 0);
			CFDictionarySetValue(one, kCMSampleAttachmentKey_NotSync, kCFBooleanTrue);
			CFDictionarySetValue(one, kCMSampleAttachmentKey_DependsOnOthers, kCFBooleanTrue);
		}
	}
	CFRelease(block);
	return result;
}

static void
encode_one(struct encoder *e, void *frame, CVPixelBufferRef picture, CMTime time, CMTime duration, bool key)
{
	uint64_t from = mach_absolute_time();
	struct mfc_frame f = { .session = e->handle, .force_key = key, .delta = 167, .out = (uint64_t)e->out, .out_size = OUT_BYTES };
	CMSampleBufferRef result = NULL;
	int error = -1;

	if (CMTIME_IS_NUMERIC(e->last) && CMTIME_IS_NUMERIC(time)) {
		double step = CMTimeGetSeconds(CMTimeSubtract(time, e->last)) * 10000;
		f.delta = step < 40 ? 40 : step > 5000 ? 5000 : (uint32_t)step;
	}
	e->last = time;
	if (CVPixelBufferGetWidth(picture) == e->width && CVPixelBufferGetHeight(picture) == e->height &&
	    CVPixelBufferLockBaseAddress(picture, kCVPixelBufferLock_ReadOnly) == 0) {
		for (int i = 0; i < 2; i++) {
			f.plane[i] = (uint64_t)CVPixelBufferGetBaseAddressOfPlane(picture, i);
			f.stride[i] = (uint32_t)CVPixelBufferGetBytesPerRowOfPlane(picture, i);
		}
		error = ioctl(e->fd, MFC_FRAME, &f) == 0 ? 0 : errno;
		CVPixelBufferUnlockBaseAddress(picture, kCVPixelBufferLock_ReadOnly);
	}
	if (error == 0) {
		result = sample(e, f.size, time, duration);
	}
	if (result == NULL) {
		say("picture %llu: error %d, %u bytes", e->frames, error, f.size);
	}
	emit(e->session, frame, 0, result != NULL ? 0 : 2 /* dropped */, result);
	if (result != NULL) {
		CFRelease(result);
	}
	e->frames++;
	e->bytes += f.size;
	e->ticks += mach_absolute_time() - from;
}

/*
 * VTCompressionSessionEncodeFrame: a session's first picture tells the session its colours, so that there is nothing to
 * convert. Only for SDR pictures in a colour space that H.264 can name.
 */
typedef OSStatus (*encode_frame_fn)(CFTypeRef, CVImageBufferRef, CMTime, CMTime, CFDictionaryRef, void *, uint32_t *);
typedef OSStatus (*set_property_fn)(CFTypeRef, CFStringRef, CFTypeRef);
static encode_frame_fn next_encode_frame;
static set_property_fn set_property;
static void *volatile coloured;

static OSStatus
my_encode_frame(CFTypeRef session, CVImageBufferRef picture, CMTime time, CMTime duration, CFDictionaryRef options,
    void *context, uint32_t *flags)
{
	if (coloured != session && picture != NULL && CFGetTypeID(picture) == CVPixelBufferGetTypeID()) {
		uint32_t primaries = colour(picture, kCVImageBufferColorPrimariesKey, CVColorPrimariesGetIntegerCodePointForString, 0);
		uint32_t transfer = colour(picture, kCVImageBufferTransferFunctionKey, CVTransferFunctionGetIntegerCodePointForString, 0);
		int status[2] = { 0, 0 };

		coloured = (void *)session;
		if ((primaries == 1 || primaries == 12) && (transfer == 1 || transfer == 13)) {
			CFTypeRef p = CVBufferCopyAttachment(picture, kCVImageBufferColorPrimariesKey, NULL);
			CFTypeRef t = CVBufferCopyAttachment(picture, kCVImageBufferTransferFunctionKey, NULL);
			status[0] = set_property(session, CFSTR("ColorPrimaries"), p);
			status[1] = set_property(session, CFSTR("TransferFunction"), t);
			CFRelease(p);
			CFRelease(t);
		}
		OSType format = CVPixelBufferGetPixelFormatType(picture);
		say("a session's pictures: %zux%zu 0x%x, primaries %u, transfer %u (%d, %d)", CVPixelBufferGetWidth(picture),
		    CVPixelBufferGetHeight(picture), (unsigned)format, primaries, transfer, status[0], status[1]);
	}
	return next_encode_frame(session, picture, time, duration, options, context, flags);
}

/* the function's first four instructions, which do not depend on where they are, then the rest of it */
__attribute__((naked, aligned(16384), section("__TEXT,__mfcjump")))
static void
trampoline(void)
{
	__asm__ volatile ("nop\n nop\n nop\n nop\n ldr x16, #8\n br x16\n .quad 0\n .p2align 14\n");
}

static bool
write_code(uint64_t at, const void *code, vm_size_t size)
{
	vm_address_t page = at & ~(vm_page_size - 1);

	if (vm_protect(mach_task_self(), page, vm_page_size, FALSE, VM_PROT_READ | VM_PROT_WRITE | VM_PROT_COPY) != 0) {
		return false;
	}
	bool wrote = vm_write(mach_task_self(), at, (vm_offset_t)code, (mach_msg_type_number_t)size) == 0;
	wrote = vm_protect(mach_task_self(), page, vm_page_size, FALSE, VM_PROT_READ | VM_PROT_EXECUTE) == 0 && wrote;
	sys_icache_invalidate((void *)at, size);
	return wrote;
}

static void
keep_colours(void *vt)
{
	static const uint32_t expected[4] = { 0xd503237f, 0xd10283ff, 0xa90567fa, 0xa9065ff8 };
	uint64_t from = (uint64_t)dlsym(vt, "VTCompressionSessionEncodeFrame") & 0xfffffffffull;
	uint64_t over = (uint64_t)&trampoline & 0xfffffffffull;
	struct { uint32_t first[4], jump[2]; uint64_t to; } code;
	struct { uint32_t jump[2]; uint64_t to; } entry_code = { { 0x58000050, 0xd61f0200 }, (uint64_t)&my_encode_frame & 0xfffffffffull };

	set_property = (set_property_fn)dlsym(vt, "VTSessionSetProperty");
	if (from == 0 || set_property == NULL || memcmp((void *)from, expected, sizeof(expected)) != 0 ||
	    (from & (vm_page_size - 1)) > vm_page_size - 16) {
		say("VTCompressionSessionEncodeFrame is another one: the recorder's colours stay");
		return;
	}
	memcpy(code.first, expected, sizeof(expected));
	code.jump[0] = 0x58000050;
	code.jump[1] = 0xd61f0200;
	code.to = from + 16;
	if (!write_code(over, &code, sizeof(code))) {
		say("no trampoline");
		return;
	}
	next_encode_frame = (encode_frame_fn)over;
	if (!write_code(from, &entry_code, sizeof(entry_code))) {
		say("VTCompressionSessionEncodeFrame could not be written");
	}
}

static OSStatus
my_start(CFTypeRef object, void *session, CMVideoDimensions size)
{
	OSStatus status = ((start_fn)original[START])(object, session, size);

	coloured = NULL;

	if (status == 0 && find(object, false) == NULL) {
		struct encoder *e = calloc(1, sizeof(*e));
		if (e != NULL) {
			e->object = object;
			e->session = session;
			e->fd = -1;
			os_unfair_lock_lock(&lock);
			int i;
			for (i = 0; i < 8 && all[i] != NULL; i++) {
			}
			if (i < 8) {
				all[i] = e;
			}
			os_unfair_lock_unlock(&lock);
			if (i == 8) {
				free(e);
			}
		}
	}
	return status;
}

static OSStatus
my_encode(CFTypeRef object, void *frame, CVPixelBufferRef picture, const CMTime *time, const CMTime *duration,
    CFDictionaryRef options, uint32_t *flags)
{
	struct encoder *e = find(object, false);

	if (e != NULL && e->fd == -1 && !open_hardware(e, picture)) {
		e->fd = -2;
	}
	if (e == NULL || e->fd < 0) {
		return ((encode_fn)original[ENCODE])(object, frame, picture, time, duration, options, flags);
	}
	CMTime at = *time, lasts = duration != NULL ? *duration : kCMTimeInvalid;
	CFTypeRef force = options != NULL ? CFDictionaryGetValue(options, CFSTR("ForceKeyFrame")) : NULL;
	bool key = force != NULL && CFGetTypeID(force) == CFBooleanGetTypeID() && CFBooleanGetValue(force);

	dispatch_semaphore_wait(e->room, DISPATCH_TIME_FOREVER);
	CVPixelBufferRetain(picture);
	dispatch_async(e->queue, ^{
		encode_one(e, frame, picture, at, lasts, key);
		CVPixelBufferRelease(picture);
		dispatch_semaphore_signal(e->room);
	});
	if (flags != NULL) {
		*flags = 1;             /* asynchronous */
	}
	return 0;
}

static OSStatus
my_complete(CFTypeRef object, const CMTime *until)
{
	struct encoder *e = find(object, false);

	if (e == NULL || e->fd < 0) {
		return ((complete_fn)original[COMPLETE])(object, until);
	}
	dispatch_sync(e->queue, ^{ });
	return 0;
}

static OSStatus
my_invalidate(CFTypeRef object)
{
	struct encoder *e = find(object, true);

	if (e != NULL) {
		if (e->fd >= 0) {
			static mach_timebase_info_data_t base;
			dispatch_sync(e->queue, ^{ });
			mach_timebase_info(&base);
			ioctl(e->fd, MFC_CLOSE, &e->handle);
			close(e->fd);
			say("%llu pictures, %llu KB, %.1f ms each", e->frames, e->bytes >> 10,
			    e->frames ? (double)e->ticks * base.numer / base.denom / 1e6 / e->frames : 0);
			CFRelease(e->description);
			dispatch_release(e->queue);
			dispatch_release(e->room);
		}
		free(e->out);
		free(e);
	}
	return ((invalidate_fn)original[INVALIDATE])(object);
}

__attribute__((constructor))
static void
mfc_init(void)
{
	static void *const mine[ENTRIES] = { my_start, my_encode, my_complete, my_invalidate, NULL };
	void *vt = dlopen("/System/Library/Frameworks/VideoToolbox.framework/VideoToolbox", RTLD_NOW | RTLD_GLOBAL);
	void *codec = dlopen("/System/Library/VideoCodecs/H264SW.videocodec", RTLD_NOW | RTLD_LOCAL);
	void *anchor = vt != NULL ? dlsym(vt, "VTVideoEncoderGetClassID") : NULL;

	if (access("/dev/hakios-mfc", F_OK) != 0) {
		return;                 /* (no driver: mfc=0) */
	}
	emit = vt != NULL ? (OSStatus (*)(void *, void *, OSStatus, uint32_t, CMSampleBufferRef))dlsym(vt,
	    "VTEncoderSessionEmitEncodedFrame") : NULL;
	if (codec == NULL || anchor == NULL || emit == NULL) {
		say("no H264SW.videocodec or VideoToolbox");
		return;
	}
	uint64_t slide = ((uint64_t)anchor & 0xfffffffffull) - ANCHOR;
	for (int i = 0; i < ENTRIES; i++) {
		uint64_t holds = 0;
		vm_size_t got = 0;
		if (vm_read_overwrite(mach_task_self(), (vm_address_t)(entry[i].at + slide), 8, (vm_address_t)&holds, &got) != 0 ||
		    (holds & 0xfffffffffull) != entry[i].holds + slide) {
			say("entry %d holds 0x%llx: another iOS; Apple's encoder stays", i, holds);
			return;
		}
		original[i] = (void *)(entry[i].holds + slide);
	}
	for (int i = 0; i < ENTRIES; i++) {
		if (mine[i] == NULL) {
			continue;
		}
		vm_address_t at = (vm_address_t)(entry[i].at + slide), page = at & ~(vm_page_size - 1);
		if (vm_protect(mach_task_self(), page, vm_page_size, FALSE, VM_PROT_READ | VM_PROT_WRITE | VM_PROT_COPY) != 0) {
			say("cannot write entry %d", i);
			return;
		}
		*(void *volatile *)at = mine[i];
		vm_protect(mach_task_self(), page, vm_page_size, FALSE, VM_PROT_READ);
	}
	keep_colours(vt);
	say("H.264 goes to the hardware encoder");
}
