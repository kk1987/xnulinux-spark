/*
 * xnulinux Toolbox — the menu bar app for every small xnulinux helper that needs a UI: what the Linux host lends this
 * hosted Mac (the USB devices it passes through, its Bluetooth controller, its Trash) and switches of the Mac itself
 * (the Metal HUD). It is an application, "xnulinux Toolbox.app" in /Applications (no Dock icon): after Quit it opens
 * again from Launchpad, Spotlight or the Finder; opening it while it runs shows its menu. The bundle ID is
 * local.xnulinux.toolbox. Until 2026-12-23 it was "Linux Host.app", local.xnulinux.linux-host.
 *
 * Talks to the host's sing-usbip passthrough policy (xnu-usbip.service, run --policy) over its TCP control
 * port, 192.168.77.1:3241: one command per line, one JSON status line back (see sing-usbip
 * cmd/sing-usbip/control_linux.go). The menu is rebuilt from a fresh "list" every time it opens.
 *
 * The menu has two groups. Devices are things that are either the Mac's or Linux's: each row has the owner at its right
 * end and a submenu that changes it. Options are switches, on with a checkmark. A new item goes into one of the two.
 * AppKit lines the owners up right of the widest title in the menu, so titles are short and tooltips explain them.
 *
 * Devices:
 *   - each USB device on the host's external ports: whose it is now (by hand, until it is unplugged), and its rule for
 *     every time it is plugged in: the Mac's, Linux's, or the default. Devices on internal (fixed) ports, the camera and
 *     Bluetooth's, are not listed: they stay with the host
 *   - New USB Devices (the default): the Mac, Linux, or auto (the Mac if the viewer has the focus, fullscreen or not,
 *     when the device is plugged in, except keyboards and mice, whose input the viewer hands on anyway)
 *   - Bluetooth: whether the host's Bluetooth controller is the Mac's or Linux's. That is xnulinux's xnu-bt-usbip
 *     (tools/hosted/xnu-bt), asked on its own control port, 192.168.77.1:3243, with the same kind of commands
 *     ("status", "owner mac|linux")
 * Options:
 *   - Keep Running in Background: the host pauses this Mac 30 s after its viewer closes; checked, it does not,
 *     until Linux's session ends. That is mac-pause ("keep", "auto"), 192.168.77.1:3247.
 *   - Command-Delete Uses Linux's Trash (off until it is checked): Finder's Cmd-Delete on files in the
 *     host's shared folders goes to the host's xnu-trashd, 192.168.77.1:3244. See trash.m.
 *   - Metal HUD: Apple's overlay in every Metal app opened from then on. The switch is the global default
 *     MetalForceHudEnabled, which Metal reads when an app starts; it lasts over a restart.
 * At the end: xnulinux's version, as the host recorded it when it started this Mac (git describe); from 3247 too.
 *
 * Which switches ask first is configurable, each "none", "storage" (USB mass storage devices only) or "all":
 *   ConfirmPassThrough   passing a device through to the Mac     default storage
 *   ConfirmGiveBack      taking a device back to Linux           default storage
 *   ConfirmBluetooth     moving Bluetooth either way             default none ("storage" counts as none)
 * set with `defaults write local.xnulinux.toolbox ConfirmPassThrough all`, or in the environment as
 * XNU_USB_CONFIRM_PASS_THROUGH, XNU_USB_CONFIRM_GIVE_BACK, XNU_USB_CONFIRM_BLUETOOTH, which win over the defaults.
 * They are read at every switch, so a change applies without a restart.
 *
 * Menu text is English, or Chinese when the first preferred language in System Settings is Chinese; it follows a
 * change of that setting the next time the menu opens.
 *
 * Build and install on the macOS guest with build.sh in this directory (the bundle, its icon, /Applications).
 * Started at login by the LaunchAgent local.xnulinux.toolbox (guest/LaunchAgents/), which restarts it
 * after a crash but not after Quit.
 */

#import "trash.h"
#import <AppKit/AppKit.h>
#import <arpa/inet.h>
#import <netinet/in.h>
#import <sys/socket.h>
#import <sys/time.h>
#import <unistd.h>

