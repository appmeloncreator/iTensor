/*
 * uicache for iOS 27: tells LaunchServices (and so the Home Screen) about the applications of the package
 * manager's prefix, /var/jb/Applications.
 *
 * Procursus' own (uikittools 2.1.7) does it with -[LSApplicationWorkspace registerApplicationDictionary:],
 * which iOS 27 refuses outright ("You cannot use ... to register applications anymore"): every application a
 * package brought was "Unable to register", and had no icon. What installd uses is still there, takes the
 * same dictionaries (the application's and one for each of its extensions), and wants one entitlement
 * of its caller, com.apple.private.coreservices.can-register-install-results.
 *
 * The options are those of the original. Two things differ: -a does the prefix's applications alone -- those
 * there are registered, those gone are taken out -- and leaves the system's, which LaunchServices finds by
 * itself; and -r restarts the whole system, since without backboardd this port's screen stays black.
 */
#import <Foundation/Foundation.h>
#include <dlfcn.h>
#include <getopt.h>
#include <objc/message.h>
#include <spawn.h>
#include <stdio.h>
#include <sys/stat.h>
#include <unistd.h>

#define PREFIX_APPS @"/private/var/jb/Applications"

extern int SecStaticCodeCreateWithPathAndAttributes(CFURLRef, uint32_t, CFDictionaryRef, void **);
extern int SecCodeCopySigningInformation(void *, uint32_t, CFDictionaryRef *);
extern char **environ;

@interface NSObject (Private)
+ (id)defaultWorkspace;
+ (id)enumeratorWithOptions:(unsigned long long)options;
+ (id)containerWithIdentifier:(NSString *)identifier createIfNecessary:(BOOL)create existed:(BOOL *)existed error:(NSError **)error;
- (id)initWithBundleIdentifier:(NSString *)identifier allowPlaceholder:(BOOL)placeholder error:(NSError **)error;
- (NSURL *)url;
- (NSURL *)URL;
- (NSURL *)dataContainerURL;
- (NSString *)bundleIdentifier;
- (NSString *)localizedName;
- (id)registerContainerizedApplicationWithInfoDictionaries:(NSArray *)info operationUUID:(NSUUID *)uuid
    requestContext:(id)context saveObserver:(id)observer registrationError:(NSError **)error;
- (BOOL)unregisterContainerizedApplicationWithBundleIdentifier:(NSString *)identifier operationUUID:(NSUUID *)uuid
    unregistrationOperation:(unsigned)operation requestContext:(id)context saveObserver:(id)observer
    unregistrationError:(NSError **)error;
@end

static NSDictionary *
entitlements(NSString *executable)
{
	void *code = NULL;
	CFDictionaryRef info = NULL;
	NSDictionary *found = nil;

	if (SecStaticCodeCreateWithPathAndAttributes((__bridge CFURLRef)[NSURL fileURLWithPath:executable], 0, NULL,
	    &code) == 0 && code != NULL) {
		if (SecCodeCopySigningInformation(code, 1u << 2, &info) == 0 && info != NULL) {
			found = ((__bridge NSDictionary *)info)[@"entitlements-dict"];
			CFRelease(info);
		}
		CFRelease(code);
	}
	return [found isKindOfClass:NSDictionary.class] ? found : @{};
}

static NSString *
container(NSString *class, NSString *identifier)
{
	return [[[NSClassFromString(class) containerWithIdentifier:identifier createIfNecessary:YES existed:NULL
	    error:NULL] url] path];
}

static BOOL
says(NSDictionary *rights, NSString *key)
{
	return [rights[key] isKindOfClass:NSNumber.class] && [rights[key] boolValue];
}

/* What LaunchServices is told of a bundle: an application (owner nil) or an extension of one. */
static NSDictionary *
record(NSString *path, NSString *owner)
{
	NSDictionary *info = [NSDictionary dictionaryWithContentsOfFile:[path stringByAppendingPathComponent:@"Info.plist"]];
	NSString *identifier = info[@"CFBundleIdentifier"], *executable = info[@"CFBundleExecutable"], *home = nil;

