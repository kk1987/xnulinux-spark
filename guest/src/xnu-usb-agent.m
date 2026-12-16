/*
 * xnu-usb-agent.m — menu bar switch for the USB devices the host passes through to this guest.
 *
 * Talks to the host's sing-usbip passthrough policy (xnu-usbip.service, run --policy) over its TCP control
 * port, 192.168.77.1:3241: one command per line, one JSON status line back (see sing-usbip
 * cmd/sing-usbip/control_linux.go). The menu is rebuilt from a fresh "list" every time it opens.
 *
 *   - each device on the host's external ports, checked while it is passed through; its submenu passes it
 *     through or takes it back by hand (until it is unplugged) and sets its rule: always, never, or the default
 *   - Default: on, off, or auto (pass a device through if the viewer has the focus, fullscreen or not, when it is plugged in)
 *   - Internal devices (fixed ports: the camera, Bluetooth): off the main list unless allowed here
 *
 * Menu text is English, or Chinese when the first preferred language in System Settings is Chinese; it follows a
 * change of that setting the next time the menu opens.
 *
 * Build on the macOS guest:
 *   clang -O2 -Wall -Wextra -fobjc-arc -framework AppKit xnu-usb-agent.m -o /usr/local/bin/xnu-usb-agent
 * Runs as the LaunchAgent local.xnulinux.xnu-usb (guest/LaunchAgents/).
 */

#import <AppKit/AppKit.h>
#import <arpa/inet.h>
#import <netinet/in.h>
#import <sys/socket.h>
#import <sys/time.h>
#import <unistd.h>

static NSString *const kHost = @"192.168.77.1";
static const int kPort = 3241;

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

