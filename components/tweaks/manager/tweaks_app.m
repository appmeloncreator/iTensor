/*
 * Tweaks: what PreferenceLoader and a tweak manager are on other jailbreaks, as one application.
 *
 * PreferenceLoader adds the tweaks' settings to the first page of Settings by hooking the list controller that page
 * was made of; iOS 27's is SwiftUI, and nothing a package puts in PreferenceLoader/Preferences is ever seen. The
 * framework those settings pages are written against, Preferences, is still there, so they are opened here.
 *
 * Below them every tweak has a switch. Off renames its filter NAME.plist to NAME.plist.off, which the loader
 * (inject_tweaks.c) then passes by; tweakctl, set-user-ID root, does that and the restart.
 */
#import <UIKit/UIKit.h>
#include <spawn.h>
#include <sys/wait.h>

#define JB @"/var/jb"
#define TWEAKS JB "/usr/lib/TweakInject"

extern char **environ;

@interface PSSpecifier : NSObject
+ (instancetype)preferenceSpecifierNamed:(NSString *)name target:(id)target set:(SEL)set get:(SEL)get detail:(Class)detail
    cell:(long long)cell edit:(Class)edit;
+ (instancetype)groupSpecifierWithName:(NSString *)name;
- (void)setProperty:(id)value forKey:(NSString *)key;
- (id)propertyForKey:(NSString *)key;
@property (nonatomic, copy) NSString *identifier;
@end
@interface PSViewController : UIViewController
@property (nonatomic, strong) PSSpecifier *specifier;
- (void)setRootController:(id)controller;
- (void)setParentController:(id)controller;
@end
@interface PSListController : PSViewController {
	NSMutableArray *_specifiers;
}
- (NSArray *)loadSpecifiersFromPlistName:(NSString *)name target:(id)target;
- (void)reloadSpecifiers;
@end
@interface PSRootController : UINavigationController
- (id)initWithTitle:(NSString *)title identifier:(NSString *)identifier;
@end
extern NSArray *SpecifiersFromPlist(NSDictionary *plist, PSSpecifier *previous, id target, NSString *name, NSBundle *bundle,
    NSString **title, NSString **identifier, PSListController *caller, NSMutableArray **bundles);

enum { GROUP = 0, LINK = 1, SWITCH = 6, BUTTON = 13 };

static int
tweakctl(NSString *what, NSString *name)
{
	NSString *tool = [NSBundle.mainBundle pathForResource:@"tweakctl" ofType:nil];
	char *const argv[] = { "tweakctl", (char *)what.UTF8String, (char *)name.UTF8String, NULL };
	int status = -1;
	pid_t pid;

	if (tool == nil || posix_spawn(&pid, tool.fileSystemRepresentation, NULL, NULL, argv, environ) != 0) {
		return -1;
	}
	waitpid(pid, &status, 0);
	return status;
}

/* A page that is only a property list (PreferenceLoader's "simple" form: items beside the entry). */
@interface PlainPage : PSListController
@end
@implementation PlainPage
- (NSArray *)specifiers {
	if (_specifiers == nil) {
		NSDictionary *plist = [self.specifier propertyForKey:@"hakiosPlist"];
		NSString *title = nil, *identifier = nil;
		NSMutableArray *bundles = nil;

		_specifiers = [SpecifiersFromPlist(plist, nil, self, plist[@"title"] ?: @"", NSBundle.mainBundle, &title, &identifier,
		    self, &bundles) mutableCopy] ?: [NSMutableArray array];
	}
	return _specifiers;
}
@end

@interface TweaksPage : PSListController
@end
@implementation TweaksPage

- (void)viewDidLoad {
	[super viewDidLoad];
	self.title = @"Tweaks";
}

- (UIImage *)iconNamed:(NSString *)name in:(NSString *)directory {
	NSString *path = [name isAbsolutePath] ? name : [directory stringByAppendingPathComponent:name];
	UIImage *image = [name isKindOfClass:NSString.class] ? [UIImage imageWithContentsOfFile:path] : nil;

	if (image == nil) {
		return nil;
	}
	return [[[UIGraphicsImageRenderer alloc] initWithSize:CGSizeMake(29, 29)] imageWithActions:^(UIGraphicsImageRendererContext *c) {
		[[UIBezierPath bezierPathWithRoundedRect:CGRectMake(0, 0, 29, 29) cornerRadius:6.5] addClip];
		[image drawInRect:CGRectMake(0, 0, 29, 29)];
	}];
}