static NSString *const kHost = @"192.168.77.1";
static const int kPort = 3241;   /* sing-usbip's passthrough control */
static const int kBTPort = 3243; /* xnu-bt-usbip's owner control */
static const int kTrashPort = 3244; /* xnu-trashd */
static const int kPausePort = 3247; /* mac-pause serve */

/* UI language: Chinese when the first preferred language is Chinese, English otherwise. Read again every time the
 * menu opens: a running process sees a change of System Settings > Language & Region at once (NSLocale
 * preferredLanguages follows the global AppleLanguages), so the menu switches without a restart. */
static BOOL g_zh;

static void refresh_language(void)
{
	g_zh = [[NSLocale preferredLanguages].firstObject hasPrefix:@"zh"];
}
static NSString *L(NSString *en, NSString *zh)
{
	return g_zh ? zh : en;
}

/* Send one command to a control port, return the parsed reply (nil and *err on failure). Blocks for at most ~2 s,
 * ~10 s for a Bluetooth owner change, which waits for the controller, or ~60 s for the Trash, which waits for the guest to
 * give back what it caches of each file. */
static NSDictionary *host_command(int port, NSString *command, NSString **err)
{
	int fd = socket(AF_INET, SOCK_STREAM, 0);
	if (fd < 0) {
		*err = @"socket failed";
		return nil;
	}
	struct timeval tv = { .tv_sec = port == kPort || port == kPausePort ? 2 : port == kTrashPort ? 60 : 10 };
	setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
	setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
	struct sockaddr_in sa = { .sin_family = AF_INET, .sin_port = htons((uint16_t)port) };
	inet_pton(AF_INET, kHost.UTF8String, &sa.sin_addr);
	if (connect(fd, (struct sockaddr *)&sa, sizeof(sa)) < 0) {
		close(fd);
		*err = [NSString stringWithFormat:L(@"Cannot reach the host at %@:%d", @"连不上宿主 %@:%d"), kHost, port];
		return nil;
	}
	NSData *line = [[command stringByAppendingString:@"\n"] dataUsingEncoding:NSUTF8StringEncoding];
	for (NSUInteger sent = 0; sent < line.length;) {
		ssize_t n = write(fd, (const char *)line.bytes + sent, line.length - sent);
		if (n <= 0) {
			close(fd);
			*err = L(@"Send failed", @"发送失败");
			return nil;
		}
		sent += (NSUInteger)n;
	}
	NSMutableData *reply = [NSMutableData data];
	char buf[8192];
	for (;;) {
		ssize_t n = read(fd, buf, sizeof(buf));
		if (n <= 0)
			break;
		[reply appendBytes:buf length:(NSUInteger)n];
		if (memchr(buf, '\n', (size_t)n))
			break;
	}
	close(fd);
	id parsed = [NSJSONSerialization JSONObjectWithData:reply options:0 error:NULL];
	if (![parsed isKindOfClass:[NSDictionary class]]) {
		*err = L(@"No reply from the host", @"宿主没有回应");
		return nil;
	}
	if (![parsed[@"ok"] boolValue]) {
		*err = parsed[@"error"] ?: L(@"Command failed", @"命令失败");
		return nil;
	}
	return parsed;
}

/* The confirmation setting for one kind of switch (see the top of the file). */
static NSString *confirm_setting(NSString *key, const char *env, NSString *fallback)
{
	const char *e = getenv(env);
	NSString *v = e ? @(e) : [[NSUserDefaults standardUserDefaults] stringForKey:key];
	if ([v isEqualToString:@"none"] || [v isEqualToString:@"storage"] || [v isEqualToString:@"all"])
		return v;
	return fallback;
}

static BOOL wants_confirm(NSString *setting, BOOL storage)
{
	return [setting isEqualToString:@"all"] || ([setting isEqualToString:@"storage"] && storage);
}

