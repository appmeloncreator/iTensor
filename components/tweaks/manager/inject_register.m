/*
 * The installing of applications by programs that register them by themselves (TrollStore's trollstorehelper, Filza), on
 * iOS 27: -[LSApplicationWorkspace registerApplicationDictionary:], which they all use, does nothing there but say so
 * in the log. Put into them by etc/inject.conf, this gives what they passed to this port's uicache, which has the
 * entitlement for the call that still works (uicache.m).
 */
#import <Foundation/Foundation.h>
#include <dlfcn.h>
#include <objc/runtime.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>

#define UICACHE "/var/jb/usr/libexec/hakios/uicache"

extern char **environ;
static BOOL (*unregister_before)(id, SEL, NSURL *);

static BOOL
uicache(const char *option, NSString *argument)
{
	char *const argv[] = { "uicache", (char *)option, (char *)argument.fileSystemRepresentation, NULL };
	int status = -1;
	pid_t pid;

	if (posix_spawn(&pid, UICACHE, NULL, NULL, argv, environ) != 0) {
		return NO;
	}
	while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {
	}
	return status == 0;
}

static BOOL
register_dictionary(id self, SEL selector, NSDictionary *dictionary)
{
	NSString *file = [NSTemporaryDirectory() stringByAppendingPathComponent:
	    [NSString stringWithFormat:@"register-%@.plist", NSUUID.UUID.UUIDString]];
	BOOL ok = [dictionary writeToFile:file atomically:YES] && uicache("-D", file);

	unlink(file.fileSystemRepresentation);
	return ok;
}

static BOOL
unregister_application(id self, SEL selector, NSURL *url)
{
	return url.path != nil && uicache("-u", url.path) ? YES : unregister_before(self, selector, url);
}

__attribute__((constructor))
static void
hakios_register_init(void)
{
	Class workspace;
	Method method;

	if (access(UICACHE, X_OK) != 0) {
		return;
	}
	dlopen("/System/Library/Frameworks/CoreServices.framework/CoreServices", RTLD_NOW);
	workspace = objc_getClass("LSApplicationWorkspace");
	if ((method = class_getInstanceMethod(workspace, sel_registerName("registerApplicationDictionary:"))) != NULL) {
		method_setImplementation(method, (IMP)register_dictionary);
	}
	if ((method = class_getInstanceMethod(workspace, sel_registerName("unregisterApplication:"))) != NULL) {
		unregister_before = (BOOL (*)(id, SEL, NSURL *))method_setImplementation(method, (IMP)unregister_application);
	}
}