	if (![identifier isKindOfClass:NSString.class] || ![executable isKindOfClass:NSString.class]) {
		return nil;
	}
	NSDictionary *rights = entitlements([path stringByAppendingPathComponent:executable]);
	NSMutableDictionary *r = [@{
		@"ApplicationType": owner != nil ? @"PluginKitPlugin" : @"System",
		@"CFBundleIdentifier": identifier, @"CodeInfoIdentifier": identifier, @"CompatibilityState": @0,
		@"Path": path, @"Entitlements": rights, @"IsDeletable": @NO, @"IsContainerized": @NO,
		@"SignerOrganization": @"Apple Inc.", @"SignatureVersion": @132352,
		@"SignerIdentity": @"Apple iPhone OS Application Signing", @"IsAdHocSigned": @YES,
		@"LSInstallType": @1, @"HasMIDBasedSINF": @0, @"MissingSINF": @0, @"FamilyID": @0,
		@"IsOnDemandInstallCapable": @0 } mutableCopy];

	for (NSString *key in @[ @"CFBundleVersion", @"CFBundleShortVersionString" ]) {
		if ([info[key] isKindOfClass:NSString.class]) {
			r[key] = info[key];
		}
	}
	/* a home of its own, unless its entitlements say it runs outside of one (as Filza and Sileo do) */
	if (owner != nil || !(says(rights, @"com.apple.private.security.no-container") ||
	    says(rights, @"com.apple.private.security.no-sandbox") ||
	    ([rights[@"com.apple.private.security.container-required"] isKindOfClass:NSNumber.class] &&
	    !says(rights, @"com.apple.private.security.container-required")))) {
		home = container(owner != nil ? @"MCMPluginKitPluginDataContainer" : @"MCMAppDataContainer", identifier);
	}
	if (home != nil) {
		r[@"Container"] = home;
		r[@"IsContainerized"] = @YES;
		r[@"EnvironmentVariables"] = @{ @"CFFIXED_USER_HOME": home, @"HOME": home,
			@"TMPDIR": [home stringByAppendingPathComponent:@"tmp"] };
	}
	NSMutableDictionary *groups = [NSMutableDictionary dictionary];
	id names = rights[@"com.apple.security.application-groups"];

	if ([names isKindOfClass:NSArray.class]) {
		for (NSString *name in names) {
			NSString *shared = container(@"MCMSharedDataContainer", name);

			if (shared != nil) {
				groups[name] = shared;
			}
		}
	}
	if (groups.count > 0) {
		r[@"GroupContainers"] = groups;
		r[@"HasAppGroupContainers"] = @YES;
	}
	if (info[@"SBAppTags"] != nil) {
		r[@"SBAppTags"] = info[@"SBAppTags"];
	}
	if (owner != nil) {
		r[@"PluginOwnerBundleID"] = owner;
	}
	return r;
}

static NSString *
real(NSString *path)
{
	char full[PATH_MAX];

	return realpath(path.fileSystemRepresentation, full) != NULL ? @(full) : path.stringByStandardizingPath;
}

static id
workspace(void)
{
	return [NSClassFromString(@"LSApplicationWorkspace") defaultWorkspace];
}

static id
application(NSString *identifier)
{
	return [[NSClassFromString(@"LSApplicationRecord") alloc] initWithBundleIdentifier:identifier allowPlaceholder:NO
	    error:NULL];
}

static BOOL
tell(NSArray *all, NSString *given)
{
	NSError *error = nil;
	id made = [workspace() registerContainerizedApplicationWithInfoDictionaries:all operationUUID:[NSUUID UUID]
	    requestContext:[NSClassFromString(@"LSOperationRequestContext") new] saveObserver:nil registrationError:&error];

	if (made == nil) {
		fprintf(stderr, "Error: Unable to register %s\n%s\n", given.UTF8String, error.description.UTF8String ?: "");
		return NO;
	}
	return YES;
}

