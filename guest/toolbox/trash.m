/*
 * Cmd-Delete in the Finder on files in the host's shared folders.
 *
 * macOS has no Trash on a network volume: the Finder asks whether to delete the files at once. With this on, Cmd-Delete
 * is a hot key of this app while the Finder is in front, and it looks at the selection. If every selected
 * item is inside a share, the host's xnu-trashd moves them to Linux's Trash; otherwise, or when anything is unclear
 * (no permission, no answer from the Finder), the same key press goes on to the Finder, which does what it always did.
 *
 * Not a keyboard event tap: macOS 27 shows "accessing keyboard and mouse" in the menu bar for as long as one exists.
 *
 * Needs Accessibility (what has the focus: Cmd-Delete in a text field edits text; the key press handed on) and Automation of the
 * Finder (its selection), both in System Settings > Privacy & Security. Since macOS 27.3 the page for the first is
 * System & App Protection Override; the one called Accessibility lists only assistive apps such as screen readers.
 */

#import "trash.h"
#import <AppKit/AppKit.h>
#import <Carbon/Carbon.h>
#import <sys/param.h>
#import <sys/stat.h>

static NSString *const kMount = @"/private/var/xnu-host-shares";
static NSString *const kFinder = @"com.apple.finder";
static NSString *const kEnabled = @"TrashSharedFiles";

NSString *share_path(NSURL *item)
{
	if (!item.fileURL)
		return nil;
	/* The folder is resolved (~/Downloads is a symlink into the mount), the item is not: a symlink is trashed itself.
	 * The URL's own bytes, not fileSystemRepresentation, which would decompose accents. */
	NSString *path = [CFBridgingRelease(CFURLCopyPath((__bridge CFURLRef)item.absoluteURL)) stringByRemovingPercentEncoding];
	while (path.length > 1 && [path hasSuffix:@"/"])
		path = [path substringToIndex:path.length - 1];
	NSString *name = path.lastPathComponent;
	char real[MAXPATHLEN];
	if (name.length == 0 || !realpath(path.stringByDeletingLastPathComponent.UTF8String, real))
		return nil;
	NSString *folder = @(real), *prefix = [kMount stringByAppendingString:@"/"];
	if (![folder hasPrefix:prefix])
		return nil;
	return [[folder substringFromIndex:prefix.length] stringByAppendingFormat:@"/%@", name];
}

/* The directory changed on the server, which tells nobody here: change it from this side too, so that the NFS client
 * drops what it cached and the Finder's window follows at once. */
static void refresh_folder(NSString *folder)
{
	NSString *probe = [folder stringByAppendingFormat:@"/.xnu-trash-%@", NSUUID.UUID.UUIDString];
	if (mkdir(probe.UTF8String, 0700) == 0)
		rmdir(probe.UTF8String);
}

static id ax_value(id element, CFStringRef name)
{
	CFTypeRef v = NULL;
	if (!element || AXUIElementCopyAttributeValue((__bridge AXUIElementRef)element, name, &v) != kAXErrorSuccess)
		return nil;
	return CFBridgingRelease(v);
}

/* A Finder window, not the desktop or a sheet, and not a text field in it (renaming, searching). */
static BOOL finder_has_file_focus(pid_t pid)
{
	id app = CFBridgingRelease(AXUIElementCreateApplication(pid));
	AXUIElementSetMessagingTimeout((__bridge AXUIElementRef)app, 0.3f);
	id window = ax_value(app, kAXFocusedWindowAttribute), focus = ax_value(app, kAXFocusedUIElementAttribute);
	if (!focus || ![ax_value(window, kAXSubroleAttribute) isEqual:(__bridge id)kAXStandardWindowSubrole])
		return NO;
	NSString *role = ax_value(focus, kAXRoleAttribute);
	return role && ![@[ @"AXTextField", @"AXTextArea", @"AXComboBox", @"AXSheet" ] containsObject:role];
}

static OSStatus finder_permission(BOOL ask)
{
	NSAppleEventDescriptor *finder = [NSAppleEventDescriptor descriptorWithBundleIdentifier:kFinder];
	return AEDeterminePermissionToAutomateTarget(finder.aeDesc, typeWildCard, typeWildCard, ask);
}

@implementation FinderTrash {
	EventHandlerRef _handler;
	EventHotKeyRef _key;
	NSTimer *_retry;
	NSAppleScript *_selection;
	BOOL _busy;
}

/* Cmd-Delete, given to the app it was meant for. Straight to its process: the hot key would take it again. */
static void hand_on(pid_t pid)
{
	for (int down = 1; down >= 0; down--) {
		CGEventRef e = CGEventCreateKeyboardEvent(NULL, kVK_Delete, down);
		CGEventSetFlags(e, kCGEventFlagMaskCommand);
		CGEventPostToPid(pid, e);
		CFRelease(e);
	}
}

static OSStatus on_key(EventHandlerCallRef next, EventRef event, void *info)
{
	(void)next, (void)event;
	[(__bridge FinderTrash *)info pressed];
	return noErr;
}

- (void)pressed
{
	if (_busy)
		return;
	NSRunningApplication *front = NSWorkspace.sharedWorkspace.frontmostApplication;
	if (![front.bundleIdentifier isEqualToString:kFinder] || !finder_has_file_focus(front.processIdentifier) || finder_permission(NO) != noErr) {
		hand_on(front.processIdentifier);
		return;
	}
	_busy = YES;
	dispatch_async(dispatch_get_main_queue(), ^{
		[self trashSelection];
	});
}