- (NSArray *)pages {
	NSString *where = JB "/Library/PreferenceLoader/Preferences";
	NSMutableArray *made = [NSMutableArray array];
	NSArray *files = [[NSFileManager.defaultManager subpathsAtPath:where] sortedArrayUsingSelector:@selector(localizedCaseInsensitiveCompare:)];

	for (NSString *file in files) {
		NSString *path = [where stringByAppendingPathComponent:file];
		NSDictionary *plist = [file.pathExtension isEqual:@"plist"] ? [NSDictionary dictionaryWithContentsOfFile:path] : nil;
		NSDictionary *entry = plist[@"entry"];

		if (![entry isKindOfClass:NSDictionary.class]) {
			continue;
		}
		NSString *bundle = entry[@"bundle"], *label = entry[@"label"] ?: file.stringByDeletingPathExtension;
		NSString *directory = bundle != nil ? [NSString stringWithFormat:@"%@/Library/PreferenceBundles/%@.bundle", JB, bundle] :
		    path.stringByDeletingLastPathComponent;
		PSSpecifier *s = [PSSpecifier preferenceSpecifierNamed:label target:self set:NULL get:NULL detail:Nil cell:LINK edit:Nil];
		UIImage *icon = [self iconNamed:entry[@"icon"] in:directory] ?:
		    [self iconNamed:entry[@"icon"] in:path.stringByDeletingLastPathComponent];

		for (NSString *key in entry) {
			if (![key isEqual:@"cell"] && ![key isEqual:@"icon"]) {
				[s setProperty:entry[key] forKey:key];
			}
		}
		if (icon != nil) {
			[s setProperty:icon forKey:@"iconImage"];
		}
		if (bundle != nil) {
			[s setProperty:directory forKey:@"hakiosBundle"];
		} else {
			[s setProperty:plist forKey:@"hakiosPlist"];
		}
		[made addObject:s];
	}
	return made;
}

- (NSArray *)tweaks {
	NSMutableArray *made = [NSMutableArray array];
	NSFileManager *files = NSFileManager.defaultManager;

	for (NSString *file in [[files contentsOfDirectoryAtPath:TWEAKS error:nil] sortedArrayUsingSelector:@selector(localizedCaseInsensitiveCompare:)]) {
		NSString *name = file.stringByDeletingPathExtension;

		/* (PreferenceLoader has nothing to hook here any more, and no switch either) */
		if (![file.pathExtension isEqual:@"dylib"] || [name isEqual:@"PreferenceLoader"]) {
			continue;
		}
		PSSpecifier *s = [PSSpecifier preferenceSpecifierNamed:name target:self set:@selector(set:for:) get:@selector(isOn:)
		    detail:Nil cell:SWITCH edit:Nil];

		[s setProperty:name forKey:@"hakiosTweak"];
		[made addObject:s];
	}
	return made;
}

- (PSSpecifier *)group:(NSString *)name foot:(NSString *)foot {
	PSSpecifier *s = [PSSpecifier preferenceSpecifierNamed:name target:nil set:NULL get:NULL detail:Nil cell:GROUP edit:Nil];

	[s setProperty:foot forKey:@"footerText"];
	return s;
}

- (NSArray *)specifiers {
	if (_specifiers == nil) {
		NSArray *pages = [self pages], *tweaks = [self tweaks];

		_specifiers = [NSMutableArray array];
		[_specifiers addObject:[self group:@"Settings" foot:pages.count ? @"" : @"No installed tweak has settings."]];
		[_specifiers addObjectsFromArray:pages];
		[_specifiers addObject:[self group:@"Installed tweaks" foot:tweaks.count ?
		    @"A tweak that is off stays installed but is not loaded. Changes take effect after a restart." : @"No tweaks installed."]];
		[_specifiers addObjectsFromArray:tweaks];
		[_specifiers addObject:[self group:nil foot:@"Takes about a minute."]];
		[_specifiers addObject:[PSSpecifier preferenceSpecifierNamed:@"Restart iPhone" target:self set:NULL get:NULL detail:Nil
		    cell:BUTTON edit:Nil]];
	}
	return _specifiers;
}

- (void)viewWillAppear:(BOOL)animated {
	[super viewWillAppear:animated];
	[NSNotificationCenter.defaultCenter removeObserver:self name:UIApplicationWillEnterForegroundNotification object:nil];
	[NSNotificationCenter.defaultCenter addObserver:self selector:@selector(reloadSpecifiers)
	    name:UIApplicationWillEnterForegroundNotification object:nil];
}