/*
 * -D FILE: the dictionary a program gave -[LSApplicationWorkspace registerApplicationDictionary:] (TrollStore, Filza:
 * inject_register.m hands it over). The extensions, which that call took inside the application's, go beside it.
 */
static BOOL
add_dictionary(NSString *file)
{
	NSMutableDictionary *app = [[NSDictionary dictionaryWithContentsOfFile:file] mutableCopy];
	NSDictionary *inside = app[@"_LSBundlePlugins"];
	NSMutableArray *all = [NSMutableArray array];

	if (![app[@"Path"] isKindOfClass:NSString.class] || ![app[@"CFBundleIdentifier"] isKindOfClass:NSString.class]) {
		fprintf(stderr, "Error: Unable to parse %s\n", file.UTF8String);
		return NO;
	}
	[app removeObjectForKey:@"_LSBundlePlugins"];
	[all addObject:app];
	if ([inside isKindOfClass:NSDictionary.class]) {
		for (NSDictionary *plugin in inside.allValues) {
			if ([plugin isKindOfClass:NSDictionary.class] && plugin[@"Path"] != nil) {
				[all addObject:[plugin mutableCopy]];
			}
		}
	}
	for (NSMutableDictionary *one in all) {
		one[@"Path"] = real(one[@"Path"]);
	}
	return tell(all, app[@"Path"]);
}

static BOOL
add(NSString *given)
{
	NSString *path = real(given);
	NSDictionary *app = record(path, nil);

	if (app == nil) {
		fprintf(stderr, "Error: Unable to parse app %s\n", given.UTF8String);
		return NO;
	}
	NSMutableArray *all = [NSMutableArray arrayWithObject:app];

	for (NSString *directory in @[ @"PlugIns", @"Extensions" ]) {
		NSString *inside = [path stringByAppendingPathComponent:directory];

		for (NSString *name in [NSFileManager.defaultManager contentsOfDirectoryAtPath:inside error:nil]) {
			NSDictionary *extension = [name.pathExtension isEqual:@"appex"] ?
			    record([inside stringByAppendingPathComponent:name], app[@"CFBundleIdentifier"]) : nil;

			if (extension != nil) {
				[all addObject:extension];
			}
		}
	}
	return tell(all, given);
}

static BOOL
take_out(NSString *identifier, NSString *given)
{
	NSError *error = nil;

	if (![workspace() unregisterContainerizedApplicationWithBundleIdentifier:identifier operationUUID:[NSUUID UUID]
	    unregistrationOperation:0 /* (all of it; 1 leaves the application registered) */ requestContext:[NSClassFromString(@"LSOperationRequestContext") new]
	    saveObserver:nil unregistrationError:&error]) {
		fprintf(stderr, "Error: Unable to unregister %s\n%s\n", given.UTF8String, error.description.UTF8String ?: "");
		return NO;
	}
	return YES;
}

/* by its path, which may be gone already: a package is taken off before its triggers run */
static BOOL
take_out_path(NSString *given)
{
	NSString *path = real(given), *parent = real(given.stringByDeletingLastPathComponent);
	NSString *there = [parent stringByAppendingPathComponent:given.lastPathComponent];

	for (id app in [NSClassFromString(@"LSApplicationRecord") enumeratorWithOptions:0]) {
		NSString *at = real([[app URL] path]);

		if ([at isEqual:path] || [at isEqual:there]) {
			return take_out([app bundleIdentifier], given);
		}
	}
	fprintf(stderr, "Error: Unable to unregister %s: not registered\n", given.UTF8String);
	return NO;
}