/* The hot key is there while the Finder is in front, and other apps keep their Cmd-Delete. */
- (void)follow:(NSRunningApplication *)front
{
	BOOL want = _handler && [front.bundleIdentifier isEqualToString:kFinder];
	if (want && !_key) {
		OSStatus err = RegisterEventHotKey(kVK_Delete, cmdKey, (EventHotKeyID){ 'xnut', 1 }, GetApplicationEventTarget(), 0, &_key);
		if (err != noErr)
			NSLog(@"Cmd-Delete as a hot key: %d", (int)err);
	} else if (!want && _key) {
		UnregisterEventHotKey(_key);
		_key = NULL;
	}
}

- (void)activated:(NSNotification *)note
{
	[self follow:note.userInfo[NSWorkspaceApplicationKey]];
}

/* The selected items' URLs, nil if the Finder doesn't say. One by one: "selection as alias list" is a single event, but
 * an alias made from a symlink is an alias of what the link points to. */
- (NSArray<NSURL *> *)selection
{
	if (!_selection)
		_selection = [[NSAppleScript alloc] initWithSource:@"with timeout of 5 seconds\n"
								    "tell application id \"com.apple.finder\"\n"
								    "set found to {}\n"
								    "repeat with one in (get selection)\n"
								    "set end of found to URL of one\n"
								    "end repeat\n"
								    "return found\n"
								    "end tell\n"
								    "end timeout"];
	NSDictionary *error = nil;
	NSAppleEventDescriptor *list = [_selection executeAndReturnError:&error];
	if (!list) {
		NSLog(@"the Finder's selection: %@", error[NSAppleScriptErrorMessage]);
		return nil;
	}
	NSMutableArray *urls = [NSMutableArray array];
	for (NSInteger i = 1; i <= list.numberOfItems; i++) {
		NSString *text = [list descriptorAtIndex:i].stringValue;
		NSURL *url = text ? [NSURL URLWithString:text] : nil;
		if (!url)
			return nil;
		[urls addObject:url];
	}
	return urls;
}

- (void)trashSelection
{
	NSArray<NSURL *> *items = [self selection];
	NSMutableArray *paths = [NSMutableArray array];
	NSMutableSet *folders = [NSMutableSet set];
	for (NSURL *item in items) {
		NSString *path = share_path(item);
		if (!path)
			break;
		[paths addObject:path];
		[folders addObject:[NSString stringWithFormat:@"%@/%@", kMount, path.stringByDeletingLastPathComponent]];
	}
	if (paths.count == 0 || paths.count != items.count) {
		[self handBack];
		return;
	}
	dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
		NSString *error = self.send(@{ @"trash" : paths });
		for (NSString *folder in folders)
			refresh_folder(folder);
		dispatch_async(dispatch_get_main_queue(), ^{
			self->_busy = NO;
			if (error)
				self.failed(error);
			else
				[[[NSSound alloc] initWithContentsOfFile:@"/System/Library/Components/CoreAudio.component/Contents/SharedSupport/SystemSounds/dock/drag to trash.aif"
							 byReference:YES] play];
		});
	});
}

/* Not ours: the Finder gets its Cmd-Delete after all, if it is still in front. */
- (void)handBack
{
	_busy = NO;
	NSRunningApplication *front = NSWorkspace.sharedWorkspace.frontmostApplication;
	if ([front.bundleIdentifier isEqualToString:kFinder])
		hand_on(front.processIdentifier);
}

- (BOOL)enabled
{
	return [NSUserDefaults.standardUserDefaults boolForKey:kEnabled];
}

- (BOOL)running
{
	return _handler && AXIsProcessTrusted() && finder_permission(NO) == noErr;
}

- (void)setEnabled:(BOOL)on
{
	[NSUserDefaults.standardUserDefaults setBool:on forKey:kEnabled];
	if (!on) {
		[self stop];
		return;
	}
	NSMutableDictionary *ask = [@{(__bridge id)kAXTrustedCheckOptionPrompt : @YES} mutableCopy];
	if (@available(macOS 27.3, *))
		ask[(__bridge id)kAXTrustedCheckOptionTargetBundleIdentifier] = (__bridge id)kAXTrustedCheckTargetAllApplications;
	AXIsProcessTrustedWithOptions((__bridge CFDictionaryRef)ask);
	dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
		finder_permission(YES); /* waits for the answer */
	});
	[self start];
}

- (void)start
{
	if (!self.enabled || _handler)
		return;
	if (!AXIsProcessTrusted()) {
		/* until Accessibility is granted */
		if (!_retry)
			_retry = [NSTimer scheduledTimerWithTimeInterval:3 target:self selector:@selector(start) userInfo:nil repeats:YES];
		return;
	}
	[_retry invalidate];
	_retry = nil;
	const EventTypeSpec pressed = { kEventClassKeyboard, kEventHotKeyPressed };
	if (InstallApplicationEventHandler(on_key, 1, &pressed, (__bridge void *)self, &_handler) != noErr)
		return;
	NSWorkspace *workspace = NSWorkspace.sharedWorkspace;
	[workspace.notificationCenter addObserver:self selector:@selector(activated:) name:NSWorkspaceDidActivateApplicationNotification object:nil];
	[self follow:workspace.frontmostApplication];
}

- (void)stop
{
	[_retry invalidate];
	_retry = nil;
	if (!_handler)
		return;
	[NSWorkspace.sharedWorkspace.notificationCenter removeObserver:self];
	RemoveEventHandler(_handler);
	_handler = NULL;
	[self follow:nil];
}

@end