/* Send one command, return the parsed reply (nil and *err on failure). Blocks for at most ~2 s. */
static NSDictionary *usb_command(NSString *command, NSString **err)
{
	int fd = socket(AF_INET, SOCK_STREAM, 0);
	if (fd < 0) {
		*err = @"socket failed";
		return nil;
	}
	struct timeval tv = { .tv_sec = 2 };
	setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
	setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
	struct sockaddr_in sa = { .sin_family = AF_INET, .sin_port = htons(kPort) };
	inet_pton(AF_INET, kHost.UTF8String, &sa.sin_addr);
	if (connect(fd, (struct sockaddr *)&sa, sizeof(sa)) < 0) {
		close(fd);
		*err = [NSString stringWithFormat:L(@"Cannot reach the host at %@:%d", @"连不上宿主 %@:%d"), kHost, kPort];
		return nil;
	}
	NSData *line = [[command stringByAppendingString:@"\n"] dataUsingEncoding:NSUTF8StringEncoding];
	if (write(fd, line.bytes, line.length) != (ssize_t)line.length) {
		close(fd);
		*err = L(@"Send failed", @"发送失败");
		return nil;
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

@interface Agent : NSObject <NSApplicationDelegate, NSMenuDelegate>
@property(strong) NSStatusItem *item;
@property(strong) NSMenu *menu;
@end

@implementation Agent

- (void)applicationDidFinishLaunching:(NSNotification *)note
{
	(void)note;
	self.item = [[NSStatusBar systemStatusBar] statusItemWithLength:NSVariableStatusItemLength];
	NSImage *image = [NSImage imageWithSystemSymbolName:@"cable.connector" accessibilityDescription:L(@"USB Passthrough", @"USB 直通")];
	image.template = YES;
	self.item.button.image = image;
	self.item.button.toolTip = L(@"USB Passthrough", @"USB 直通");
	self.menu = [[NSMenu alloc] init];
	self.menu.delegate = self;
	self.menu.autoenablesItems = NO;
	self.item.menu = self.menu;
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

static NSString *default_label(NSString *def)
{
	if ([def isEqualToString:@"on"])
		return L(@"Pass Through", @"直通");
	if ([def isEqualToString:@"off"])
		return L(@"Keep on Linux", @"不直通");
	return L(@"Auto", @"自动");
}

static NSString *state_label(NSDictionary *d)
{
	NSString *state = d[@"state"];
	if ([state isEqualToString:@"attached"])
		return L(@"On the Mac", @"在 Mac 上");
	if ([state isEqualToString:@"exported"])
		return L(@"Released, waiting for the Mac", @"已让出，等 Mac 接入");
	return L(@"On Linux", @"在 Linux 上");
}

- (void)menuNeedsUpdate:(NSMenu *)menu
{
	refresh_language();
	self.item.button.toolTip = L(@"USB Passthrough", @"USB 直通");
	[menu removeAllItems];
	NSString *err = nil;
	NSDictionary *status = usb_command(@"list", &err);
	if (!status) {
		[menu addItem:note_item(err)];
		[menu addItem:[NSMenuItem separatorItem]];
		[menu addItem:item_with(L(@"Quit", @"退出"), @selector(quit:), self, nil)];
		return;
	}
	NSString *def = status[@"default"];
	NSArray *devices = status[@"devices"];
	NSMutableArray *internal = [NSMutableArray array];
	int shown = 0;
	for (NSDictionary *d in devices) {
		if ([d[@"fixed"] boolValue])
			[internal addObject:d];
		if (![d[@"eligible"] boolValue])
			continue;
		[menu addItem:[self deviceItem:d defaultMode:def]];
		shown++;
	}
	if (shown == 0)
		[menu addItem:note_item(L(@"No USB devices on the external ports", @"外接口上没有 USB 设备"))];
	[menu addItem:[NSMenuItem separatorItem]];

	NSMenuItem *defItem = [[NSMenuItem alloc] initWithTitle:[NSString stringWithFormat:L(@"Default: %@", @"默认：%@"), default_label(def)]
							 action:NULL keyEquivalent:@""];
	NSMenu *defMenu = [[NSMenu alloc] init];
	defMenu.autoenablesItems = NO;
	NSArray *modes = @[ @[ @"auto", L(@"Auto (pass through if the Mac is in front when plugged in)", @"自动（插入时 Mac 在前台就直通）") ],
			    @[ @"on", default_label(@"on") ], @[ @"off", default_label(@"off") ] ];
	for (NSArray *m in modes) {
		NSMenuItem *it = item_with(m[1], @selector(run:), self, [@"default " stringByAppendingString:m[0]]);
		it.state = [def isEqualToString:m[0]] ? NSControlStateValueOn : NSControlStateValueOff;
		[defMenu addItem:it];
	}
	[defMenu addItem:[NSMenuItem separatorItem]];
	[defMenu addItem:note_item([status[@"viewer"] boolValue] ? L(@"The Mac is in front now", @"现在 Mac 在前台") : L(@"The Mac is not in front now", @"现在 Mac 不在前台"))];
	defItem.submenu = defMenu;
	[menu addItem:defItem];

	if (internal.count) {
		NSMenuItem *inItem = [[NSMenuItem alloc] initWithTitle:L(@"Internal Devices", @"内置设备") action:NULL keyEquivalent:@""];
		NSMenu *inMenu = [[NSMenu alloc] init];
		inMenu.autoenablesItems = NO;
		[inMenu addItem:note_item(L(@"Checked ones join the list above; the default does not apply to them", @"勾选后出现在上面的列表里，不跟随默认"))];
		for (NSDictionary *d in internal) {
			BOOL allowed = [d[@"allowed"] boolValue];
			NSString *cmd = [NSString stringWithFormat:@"allow %@ %@", d[@"busid"], allowed ? @"off" : @"on"];
			NSMenuItem *it = item_with([NSString stringWithFormat:@"%@ (%@)", d[@"name"], d[@"key"]], @selector(run:), self, cmd);
			it.state = allowed ? NSControlStateValueOn : NSControlStateValueOff;
			[inMenu addItem:it];
		}
		inItem.submenu = inMenu;
		[menu addItem:inItem];
	}
	[menu addItem:[NSMenuItem separatorItem]];
	[menu addItem:item_with(L(@"Quit", @"退出"), @selector(quit:), self, nil)];
}

- (NSMenuItem *)deviceItem:(NSDictionary *)d defaultMode:(NSString *)def
{
	BOOL pass = [d[@"pass"] boolValue];
	NSString *busid = d[@"busid"];
	NSString *rule = d[@"rule"];
	NSMenuItem *top = [[NSMenuItem alloc] initWithTitle:d[@"name"] action:NULL keyEquivalent:@""];
	top.state = pass ? NSControlStateValueOn : NSControlStateValueOff;
	NSMenu *sub = [[NSMenu alloc] init];
	sub.autoenablesItems = NO;

	NSMenuItem *toggle = item_with(pass ? L(@"Give Back to Linux", @"收回到 Linux") : L(@"Pass Through to the Mac", @"直通到 Mac"), @selector(run:), self,
				       [NSString stringWithFormat:@"%@ %@", pass ? @"detach" : @"attach", busid]);
	[sub addItem:toggle];
	if ([d[@"override"] boolValue])
		[sub addItem:note_item(L(@"(set by hand until it is unplugged)", @"（这次插入手动设的，拔掉就失效）"))];
	[sub addItem:[NSMenuItem separatorItem]];

	NSString *followTitle = [d[@"fixed"] boolValue] ? L(@"Not Set (internal device: by hand only)", @"不配置（内置设备：只手动直通）")
							: [NSString stringWithFormat:L(@"Not Set (default: %@)", @"不配置（默认：%@）"), default_label(def)];
	NSArray *rules = @[ @[ @"always", L(@"Always Pass Through", @"总是直通") ], @[ @"never", L(@"Never Pass Through", @"从不直通") ], @[ @"none", followTitle ] ];
	for (NSArray *r in rules) {
		NSMenuItem *it = item_with(r[1], @selector(run:), self, [NSString stringWithFormat:@"rule %@ %@", busid, r[0]]);
		BOOL on = [r[0] isEqualToString:@"none"] ? rule.length == 0 : [rule isEqualToString:r[0]];
		it.state = on ? NSControlStateValueOn : NSControlStateValueOff;
		[sub addItem:it];
	}
	[sub addItem:[NSMenuItem separatorItem]];
	[sub addItem:note_item([NSString stringWithFormat:L(@"%@ · port %@ · %@", @"%@ · 端口 %@ · %@"), d[@"key"], busid, state_label(d)])];
	if ([d[@"rule_key"] length] && ![d[@"rule_key"] isEqualToString:d[@"key"]])
		[sub addItem:note_item([NSString stringWithFormat:L(@"Rule set for the model %@", @"规则按型号 %@"), d[@"rule_key"]])];
	top.submenu = sub;
	return top;
}

- (void)run:(NSMenuItem *)sender
{
	NSString *command = sender.representedObject;
	if ([command hasPrefix:@"detach "]) {
		NSString *busid = [command substringFromIndex:7];
		NSString *err = nil;
		NSDictionary *status = usb_command(@"list", &err);
		for (NSDictionary *d in status[@"devices"]) {
			if (![d[@"busid"] isEqualToString:busid] || ![d[@"state"] isEqualToString:@"attached"])
				continue;
			NSAlert *alert = [[NSAlert alloc] init];
			alert.messageText = [NSString stringWithFormat:L(@"Give %@ back to Linux?", @"把 %@ 收回到 Linux？"), d[@"name"]];
			alert.informativeText = L(@"It is in use on the Mac. Giving it back is like unplugging it: apps using it lose it.", @"它现在接在 Mac 上，收回就像拔掉一样：正在用它的程序会断开。");
			[alert addButtonWithTitle:L(@"Give Back", @"收回")];
			[alert addButtonWithTitle:L(@"Cancel", @"取消")];
			[NSApp activateIgnoringOtherApps:YES];
			if ([alert runModal] != NSAlertFirstButtonReturn)
				return;
		}
	}
	NSString *err = nil;
	if (!usb_command(command, &err)) {
		NSAlert *alert = [[NSAlert alloc] init];
		alert.messageText = L(@"USB Passthrough", @"USB 直通");
		alert.informativeText = err;
		[NSApp activateIgnoringOtherApps:YES];
		[alert runModal];
	}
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
		NSApplication *app = [NSApplication sharedApplication];
		app.activationPolicy = NSApplicationActivationPolicyAccessory;
		Agent *agent = [[Agent alloc] init];
		app.delegate = agent;
		[app run];
	}
	return 0;
}