static BOOL ask(NSString *title, NSString *text, NSString *button)
{
	NSAlert *alert = [[NSAlert alloc] init];
	alert.messageText = title;
	alert.informativeText = text;
	[alert addButtonWithTitle:button];
	[alert addButtonWithTitle:L(@"Cancel", @"取消")];
	[NSApp activateIgnoringOtherApps:YES];
	return [alert runModal] == NSAlertFirstButtonReturn;
}

static NSDictionary *usb_command(NSString *command, NSString **err)
{
	return host_command(kPort, command, err);
}

/* Commands for xnu-bt-usbip start with "bt ". */
static NSDictionary *run_command(NSString *command, NSString **err)
{
	if ([command hasPrefix:@"bt "])
		return host_command(kBTPort, [command substringFromIndex:3], err);
	return usb_command(command, err);
}

/* Metal's own switch for its HUD, in the global domain (`defaults write -g MetalForceHudEnabled -bool YES`). */
static CFStringRef const kMetalHUD = CFSTR("MetalForceHudEnabled");

static BOOL metal_hud_enabled(void)
{
	CFPreferencesAppSynchronize(kCFPreferencesAnyApplication); /* it may have been changed elsewhere */
	id v = CFBridgingRelease(CFPreferencesCopyAppValue(kMetalHUD, kCFPreferencesAnyApplication));
	return [v respondsToSelector:@selector(boolValue)] && [v boolValue];
}

static BOOL set_metal_hud(BOOL on)
{
	CFPreferencesSetValue(kMetalHUD, on ? kCFBooleanTrue : kCFBooleanFalse, kCFPreferencesAnyApplication, kCFPreferencesCurrentUser,
			      kCFPreferencesAnyHost);
	/* A value for this host only would win over the one above. */
	CFPreferencesSetValue(kMetalHUD, NULL, kCFPreferencesAnyApplication, kCFPreferencesCurrentUser, kCFPreferencesCurrentHost);
	CFPreferencesSynchronize(kCFPreferencesAnyApplication, kCFPreferencesCurrentUser, kCFPreferencesCurrentHost);
	CFPreferencesSynchronize(kCFPreferencesAnyApplication, kCFPreferencesCurrentUser, kCFPreferencesAnyHost);
	return metal_hud_enabled() == on;
}

@interface Agent : NSObject <NSApplicationDelegate, NSMenuDelegate>
@property(strong) NSStatusItem *item;
@property(strong) NSMenu *menu;
@property(strong) FinderTrash *trash;
@end

@implementation Agent

- (void)applicationDidFinishLaunching:(NSNotification *)note
{
	(void)note;
	self.item = [[NSStatusBar systemStatusBar] statusItemWithLength:NSVariableStatusItemLength];
	NSImage *image = [NSImage imageWithSystemSymbolName:@"wrench.and.screwdriver" accessibilityDescription:L(@"xnulinux Toolbox", @"xnulinux 工具箱")];
	image.template = YES;
	self.item.button.image = image;
	self.item.button.toolTip = L(@"xnulinux Toolbox", @"xnulinux 工具箱");
	self.menu = [[NSMenu alloc] init];
	self.menu.delegate = self;
	self.menu.autoenablesItems = NO;
	self.item.menu = self.menu;

	self.trash = [[FinderTrash alloc] init];
	self.trash.send = ^NSString *(NSDictionary *request) {
		NSData *json = [NSJSONSerialization dataWithJSONObject:request options:0 error:NULL];
		NSString *err = nil;
		return host_command(kTrashPort, [[NSString alloc] initWithData:json encoding:NSUTF8StringEncoding], &err) ? nil : err;
	};
	self.trash.failed = ^(NSString *error) {
		NSAlert *alert = [[NSAlert alloc] init];
		alert.messageText = L(@"Not everything was moved to Linux’s Trash", @"没能全部移到 Linux 的回收站");
		alert.informativeText = error;
		[NSApp activateIgnoringOtherApps:YES];
		[alert runModal];
	};
	[self.trash start];
}