- (id)isOn:(PSSpecifier *)s {
	NSString *name = [s propertyForKey:@"hakiosTweak"];
	NSString *off = [NSString stringWithFormat:@"%@/%@.plist.off", TWEAKS, name];
	NSString *on = [NSString stringWithFormat:@"%@/%@.plist", TWEAKS, name];

	return @([NSFileManager.defaultManager fileExistsAtPath:on] || ![NSFileManager.defaultManager fileExistsAtPath:off]);
}

- (void)tell:(NSString *)title why:(NSString *)why {
	UIAlertController *a = [UIAlertController alertControllerWithTitle:title message:why preferredStyle:UIAlertControllerStyleAlert];

	[a addAction:[UIAlertAction actionWithTitle:@"OK" style:UIAlertActionStyleDefault handler:nil]];
	[self presentViewController:a animated:YES completion:nil];
}

- (void)set:(NSNumber *)on for:(PSSpecifier *)s {
	if (tweakctl(on.boolValue ? @"on" : @"off", [s propertyForKey:@"hakiosTweak"]) != 0) {
		[self tell:@"Not changed" why:@"The tweak's filter file could not be renamed."];
		[self reloadSpecifiers];
	}
}

- (void)open:(PSSpecifier *)s {
	NSString *path = [s propertyForKey:@"hakiosBundle"];
	Class page = PlainPage.class;

	if (path != nil) {
		NSBundle *bundle = [NSBundle bundleWithPath:path];
		NSError *error = nil;

		if (![bundle loadAndReturnError:&error]) {
			[self tell:@"These settings did not open" why:error.localizedDescription ?: @"The settings bundle is missing."];
			return;
		}
		page = [s propertyForKey:@"detail"] != nil ? NSClassFromString([s propertyForKey:@"detail"]) : bundle.principalClass;
		page = page ?: bundle.principalClass;
	}
	UIViewController *made = [[page alloc] init];

	if (![made isKindOfClass:UIViewController.class]) {
		[self tell:@"These settings did not open" why:@"The settings bundle has no page in it."];
		return;
	}
	if ([made respondsToSelector:@selector(setRootController:)]) {
		[(PSViewController *)made setRootController:self.navigationController];
		[(PSViewController *)made setParentController:self];
		[(PSViewController *)made setSpecifier:s];
	}
	[self.navigationController pushViewController:made animated:YES];
}

- (void)tableView:(UITableView *)table didSelectRowAtIndexPath:(NSIndexPath *)at {
	PSSpecifier *s = [(id)self performSelector:@selector(specifierAtIndexPath:) withObject:at];

	[table deselectRowAtIndexPath:at animated:YES];
	if ([s propertyForKey:@"hakiosBundle"] != nil || [s propertyForKey:@"hakiosPlist"] != nil) {
		[self open:s];
	} else if ([s propertyForKey:@"hakiosTweak"] == nil) {
		UIAlertController *a = [UIAlertController alertControllerWithTitle:@"Restart iPhone?" message:nil
		    preferredStyle:UIAlertControllerStyleAlert];

		[a addAction:[UIAlertAction actionWithTitle:@"Cancel" style:UIAlertActionStyleCancel handler:nil]];
		[a addAction:[UIAlertAction actionWithTitle:@"Restart" style:UIAlertActionStyleDefault handler:^(UIAlertAction *b) {
			tweakctl(@"restart", nil);
		}]];
		[self presentViewController:a animated:YES completion:nil];
	}
}
@end

@interface Delegate : UIResponder <UIApplicationDelegate>
@property (nonatomic, strong) UIWindow *window;
@end
@implementation Delegate
- (BOOL)application:(UIApplication *)application didFinishLaunchingWithOptions:(NSDictionary *)options {
	PSRootController *root = [[PSRootController alloc] initWithTitle:@"Tweaks" identifier:@"org.hakios.tweaks"];
	TweaksPage *page = [[TweaksPage alloc] init];

	[page setRootController:root];
	[page setParentController:root];
	root.viewControllers = @[ page ];
	self.window = [[UIWindow alloc] initWithFrame:UIScreen.mainScreen.bounds];
	self.window.rootViewController = root;
	[self.window makeKeyAndVisible];
	return YES;
}
@end

int
main(int argc, char **argv)
{
	@autoreleasepool {
		return UIApplicationMain(argc, argv, nil, NSStringFromClass(Delegate.class));
	}
}
