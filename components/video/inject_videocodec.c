/*
 * HEVC encoding on a phone without Apple's video encoder (AVE): in videocodecd, where iOS 27 runs every VideoToolbox
 * session. The only HEVC encoders registered there are the hardware's, so each one failed with
 * kVTCouldNotFindVideoEncoderErr (-12908). Apple's software codec (VCPHEVC.videocodec) has an encoder too, whose own
 * registration is an empty function (Jesvi-iOS found it on iOS 16.5); it is registered here.
 *
 * The information's names are VideoToolbox's kVTVideoEncoder_... ones. With the kVTVideoEncoderList_... names, which a list
 * is answered in, the encoder counts as a hardware one.
 */
#include <CoreFoundation/CoreFoundation.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

__attribute__((constructor))
static void
videocodec_init(void)
{
	void *vt = dlopen("/System/Library/Frameworks/VideoToolbox.framework/VideoToolbox", RTLD_NOW | RTLD_GLOBAL);
	void *codec = dlopen("/System/Library/VideoCodecs/VCPHEVC.videocodec", RTLD_NOW | RTLD_LOCAL);
	void *create = codec != NULL ? dlsym(codec, "HEVCVideoEncoder_CreateInstance") : NULL;
	int (*register_encoder)(uint32_t, CFDictionaryRef, void *) = vt != NULL ? dlsym(vt, "VTRegisterVideoEncoderWithInfo") : NULL;
	CFStringRef *name = vt != NULL ? dlsym(vt, "kVTVideoEncoder_EncoderNameKey") : NULL;
	CFStringRef *hardware = vt != NULL ? dlsym(vt, "kVTVideoEncoder_IsHardwareAccelerated") : NULL;
	int status = -1;

	if (create != NULL && register_encoder != NULL && name != NULL && hardware != NULL) {
		const void *keys[] = { *name, *hardware };
		const void *values[] = { CFSTR("HEVC (VCPHEVC, software)"), kCFBooleanFalse };
		CFDictionaryRef info = CFDictionaryCreate(NULL, keys, values, 2, &kCFTypeDictionaryKeyCallBacks,
		    &kCFTypeDictionaryValueCallBacks);

		status = register_encoder('hvc1', info, create);
		CFRelease(info);
	}
	int fd = open("/dev/console", O_WRONLY | O_NOCTTY);
	if (fd >= 0) {
		dprintf(fd, "hakios: %s[%d]: the software HEVC encoder: %s (%d)\n", getprogname(), getpid(),
		    status == 0 ? "registered" : "NOT registered", status);
		close(fd);
	}
}