/* The switch for trash.m; a line below it says when macOS's permissions are missing. */
- (void)addTrashItemsTo:(NSMenu *)menu
{
	NSMenuItem *it = item_with(L(@"⌘⌫ Uses Linux’s Trash", @"⌘⌫ 用 Linux 回收站"), @selector(toggleTrash:), self, nil);
	it.toolTip = L(@"In the Finder, Command-Delete moves files in the folders Linux shares with the Mac to Linux’s Trash", @"在访达里按 ⌘⌫，把 Linux 共享过来的文件夹中的文件移到 Linux 回收站");
	it.state = self.trash.enabled ? NSControlStateValueOn : NSControlStateValueOff;
	[menu addItem:it];
	if (self.trash.enabled && !self.trash.running) {
		NSMenuItem *allow = item_with(L(@"Allow in System & App Protection Override…", @"到“系统与App保护覆盖”里允许…"), @selector(askTrash:), self, nil);
		allow.indentationLevel = 1;
		[menu addItem:allow];
	}
}

/* Whether the host pauses this Mac while its viewer is closed. */
- (NSMenuItem *)keepRunningItem:(NSDictionary *)pause error:(NSString *)err
{
	BOOL keep = [pause[@"keep"] boolValue];
	NSMenuItem *it = item_with(L(@"Keep Running in Background", @"在后台继续运行"), @selector(toggleKeepRunning:), self, keep ? @"auto" : @"keep");
	it.toolTip = pause ? L(@"Off: Linux pauses the Mac about 30 seconds after its window closes. Stays on until you log out of Linux. Sleep pauses the Mac either way.",
			       @"关掉时，窗口关闭约 30 秒后 Linux 会暂停 Mac。打开后保持到注销 Linux 为止。选“睡眠”总会暂停。")
			   : err;
	it.state = keep ? NSControlStateValueOn : NSControlStateValueOff;
	it.enabled = pause != nil;
	return it;
}

- (void)toggleKeepRunning:(NSMenuItem *)sender
{
	NSString *err = nil;
	if (!host_command(kPausePort, sender.representedObject, &err)) {
		NSAlert *alert = [[NSAlert alloc] init];
		alert.messageText = L(@"Could not change whether the Mac keeps running", @"没能修改“在后台继续运行”");
		alert.informativeText = err;
		[NSApp activateIgnoringOtherApps:YES];
		[alert runModal];
	}
}

- (void)toggleTrash:(id)sender
{
	(void)sender;
	self.trash.enabled = !self.trash.enabled;
}

- (void)askTrash:(id)sender
{
	(void)sender;
	self.trash.enabled = YES;
	[NSWorkspace.sharedWorkspace openURL:[NSURL URLWithString:@"x-apple.systempreferences:com.apple.preference.security?Privacy_Accessibility"]];
}

static NSMenuItem *item_with(NSString *title, SEL action, id target, NSString *command)
{
	NSMenuItem *it = [[NSMenuItem alloc] initWithTitle:title action:action keyEquivalent:@""];
	it.target = target;
	it.representedObject = command;
	return it;
}

static NSMenuItem *note_item(NSString *title)
{
	NSMenuItem *it = [[NSMenuItem alloc] initWithTitle:title action:NULL keyEquivalent:@""];
	it.enabled = NO;
	return it;
}

/* A row of the Devices group: its owner (or setting) as a badge at the right end, before the submenu's arrow. */
static NSMenuItem *device_row(NSString *title, NSString *badge, NSMenu *submenu)
{
	NSMenuItem *it = [[NSMenuItem alloc] initWithTitle:title action:NULL keyEquivalent:@""];
	it.badge = [[NSMenuItemBadge alloc] initWithString:badge];
	submenu.autoenablesItems = NO;
	it.submenu = submenu;
	return it;
}

/* One of several choices. The chosen one has no command: choosing it again does nothing. */
static NSMenuItem *choice_item(NSString *title, id target, NSString *command, BOOL chosen)
{
	NSMenuItem *it = item_with(title, @selector(run:), target, chosen ? nil : command);
	it.state = chosen ? NSControlStateValueOn : NSControlStateValueOff;
	return it;
}