static BOOL
add_all(void)
{
	NSFileManager *files = NSFileManager.defaultManager;
	NSMutableDictionary *gone = [NSMutableDictionary dictionary];
	BOOL ok = YES;

	for (id app in [NSClassFromString(@"LSApplicationRecord") enumeratorWithOptions:0]) {
		NSString *at = [[app URL] path];

		if (([at hasPrefix:@"/private/var/jb/"] || [at hasPrefix:@"/var/jb/"]) && ![files fileExistsAtPath:at]) {
			gone[[app bundleIdentifier]] = at;
		}
	}
	for (NSString *identifier in gone) {
		ok = take_out(identifier, gone[identifier]) && ok;
	}
	for (NSString *name in [files contentsOfDirectoryAtPath:PREFIX_APPS error:nil]) {
		/* (Sileo is the system image's as well, in /Applications, and that one is registered already) */
		if ([name.pathExtension isEqual:@"app"] &&
		    ![files fileExistsAtPath:[@"/Applications" stringByAppendingPathComponent:name]]) {
			ok = add([PREFIX_APPS stringByAppendingPathComponent:name]) && ok;
		}
	}
	return ok;
}

int
main(int argc, char **argv)
{
	static const struct option options[] = {
		{ "all", no_argument, NULL, 'a' }, { "force", no_argument, NULL, 'f' },
		{ "path", required_argument, NULL, 'p' }, { "dictionary", required_argument, NULL, 'D' }, { "force-system", no_argument, NULL, 's' },
		{ "unregister", required_argument, NULL, 'u' }, { "respring", no_argument, NULL, 'r' },
		{ "list", no_argument, NULL, 'l' }, { "info", required_argument, NULL, 'i' },
		{ "help", no_argument, NULL, 'h' }, { NULL, 0, NULL, 0 }
	};
	BOOL ok = YES, all = NO, restart = NO, list = NO;
	int c;

	@autoreleasepool {
		NSMutableArray *in = [NSMutableArray array], *out = [NSMutableArray array];
		NSString *about = nil;

		dlopen("/System/Library/Frameworks/CoreServices.framework/CoreServices", RTLD_NOW);
		dlopen("/System/Library/PrivateFrameworks/MobileContainerManager.framework/MobileContainerManager", RTLD_NOW);
		while ((c = getopt_long(argc, argv, "afp:su:rli:hD:", options, NULL)) != -1) {
			switch (c) {
			case 'a': all = YES; break;
			case 'p': [in addObject:@(optarg)]; break;
			case 'D': ok = add_dictionary(@(optarg)) && ok; break;
			case 'u': [out addObject:@(optarg)]; break;
			case 'r': restart = YES; break;
			case 'l': list = YES; break;
			case 'i': about = @(optarg); break;
			case 'f': case 's': break;
			default:
				printf("Usage: uicache [-afhlrs] [-i id] [-p path] [-u path]\n"
				    "  -a  register every application in /var/jb/Applications, drop the ones gone\n"
				    "  -p  register the application at this path        -u  take it out\n"
				    "  -l  list the registered applications            -i  where one is\n"
				    "  -r  restart the system afterwards\n");
				return c == 'h' ? 0 : 1;
			}
		}
		for (NSString *path in out) {
			ok = take_out_path(path) && ok;
		}
		for (NSString *path in in) {
			ok = add(path) && ok;
		}
		if (all) {
			ok = add_all() && ok;
		}
		if (list) {
			for (id app in [NSClassFromString(@"LSApplicationRecord") enumeratorWithOptions:0]) {
				printf("%s : %s\n", [[app bundleIdentifier] UTF8String], [[[app URL] path] UTF8String]);
			}
		}
		if (about != nil) {
			id app = application(about);

			if (app == nil) {
				fprintf(stderr, "Error: %s is not registered\n", about.UTF8String);
				ok = NO;
			} else {
				printf("Name: %s\nBundle Identifier: %s\nPath: %s\nContainer Path: %s\n",
				    [[app localizedName] UTF8String], about.UTF8String, [[[app URL] path] UTF8String],
				    [[[app dataContainerURL] path] UTF8String] ?: "(none)");
			}
		}
	}
	if (restart) {
		char *const reboot[] = { "/hakios/bin/hkreboot", "normal", NULL };
		pid_t pid;

		posix_spawn(&pid, reboot[0], NULL, NULL, reboot, environ);
	}
	return ok ? 0 : 1;
}