/* In small type: git describe's string is long, and the menu is as wide as its widest title. */
static NSMenuItem *version_item(NSString *version)
{
	NSMenuItem *it = note_item([@"xnulinux " stringByAppendingString:version]);
	it.attributedTitle = [[NSAttributedString alloc] initWithString:it.title attributes:@{ NSFontAttributeName : [NSFont menuFontOfSize:NSFont.smallSystemFontSize] }];
	return it;
}

static NSString *default_label(NSString *def)
{
	if ([def isEqualToString:@"on"])
		return @"Mac";
	if ([def isEqualToString:@"off"])
		return @"Linux";
	return L(@"Auto", @"自动");
}

static NSString *owner_label(NSDictionary *d)
{
	if ([d[@"state"] isEqualToString:@"attached"])
		return @"Mac";
	if ([d[@"state"] isEqualToString:@"exported"])
		return L(@"Connecting", @"接入中");
	return @"Linux";
}

- (void)menuNeedsUpdate:(NSMenu *)menu
{
	refresh_language();
	self.item.button.toolTip = L(@"xnulinux Toolbox", @"xnulinux 工具箱");
	[menu removeAllItems];
	[menu addItem:[NSMenuItem sectionHeaderWithTitle:L(@"Devices", @"设备")]];
	[self addUSBItemsTo:menu];
	[menu addItem:[self bluetoothItem]];

	NSString *err = nil;
	NSDictionary *pause = host_command(kPausePort, @"status", &err);
	[menu addItem:[NSMenuItem separatorItem]];
	[menu addItem:[NSMenuItem sectionHeaderWithTitle:L(@"Options", @"选项")]];
	[menu addItem:[self keepRunningItem:pause error:err]];
	[self addTrashItemsTo:menu];
	[menu addItem:[self metalHUDItem]];

	[menu addItem:[NSMenuItem separatorItem]];
	if ([pause[@"version"] length])
		[menu addItem:version_item(pause[@"version"])];
	[menu addItem:item_with(L(@"Quit xnulinux Toolbox", @"退出 xnulinux 工具箱"), @selector(quit:), self, nil)];
}

/* The USB devices, then what happens to the next one. */
- (void)addUSBItemsTo:(NSMenu *)menu
{
	NSString *err = nil;
	NSDictionary *status = usb_command(@"list", &err);
	if (!status) {
		[menu addItem:note_item([NSString stringWithFormat:L(@"USB: %@", @"USB：%@"), err])];
		return;
	}
	NSString *def = status[@"default"];
	for (NSDictionary *d in status[@"devices"])
		if ([d[@"eligible"] boolValue])
			[menu addItem:[self deviceItem:d defaultMode:def]];

	/* The default: what a device with no rule of its own does when it is plugged in. */
	NSMenu *sub = [[NSMenu alloc] init];
	[sub addItem:[NSMenuItem sectionHeaderWithTitle:L(@"Devices Without a Rule of Their Own", @"没有单独设置规则的设备")]];
	NSArray *modes = @[ @[ @"auto", L(@"Auto: the Mac if Its Window Is in Front, Except Keyboards and Mice", @"自动：Mac 窗口在前台时给 Mac，键盘鼠标除外") ],
			    @[ @"on", L(@"Always Use on the Mac", @"总是给 Mac 用") ], @[ @"off", L(@"Always Use on Linux", @"总是给 Linux 用") ] ];
	for (NSArray *m in modes)
		[sub addItem:choice_item(m[1], self, [@"default " stringByAppendingString:m[0]], [def isEqualToString:m[0]])];
	[menu addItem:device_row(L(@"New USB Devices", @"新插入的 USB 设备"), default_label(def), sub)];
}

- (NSMenuItem *)metalHUDItem
{
	NSMenuItem *it = item_with(L(@"Metal HUD", @"Metal HUD"), @selector(toggleMetalHUD:), self, nil);
	it.toolTip = L(@"Performance overlay in Metal apps; quit and reopen an app for a change to apply", @"在 Metal 应用里显示性能信息；应用要退出重开才生效");
	it.state = metal_hud_enabled() ? NSControlStateValueOn : NSControlStateValueOff;
	return it;
}

- (void)toggleMetalHUD:(id)sender
{
	(void)sender;
	if (!set_metal_hud(!metal_hud_enabled())) {
		NSAlert *alert = [[NSAlert alloc] init];
		alert.messageText = L(@"Could not change the Metal HUD setting", @"没能修改 Metal HUD 设置");
		[NSApp activateIgnoringOtherApps:YES];
		[alert runModal];
	}
}

- (NSMenuItem *)bluetoothItem
{
	NSString *err = nil;
	NSDictionary *bt = host_command(kBTPort, @"status", &err);
	NSMenu *sub = [[NSMenu alloc] init];
	NSString *name = L(@"Bluetooth", @"蓝牙");
	if (!bt) {
		[sub addItem:note_item(err)];
		return device_row(name, L(@"Unknown", @"未知"), sub);
	}
	BOOL linuxHas = [bt[@"owner"] isEqualToString:@"linux"];
	[sub addItem:choice_item(L(@"Use on the Mac", @"给 Mac 用"), self, @"bt owner mac", !linuxHas)];
	[sub addItem:choice_item(L(@"Use on Linux", @"给 Linux 用"), self, @"bt owner linux", linuxHas)];
	return device_row(name, linuxHas ? @"Linux" : @"Mac", sub);
}

- (NSMenuItem *)deviceItem:(NSDictionary *)d defaultMode:(NSString *)def
{
	BOOL pass = [d[@"pass"] boolValue];
	NSString *busid = d[@"busid"];
	NSString *rule = d[@"rule"];
	NSMenu *sub = [[NSMenu alloc] init];

	[sub addItem:choice_item(L(@"Use on the Mac", @"给 Mac 用"), self, [@"attach " stringByAppendingString:busid], pass)];
	[sub addItem:choice_item(L(@"Use on Linux", @"给 Linux 用"), self, [@"detach " stringByAppendingString:busid], !pass)];
	if ([d[@"override"] boolValue])
		[sub addItem:note_item(L(@"Set by hand, until it is unplugged", @"手动设的，拔掉就失效"))];

	[sub addItem:[NSMenuItem separatorItem]];
	[sub addItem:[NSMenuItem sectionHeaderWithTitle:L(@"Whenever It Is Plugged In", @"每次插入时")]];
	NSString *followTitle = [NSString stringWithFormat:L(@"Follow the Default (%@)", @"跟随默认（%@）"), default_label(def)];
	NSArray *rules = @[ @[ @"none", followTitle ], @[ @"always", L(@"Always Use on the Mac", @"总是给 Mac 用") ], @[ @"never", L(@"Always Use on Linux", @"总是给 Linux 用") ] ];
	for (NSArray *r in rules) {
		BOOL on = [r[0] isEqualToString:@"none"] ? rule.length == 0 : [rule isEqualToString:r[0]];
		[sub addItem:choice_item(r[1], self, [NSString stringWithFormat:@"rule %@ %@", busid, r[0]], on)];
	}

	[sub addItem:[NSMenuItem separatorItem]];
	[sub addItem:note_item([NSString stringWithFormat:L(@"%@ · port %@", @"%@ · 端口 %@"), d[@"key"], busid])];
	if ([d[@"rule_key"] length] && ![d[@"rule_key"] isEqualToString:d[@"key"]])
		[sub addItem:note_item([NSString stringWithFormat:L(@"Rule set for the model %@", @"规则按型号 %@"), d[@"rule_key"]])];
	return device_row(d[@"name"], owner_label(d), sub);
}

- (void)run:(NSMenuItem *)sender
{
	NSString *command = sender.representedObject;
	if (!command || ![self confirm:command])
		return;
	NSString *err = nil;
	if (!run_command(command, &err)) {
		NSAlert *alert = [[NSAlert alloc] init];
		alert.messageText = [command hasPrefix:@"bt "] ? L(@"Bluetooth", @"蓝牙") : L(@"USB Passthrough", @"USB 直通");
		alert.informativeText = err;
		[NSApp activateIgnoringOtherApps:YES];
		[alert runModal];
	}
}

/* Asks first if the settings want it for this switch; YES to go on. */
- (BOOL)confirm:(NSString *)command
{
	if ([command hasPrefix:@"bt owner "]) {
		NSString *to = [command substringFromIndex:9];
		if (![confirm_setting(@"ConfirmBluetooth", "XNU_USB_CONFIRM_BLUETOOTH", @"none") isEqualToString:@"all"])
			return YES;
		NSString *err = nil;
		NSDictionary *bt = host_command(kBTPort, @"status", &err);
		if ([bt[@"owner"] isEqualToString:to])
			return YES;
		return [to isEqualToString:@"linux"]
			       ? ask(L(@"Give Bluetooth to Linux?", @"把蓝牙交给 Linux？"),
				     L(@"Bluetooth devices connected to the Mac disconnect.", @"连在 Mac 上的蓝牙设备会断开。"), L(@"Give to Linux", @"交给 Linux"))
			       : ask(L(@"Give Bluetooth to the Mac?", @"把蓝牙交给 Mac？"),
				     L(@"Bluetooth devices connected to Linux disconnect.", @"连在 Linux 上的蓝牙设备会断开。"), L(@"Give to the Mac", @"交给 Mac"));
	}
	BOOL attach = [command hasPrefix:@"attach "];
	if (!attach && ![command hasPrefix:@"detach "])
		return YES;
	NSString *setting = attach ? confirm_setting(@"ConfirmPassThrough", "XNU_USB_CONFIRM_PASS_THROUGH", @"storage")
				   : confirm_setting(@"ConfirmGiveBack", "XNU_USB_CONFIRM_GIVE_BACK", @"storage");
	if ([setting isEqualToString:@"none"])
		return YES;
	NSString *busid = [command substringFromIndex:7];
	NSString *err = nil;
	NSDictionary *status = usb_command(@"list", &err);
	for (NSDictionary *d in status[@"devices"]) {
		if (![d[@"busid"] isEqualToString:busid])
			continue;
		BOOL onMac = [d[@"state"] isEqualToString:@"attached"];
		if (attach == onMac || !wants_confirm(setting, [d[@"storage"] boolValue]))
			return YES;
		if (attach)
			return ask([NSString stringWithFormat:L(@"Pass %@ through to the Mac?", @"把 %@ 直通到 Mac？"), d[@"name"]],
				   L(@"Linux loses it as if it were unplugged: unmount it there first.", @"Linux 那边就像直接拔掉：先在 Linux 上卸载它。"),
				   L(@"Pass Through", @"直通"));
		return ask([NSString stringWithFormat:L(@"Give %@ back to Linux?", @"把 %@ 收回到 Linux？"), d[@"name"]],
			   L(@"The Mac loses it as if it were unplugged: eject it first.", @"Mac 这边就像直接拔掉：先推出它。"), L(@"Give Back", @"收回"));
	}
	return YES;
}

/* Opened again (Launchpad, Spotlight, the Finder, `open -b`) while it runs: show the menu. */
- (BOOL)applicationShouldHandleReopen:(NSApplication *)app hasVisibleWindows:(BOOL)visible
{
	(void)app;
	(void)visible;
	[self.item.button performClick:nil];
	return NO;
}

- (void)quit:(id)sender
{
	(void)sender;
	[NSApp terminate:nil];
}

@end

int main(void)
{
	@autoreleasepool {
		refresh_language();
		/* One menu: launchd's copy at login and one opened from the Finder would otherwise both run. */
		NSRunningApplication *me = [NSRunningApplication currentApplication];
		for (NSRunningApplication *other in [NSRunningApplication runningApplicationsWithBundleIdentifier:@"local.xnulinux.toolbox"])
			if (other.processIdentifier != me.processIdentifier && !other.terminated)
				return 0;
		NSApplication *app = [NSApplication sharedApplication];
		app.activationPolicy = NSApplicationActivationPolicyAccessory;
		Agent *agent = [[Agent alloc] init];
		app.delegate = agent;
		[app run];
	}
	return 0;
}
