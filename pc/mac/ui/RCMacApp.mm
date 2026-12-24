// Native AppKit front end for the macOS streamer. Reuses App, settings, the
// AXRB bridge and the platform capture/encode path; this file is only the
// window, menu bar item, first-launch permission flow and log view.
#import "RCMacApp.h"

#import <ApplicationServices/ApplicationServices.h>
#import <CoreGraphics/CoreGraphics.h>

#include <algorithm>
#include <cstring>
#include <fstream>
#include <sstream>
#include <string>

#include "app.h"
#include "platform/posix/platform_main.h"
#include "settings.h"
#include "util.h"
#include "version.h"

using namespace rcs;

namespace {

NSColor* RCBg() { return [NSColor colorWithCalibratedRed:0.067 green:0.067 blue:0.094 alpha:1]; }
NSColor* RCCard() { return [NSColor colorWithCalibratedRed:0.11 green:0.11 blue:0.15 alpha:1]; }
NSColor* RCAccent() { return [NSColor colorWithCalibratedRed:0.310 green:0.820 blue:1.0 alpha:1]; }
NSColor* RCMuted() { return [NSColor colorWithCalibratedWhite:0.72 alpha:1]; }
NSColor* RCGood() { return [NSColor colorWithCalibratedRed:0.29 green:0.87 blue:0.50 alpha:1]; }
NSColor* RCWarn() { return [NSColor colorWithCalibratedRed:1 green:0.72 blue:0.30 alpha:1]; }

NSString* NS(const std::string& s) {
    return s.empty() ? @"" : [NSString stringWithUTF8String:s.c_str()] ?: @"";
}

std::string Cpp(NSString* s) { return s.UTF8String ? std::string(s.UTF8String) : std::string(); }

NSString* JString(const json& j, const char* key, NSString* fallback = @"") {
    if (!j.is_object() || !j.contains(key)) return fallback;
    const auto& v = j[key];
    if (v.is_string()) return NS(v.get<std::string>());
    if (v.is_number_integer()) return [NSString stringWithFormat:@"%lld", (long long)v.get<int64_t>()];
    if (v.is_number_float()) return [NSString stringWithFormat:@"%.1f", v.get<double>()];
    if (v.is_boolean()) return v.get<bool>() ? @"yes" : @"no";
    return fallback;
}

double JNum(const json& j, const char* key, double fallback = 0) {
    if (!j.is_object() || !j.contains(key) || !j[key].is_number()) return fallback;
    return j[key].get<double>();
}

std::filesystem::path SetupPath() { return DataDir() / "macos-setup.json"; }

json LoadSetup() {
    std::ifstream in(SetupPath());
    if (!in) return json::object();
    try {
        json j;
        in >> j;
        return j.is_object() ? j : json::object();
    } catch (...) {
        return json::object();
    }
}

void SaveSetup(const json& j) { WriteFileAtomic(SetupPath(), j.dump(2)); }

bool EnvFlag(const char* name) {
    const char* v = std::getenv(name);
    return v && *v && std::strcmp(v, "0") != 0;
}

NSTextField* MakeLabel(NSString* text, CGFloat size, NSColor* color, BOOL bold) {
    NSTextField* f = [NSTextField labelWithString:text ?: @""];
    f.font = bold ? [NSFont systemFontOfSize:size weight:NSFontWeightSemibold]
                  : [NSFont systemFontOfSize:size];
    f.textColor = color;
    f.backgroundColor = NSColor.clearColor;
    f.drawsBackground = NO;
    f.translatesAutoresizingMaskIntoConstraints = NO;
    return f;
}

NSButton* MakeButton(NSString* title, id target, SEL action) {
    NSButton* b = [NSButton buttonWithTitle:title target:target action:action];
    b.bezelStyle = NSBezelStyleRounded;
    b.translatesAutoresizingMaskIntoConstraints = NO;
    return b;
}

NSBox* MakeCard() {
    NSBox* box = [[NSBox alloc] initWithFrame:NSZeroRect];
    box.boxType = NSBoxCustom;
    box.fillColor = RCCard();
    box.borderColor = [NSColor colorWithCalibratedWhite:1 alpha:0.06];
    box.borderWidth = 1;
    box.cornerRadius = 10;
    box.titlePosition = NSNoTitle;
    box.translatesAutoresizingMaskIntoConstraints = NO;
    return box;
}

NSImage* LoadBundleImage(NSString* name) {
    NSString* path = [[NSBundle mainBundle] pathForResource:name ofType:nil];
    if (!path) {
        // Developer build: look next to the source assets.
        NSString* fallback = [[[NSBundle mainBundle] bundlePath]
            stringByAppendingPathComponent:[@"Contents/Resources/" stringByAppendingString:name]];
        path = fallback;
    }
    if (path && [[NSFileManager defaultManager] fileExistsAtPath:path])
        return [[NSImage alloc] initWithContentsOfFile:path];
    return nil;
}

}  // namespace

@interface RCAppDelegate ()
@property(nonatomic, strong) NSWindow* window;
@property(nonatomic, strong) NSStatusItem* statusItem;
@property(nonatomic, strong) NSMenu* statusMenu;
@property(nonatomic, strong) NSMenuItem* statusHeadsetItem;
@property(nonatomic, strong) NSMenuItem* statusStreamItem;
@property(nonatomic, strong) NSTextField* headline;
@property(nonatomic, strong) NSTextField* subline;
@property(nonatomic, strong) NSTextField* headsetValue;
@property(nonatomic, strong) NSTextField* codecValue;
@property(nonatomic, strong) NSTextField* bitrateValue;
@property(nonatomic, strong) NSTextField* fpsValue;
@property(nonatomic, strong) NSTextField* latencyValue;
@property(nonatomic, strong) NSTextField* permissionValue;
@property(nonatomic, strong) NSTextField* trustedValue;
@property(nonatomic, strong) NSView* approvalBar;
@property(nonatomic, strong) NSLayoutConstraint* approvalHeight;
@property(nonatomic, strong) NSTextField* approvalLabel;
@property(nonatomic, strong) NSTextView* logView;
@property(nonatomic, strong) NSButton* startButton;
@property(nonatomic, strong) NSButton* stopButton;
@property(nonatomic, strong) NSButton* disconnectButton;
@property(nonatomic, strong) NSTimer* tickTimer;
@property(nonatomic, strong) NSWindow* setupWindow;
@property(nonatomic, copy) NSString* pendingDeviceId;
@property(nonatomic, assign) BOOL serviceRunning;
@property(nonatomic, assign) BOOL quitting;
@property(nonatomic, assign) BOOL startMinimized;
@end

@implementation RCAppDelegate

- (void)applicationDidFinishLaunching:(NSNotification*)note {
    (void)note;
    for (NSString* arg in NSProcessInfo.processInfo.arguments) {
        if ([arg isEqualToString:@"--minimized"]) self.startMinimized = YES;
    }

    [self buildMainMenu];
    [self buildWindow];
    [self installStatusItem];

    if (![self runFirstLaunchIfNeeded]) {
        // Setup asked to relaunch from Applications.
        return;
    }

    if (!PreparePlatform()) {
        [self alert:@"RinCast could not start" text:@"The Mac platform layer failed to initialise."];
        [NSApp terminate:nil];
        return;
    }
    [self startService];

    if (!self.startMinimized) [self showWindow:nil];

    self.tickTimer = [NSTimer scheduledTimerWithTimeInterval:1.0
                                                      target:self
                                                    selector:@selector(tick:)
                                                    userInfo:nil
                                                     repeats:YES];
    [[NSRunLoop mainRunLoop] addTimer:self.tickTimer forMode:NSRunLoopCommonModes];
    [self refreshUi];
}

- (BOOL)applicationShouldTerminateAfterLastWindowClosed:(NSApplication*)sender {
    (void)sender;
    return NO;
}

- (BOOL)applicationShouldHandleReopen:(NSApplication*)sender hasVisibleWindows:(BOOL)flag {
    (void)sender;
    if (!flag) [self showWindow:nil];
    return YES;
}

- (NSApplicationTerminateReply)applicationShouldTerminate:(NSApplication*)sender {
    (void)sender;
    self.quitting = YES;
    return NSTerminateNow;
}

- (void)applicationWillTerminate:(NSNotification*)note {
    (void)note;
    [self.tickTimer invalidate];
    if (self.serviceRunning) {
        App::Get().SetUiSink(nullptr);
        App::Get().Shutdown();
        self.serviceRunning = NO;
    }
}

- (BOOL)windowShouldClose:(NSWindow*)sender {
    if (sender == self.setupWindow) return YES;
    if (self.quitting) return YES;
    [sender orderOut:nil];
    return NO;
}

#pragma mark - Service

- (void)startService {
    if (self.serviceRunning) return;
    if (!App::Get().Init()) {
        [self alert:@"RinCast Streamer could not start"
               text:@"Is another copy running? Quit the other RinCast or rincast-streamer first."];
        return;
    }
    __weak RCAppDelegate* weakSelf = self;
    App::Get().SetUiSink([weakSelf](const std::string& text) {
        NSString* copy = NS(text);
        dispatch_async(dispatch_get_main_queue(), ^{
            [weakSelf handleUiJson:copy];
        });
    });
    App::Get().ShowWindowRequest = [weakSelf] {
        dispatch_async(dispatch_get_main_queue(), ^{
            [weakSelf showWindow:nil];
        });
    };
    self.serviceRunning = YES;
    [self appendLogLine:@"Streamer started."];
    [self refreshUi];
}

- (void)stopService {
    if (!self.serviceRunning) return;
    App::Get().SetUiSink(nullptr);
    App::Get().Shutdown();
    self.serviceRunning = NO;
    self.pendingDeviceId = nil;
    self.approvalBar.hidden = YES;
    self.approvalHeight.constant = 0;
    [self appendLogLine:@"Streamer stopped."];
    [self refreshUi];
}

- (void)handleUiJson:(NSString*)text {
    json m;
    try {
        m = json::parse(Cpp(text));
    } catch (...) {
        return;
    }
    const std::string type = m.value("type", "");
    if (type == "approval") {
#ifndef NDEBUG
        // For automated tests, in debug builds only: an approved headset sees the screen and has the
        // mouse and keyboard, so in a release only the user can allow one.
        const char* autoApprove = std::getenv("RINCAST_AUTO_APPROVE");
        if (autoApprove && *autoApprove) {
            const bool remember = std::strcmp(autoApprove, "once") != 0;
            App::Get().HandleUiMessage(
                json{{"type", "approve"}, {"deviceId", m.value("deviceId", "")}, {"remember", remember}}.dump());
            [self appendLogLine:[NSString stringWithFormat:@"Auto-approved %@.", JString(m, "deviceName", @"headset")]];
            return;
        }
#endif
        self.pendingDeviceId = JString(m, "deviceId");
        self.approvalLabel.stringValue =
            [NSString stringWithFormat:@"%@ (%@) at %@ wants to connect.",
                                       JString(m, "deviceName", @"A headset"), JString(m, "model"),
                                       JString(m, "address")];
        self.approvalBar.hidden = NO;
        self.approvalHeight.constant = 52;
        [self showWindow:nil];
    } else if (type == "approvalEnded") {
        self.pendingDeviceId = nil;
        self.approvalBar.hidden = YES;
        self.approvalHeight.constant = 0;
    } else if (type == "session") {
        [self refreshUi];
    } else if (type == "stats") {
        [self applyState:App::Get().StateJson()];
    }
}

#pragma mark - First launch

- (BOOL)runningFromDiskImage {
    NSString* path = NSBundle.mainBundle.bundlePath;
    return [path hasPrefix:@"/Volumes/"];
}

- (BOOL)runningFromApplications {
    NSString* path = NSBundle.mainBundle.bundlePath;
    return [path hasPrefix:@"/Applications/"] || [path hasPrefix:[NSHomeDirectory() stringByAppendingString:@"/Applications/"]];
}

- (BOOL)screenRecordingAllowed {
    return CGPreflightScreenCaptureAccess();
}

- (BOOL)accessibilityAllowed {
    return AXIsProcessTrusted();
}

- (BOOL)runFirstLaunchIfNeeded {
    if (EnvFlag("RINCAST_SKIP_SETUP")) return YES;
    json setup = LoadSetup();
    const bool done = setup.value("completed", false);
    const bool needCopy = [self runningFromDiskImage];
    const bool needPerms = ![self screenRecordingAllowed] || ![self accessibilityAllowed];
    // Remember that setup ran. Missing TCC grants stay visible on the main window;
    // the welcome sheet only returns when the app is still running from the DMG.
    if (done && !needCopy) return YES;
    [self showSetupWindowCopy:![self runningFromApplications] permissions:needPerms];
    return YES;
}

- (void)showSetupWindowCopy:(BOOL)needCopy permissions:(BOOL)needPerms {
    NSRect frame = NSMakeRect(0, 0, 540, 460);
    self.setupWindow = [[NSWindow alloc] initWithContentRect:frame
                                                   styleMask:NSWindowStyleMaskTitled | NSWindowStyleMaskClosable
                                                     backing:NSBackingStoreBuffered
                                                       defer:NO];
    self.setupWindow.title = @"Set up RinCast";
    self.setupWindow.delegate = self;
    self.setupWindow.restorable = NO;
    self.setupWindow.releasedWhenClosed = NO;  // the property owns it; closing would release it once more
    self.setupWindow.backgroundColor = RCBg();
    self.setupWindow.appearance = [NSAppearance appearanceNamed:NSAppearanceNameDarkAqua];
    [self.setupWindow center];

    NSView* root = self.setupWindow.contentView;
    root.wantsLayer = YES;
    root.layer.backgroundColor = RCBg().CGColor;

    auto wrap = [](NSTextField* f) {
        f.maximumNumberOfLines = 0;
        f.lineBreakMode = NSLineBreakByWordWrapping;
        f.preferredMaxLayoutWidth = 460;
        [f setContentCompressionResistancePriority:NSLayoutPriorityDefaultLow
                                    forOrientation:NSLayoutConstraintOrientationHorizontal];
        return f;
    };

    NSTextField* title = MakeLabel(@"Welcome to RinCast", 22, NSColor.whiteColor, YES);
    NSTextField* body = wrap(MakeLabel(
        @"RinCast streams this Mac to a Quest or PICO headset. Nothing extra needs installing: "
         "the app already contains the streamer. Two privacy permissions are required for desktop "
         "streaming, and they can only be granted by you.",
        13, RCMuted(), NO));

    NSString* loc = [self runningFromDiskImage]
                        ? @"This copy is running from the disk image. Copy it to Applications so permissions stick."
                        : ([self runningFromApplications] ? @"RinCast is running from Applications."
                                                          : @"For a normal install, keep RinCast in Applications.");
    NSTextField* locLabel = wrap(MakeLabel(loc, 13, RCWarn(), NO));

    NSString* perm = [NSString
        stringWithFormat:@"Screen Recording: %@\nAccessibility: %@",
                         [self screenRecordingAllowed] ? @"allowed" : @"needed for desktop capture",
                         [self accessibilityAllowed] ? @"allowed" : @"needed for headset mouse and keyboard"];
    NSTextField* permLabel = wrap(MakeLabel(perm, 13, NSColor.whiteColor, NO));

    NSButton* copyBtn = MakeButton(@"Copy to Applications", self, @selector(copyToApplications:));
    copyBtn.hidden = !needCopy;
    NSButton* screenBtn = MakeButton(@"Allow Screen Recording", self, @selector(requestScreen:));
    NSButton* axBtn = MakeButton(@"Allow Accessibility", self, @selector(requestAccessibility:));
    NSButton* doneBtn = MakeButton(@"Continue", self, @selector(finishSetup:));
    doneBtn.keyEquivalent = @"\r";

    NSStackView* buttons = [NSStackView stackViewWithViews:@[ screenBtn, axBtn ]];
    buttons.orientation = NSUserInterfaceLayoutOrientationHorizontal;
    buttons.spacing = 8;
    buttons.translatesAutoresizingMaskIntoConstraints = NO;

    NSStackView* stack = [NSStackView stackViewWithViews:@[ title, body, locLabel, permLabel, copyBtn, buttons, doneBtn ]];
    stack.orientation = NSUserInterfaceLayoutOrientationVertical;
    stack.alignment = NSLayoutAttributeLeading;
    stack.spacing = 12;
    stack.translatesAutoresizingMaskIntoConstraints = NO;
    [root addSubview:stack];

    [NSLayoutConstraint activateConstraints:@[
        [stack.topAnchor constraintEqualToAnchor:root.topAnchor constant:24],
        [stack.leadingAnchor constraintEqualToAnchor:root.leadingAnchor constant:24],
        [stack.trailingAnchor constraintEqualToAnchor:root.trailingAnchor constant:-24],
        [stack.bottomAnchor constraintLessThanOrEqualToAnchor:root.bottomAnchor constant:-20],
        [body.widthAnchor constraintEqualToAnchor:stack.widthAnchor],
        [locLabel.widthAnchor constraintEqualToAnchor:stack.widthAnchor],
        [permLabel.widthAnchor constraintEqualToAnchor:stack.widthAnchor],
    ]];
    (void)needPerms;
    [self.setupWindow makeKeyAndOrderFront:nil];
    [self.setupWindow orderFrontRegardless];
    [NSApp activateIgnoringOtherApps:YES];
}

- (void)copyToApplications:(id)sender {
    (void)sender;
    NSString* src = NSBundle.mainBundle.bundlePath;
    NSString* destDir = @"/Applications";
    if (![[NSFileManager defaultManager] isWritableFileAtPath:destDir])
        destDir = [NSHomeDirectory() stringByAppendingPathComponent:@"Applications"];
    NSFileManager* files = [NSFileManager defaultManager];
    [files createDirectoryAtPath:destDir withIntermediateDirectories:YES attributes:nil error:nil];
    NSString* dest = [destDir stringByAppendingPathComponent:@"RinCast.app"];
    if ([src.stringByStandardizingPath isEqualToString:dest.stringByStandardizingPath]) return;  // it is this one
    // The copy is complete before it takes the place of an older one: if it fails, that one stays.
    NSString* fresh = [destDir stringByAppendingPathComponent:@".RinCast-copy.app"];
    [files removeItemAtPath:fresh error:nil];  // of a copy that was interrupted
    NSError* err = nil;
    BOOL copied = [files copyItemAtPath:src toPath:fresh error:&err];
    if (copied && [files fileExistsAtPath:dest])
        copied = [files replaceItemAtURL:[NSURL fileURLWithPath:dest]
                           withItemAtURL:[NSURL fileURLWithPath:fresh]
                          backupItemName:nil
                                 options:0
                        resultingItemURL:nil
                                   error:&err];
    else if (copied)
        copied = [files moveItemAtPath:fresh toPath:dest error:&err];
    if (!copied) {
        [self alert:@"Could not copy RinCast" text:err.localizedDescription ?: @"Unknown error"];
        return;
    }
    json setup = LoadSetup();
    setup["copiedToApplications"] = true;
    SaveSetup(setup);
    // Once this one has quit: two can't use the streamer's port.
    NSString* wait = @"while /bin/kill -0 \"$1\" 2>/dev/null; do /bin/sleep 0.2; done; exec /usr/bin/open \"$2\"";
    NSString* pid = [NSString stringWithFormat:@"%d", NSProcessInfo.processInfo.processIdentifier];
    NSTask* task = [NSTask launchedTaskWithLaunchPath:@"/bin/sh" arguments:@[ @"-c", wait, @"sh", pid, dest ]];
    (void)task;
    self.quitting = YES;
    [NSApp terminate:nil];
}

- (void)requestScreen:(id)sender {
    (void)sender;
    CGRequestScreenCaptureAccess();
    [[NSWorkspace sharedWorkspace]
        openURL:[NSURL URLWithString:@"x-apple.systempreferences:com.apple.preference.security?Privacy_ScreenCapture"]];
}

- (void)requestAccessibility:(id)sender {
    (void)sender;
    NSDictionary* opts = @{(__bridge id)kAXTrustedCheckOptionPrompt : @YES};
    AXIsProcessTrustedWithOptions((__bridge CFDictionaryRef)opts);
    [[NSWorkspace sharedWorkspace]
        openURL:[NSURL URLWithString:@"x-apple.systempreferences:com.apple.preference.security?Privacy_Accessibility"]];
}

- (void)finishSetup:(id)sender {
    (void)sender;
    json setup = LoadSetup();
    setup["completed"] = true;
    setup["screenRecording"] = [self screenRecordingAllowed];
    setup["accessibility"] = [self accessibilityAllowed];
    SaveSetup(setup);
    [self.setupWindow close];
    self.setupWindow = nil;
}

#pragma mark - Window chrome

- (void)buildMainMenu {
    NSMenu* menubar = [NSMenu new];
    NSMenuItem* appItem = [NSMenuItem new];
    [menubar addItem:appItem];
    NSMenu* appMenu = [NSMenu new];
    [appMenu addItemWithTitle:@"About RinCast" action:@selector(orderFrontStandardAboutPanel:) keyEquivalent:@""];
    [appMenu addItem:[NSMenuItem separatorItem]];
    [appMenu addItemWithTitle:@"Show RinCast" action:@selector(showWindow:) keyEquivalent:@"0"];
    [appMenu addItemWithTitle:@"Open Logs" action:@selector(openLogs:) keyEquivalent:@"l"];
    [appMenu addItem:[NSMenuItem separatorItem]];
    [appMenu addItemWithTitle:@"Quit RinCast" action:@selector(quitApp:) keyEquivalent:@"q"];
    appItem.submenu = appMenu;
    NSApp.mainMenu = menubar;
}

- (void)installStatusItem {
    self.statusItem = [[NSStatusBar systemStatusBar] statusItemWithLength:NSVariableStatusItemLength];
    NSImage* icon = LoadBundleImage(@"MenuBarIcon.png");
    NSImage* icon2 = LoadBundleImage(@"MenuBarIcon@2x.png");
    if (icon2) {
        [icon addRepresentation:[icon2.representations firstObject]];
    }
    if (!icon) {
        icon = [NSImage imageWithSystemSymbolName:@"dot.radiowaves.left.and.right" accessibilityDescription:@"RinCast"];
    }
    [icon setTemplate:YES];
    icon.size = NSMakeSize(18, 18);
    self.statusItem.button.image = icon;
    self.statusItem.button.imagePosition = NSImageOnly;
    self.statusItem.button.toolTip = @"RinCast";
    self.statusItem.button.accessibilityTitle = @"RinCast";

    self.statusMenu = [NSMenu new];
    self.statusHeadsetItem = [self.statusMenu addItemWithTitle:@"Headset: none" action:nil keyEquivalent:@""];
    self.statusHeadsetItem.enabled = NO;
    self.statusStreamItem = [self.statusMenu addItemWithTitle:@"Streaming: idle" action:nil keyEquivalent:@""];
    self.statusStreamItem.enabled = NO;
    [self.statusMenu addItem:[NSMenuItem separatorItem]];
    [self.statusMenu addItemWithTitle:@"Show RinCast" action:@selector(showWindow:) keyEquivalent:@""];
    [self.statusMenu addItemWithTitle:@"Open Logs" action:@selector(openLogs:) keyEquivalent:@""];
    [self.statusMenu addItem:[NSMenuItem separatorItem]];
    [self.statusMenu addItemWithTitle:@"Quit RinCast" action:@selector(quitApp:) keyEquivalent:@""];
    for (NSMenuItem* item in self.statusMenu.itemArray) item.target = self;
    self.statusItem.menu = self.statusMenu;
}

- (void)buildWindow {
    NSRect frame = NSMakeRect(0, 0, 860, 620);
    self.window = [[NSWindow alloc] initWithContentRect:frame
                                              styleMask:NSWindowStyleMaskTitled | NSWindowStyleMaskClosable |
                                                        NSWindowStyleMaskMiniaturizable | NSWindowStyleMaskResizable
                                                backing:NSBackingStoreBuffered
                                                  defer:NO];
    self.window.title = @"RinCast Streamer";
    self.window.delegate = self;
    self.window.restorable = NO;
    self.window.minSize = NSMakeSize(720, 520);
    self.window.backgroundColor = RCBg();
    self.window.appearance = [NSAppearance appearanceNamed:NSAppearanceNameDarkAqua];
    self.window.releasedWhenClosed = NO;
    [self.window center];

    NSView* root = self.window.contentView;
    root.wantsLayer = YES;
    root.layer.backgroundColor = RCBg().CGColor;

    NSImageView* logo = [[NSImageView alloc] initWithFrame:NSZeroRect];
    logo.translatesAutoresizingMaskIntoConstraints = NO;
    logo.image = LoadBundleImage(@"AppIcon-512.png") ?: NSApp.applicationIconImage;
    logo.imageScaling = NSImageScaleProportionallyUpOrDown;

    self.headline = MakeLabel(@"RinCast Streamer", 22, NSColor.whiteColor, YES);
    self.subline = MakeLabel(@"Starting…", 13, RCMuted(), NO);

    self.startButton = MakeButton(@"Start", self, @selector(startClicked:));
    self.stopButton = MakeButton(@"Stop", self, @selector(stopClicked:));
    self.disconnectButton = MakeButton(@"Disconnect headset", self, @selector(disconnectClicked:));
    NSButton* logsBtn = MakeButton(@"Open logs", self, @selector(openLogs:));

    NSBox* statusCard = MakeCard();
    NSBox* streamCard = MakeCard();
    NSBox* headsetCard = MakeCard();

    NSTextField* statusTitle = MakeLabel(@"STATUS", 11, RCMuted(), YES);
    self.headsetValue = MakeLabel(@"No headset connected", 14, NSColor.whiteColor, NO);
    self.trustedValue = MakeLabel(@"Approved headsets: none yet", 12, RCMuted(), NO);
    self.trustedValue.maximumNumberOfLines = 3;
    self.permissionValue = MakeLabel(@"", 12, RCMuted(), NO);
    self.permissionValue.maximumNumberOfLines = 3;

    NSTextField* streamTitle = MakeLabel(@"STREAM", 11, RCMuted(), YES);
    self.codecValue = MakeLabel(@"Codec  —", 14, NSColor.whiteColor, NO);
    self.bitrateValue = MakeLabel(@"Bitrate  —", 14, NSColor.whiteColor, NO);
    self.fpsValue = MakeLabel(@"FPS  —", 14, NSColor.whiteColor, NO);
    self.latencyValue = MakeLabel(@"Latency  —", 14, NSColor.whiteColor, NO);

    NSTextField* logTitle = MakeLabel(@"LIVE LOG", 11, RCMuted(), YES);

    self.approvalBar = [[NSView alloc] initWithFrame:NSZeroRect];
    self.approvalBar.translatesAutoresizingMaskIntoConstraints = NO;
    self.approvalBar.wantsLayer = YES;
    self.approvalBar.layer.backgroundColor = [NSColor colorWithCalibratedRed:0.18 green:0.16 blue:0.08 alpha:1].CGColor;
    self.approvalBar.layer.cornerRadius = 8;
    self.approvalBar.hidden = YES;
    self.approvalLabel = MakeLabel(@"A headset wants to connect.", 13, NSColor.whiteColor, NO);
    NSButton* always = MakeButton(@"Allow always", self, @selector(approveAlways:));
    NSButton* once = MakeButton(@"Allow once", self, @selector(approveOnce:));
    NSButton* deny = MakeButton(@"Deny", self, @selector(denyHeadset:));
    [self.approvalBar addSubview:self.approvalLabel];
    [self.approvalBar addSubview:always];
    [self.approvalBar addSubview:once];
    [self.approvalBar addSubview:deny];

    NSScrollView* scroll = [[NSScrollView alloc] initWithFrame:NSZeroRect];
    scroll.translatesAutoresizingMaskIntoConstraints = NO;
    scroll.hasVerticalScroller = YES;
    scroll.borderType = NSNoBorder;
    scroll.drawsBackground = YES;
    scroll.backgroundColor = [NSColor colorWithCalibratedWhite:0.05 alpha:1];
    self.logView = [[NSTextView alloc] initWithFrame:NSMakeRect(0, 0, 800, 160)];
    self.logView.editable = NO;
    self.logView.backgroundColor = [NSColor colorWithCalibratedWhite:0.05 alpha:1];
    self.logView.textColor = [NSColor colorWithCalibratedWhite:0.85 alpha:1];
    self.logView.font = [NSFont monospacedSystemFontOfSize:11 weight:NSFontWeightRegular];
    self.logView.minSize = NSMakeSize(0, 0);
    self.logView.maxSize = NSMakeSize(CGFLOAT_MAX, CGFLOAT_MAX);
    self.logView.verticallyResizable = YES;
    self.logView.horizontallyResizable = NO;
    self.logView.autoresizingMask = NSViewWidthSizable;
    self.logView.textContainer.widthTracksTextView = YES;
    scroll.documentView = self.logView;

    for (NSView* v in @[
             logo, self.headline, self.subline, self.startButton, self.stopButton, self.disconnectButton, logsBtn,
             statusCard, streamCard, headsetCard, self.approvalBar, logTitle, scroll
         ])
        [root addSubview:v];
    for (NSView* v in @[ statusTitle, self.headsetValue, self.permissionValue ]) [statusCard addSubview:v];
    for (NSView* v in @[ streamTitle, self.codecValue, self.bitrateValue, self.fpsValue, self.latencyValue ])
        [streamCard addSubview:v];
    [headsetCard addSubview:self.trustedValue];

    [NSLayoutConstraint activateConstraints:@[
        [logo.leadingAnchor constraintEqualToAnchor:root.leadingAnchor constant:20],
        [logo.topAnchor constraintEqualToAnchor:root.topAnchor constant:18],
        [logo.widthAnchor constraintEqualToConstant:44],
        [logo.heightAnchor constraintEqualToConstant:44],
        [self.headline.leadingAnchor constraintEqualToAnchor:logo.trailingAnchor constant:12],
        [self.headline.topAnchor constraintEqualToAnchor:logo.topAnchor],
        [self.subline.leadingAnchor constraintEqualToAnchor:self.headline.leadingAnchor],
        [self.subline.topAnchor constraintEqualToAnchor:self.headline.bottomAnchor constant:2],

        [logsBtn.trailingAnchor constraintEqualToAnchor:root.trailingAnchor constant:-20],
        [logsBtn.centerYAnchor constraintEqualToAnchor:logo.centerYAnchor],
        [self.disconnectButton.trailingAnchor constraintEqualToAnchor:logsBtn.leadingAnchor constant:-8],
        [self.disconnectButton.centerYAnchor constraintEqualToAnchor:logo.centerYAnchor],
        [self.stopButton.trailingAnchor constraintEqualToAnchor:self.disconnectButton.leadingAnchor constant:-8],
        [self.stopButton.centerYAnchor constraintEqualToAnchor:logo.centerYAnchor],
        [self.startButton.trailingAnchor constraintEqualToAnchor:self.stopButton.leadingAnchor constant:-8],
        [self.startButton.centerYAnchor constraintEqualToAnchor:logo.centerYAnchor],

        [self.approvalBar.topAnchor constraintEqualToAnchor:logo.bottomAnchor constant:16],
        [self.approvalBar.leadingAnchor constraintEqualToAnchor:root.leadingAnchor constant:20],
        [self.approvalBar.trailingAnchor constraintEqualToAnchor:root.trailingAnchor constant:-20],
        (self.approvalHeight = [self.approvalBar.heightAnchor constraintEqualToConstant:0]),
        [self.approvalLabel.leadingAnchor constraintEqualToAnchor:self.approvalBar.leadingAnchor constant:12],
        [self.approvalLabel.centerYAnchor constraintEqualToAnchor:self.approvalBar.centerYAnchor],
        [deny.trailingAnchor constraintEqualToAnchor:self.approvalBar.trailingAnchor constant:-12],
        [deny.centerYAnchor constraintEqualToAnchor:self.approvalBar.centerYAnchor],
        [once.trailingAnchor constraintEqualToAnchor:deny.leadingAnchor constant:-8],
        [once.centerYAnchor constraintEqualToAnchor:self.approvalBar.centerYAnchor],
        [always.trailingAnchor constraintEqualToAnchor:once.leadingAnchor constant:-8],
        [always.centerYAnchor constraintEqualToAnchor:self.approvalBar.centerYAnchor],

        [statusCard.topAnchor constraintEqualToAnchor:self.approvalBar.bottomAnchor constant:14],
        [statusCard.leadingAnchor constraintEqualToAnchor:root.leadingAnchor constant:20],
        [statusCard.widthAnchor constraintEqualToAnchor:root.widthAnchor multiplier:0.48 constant:-24],
        [statusCard.heightAnchor constraintEqualToConstant:150],
        [streamCard.topAnchor constraintEqualToAnchor:statusCard.topAnchor],
        [streamCard.leadingAnchor constraintEqualToAnchor:statusCard.trailingAnchor constant:12],
        [streamCard.trailingAnchor constraintEqualToAnchor:root.trailingAnchor constant:-20],
        [streamCard.heightAnchor constraintEqualToAnchor:statusCard.heightAnchor],

        [statusTitle.topAnchor constraintEqualToAnchor:statusCard.topAnchor constant:12],
        [statusTitle.leadingAnchor constraintEqualToAnchor:statusCard.leadingAnchor constant:14],
        [self.headsetValue.topAnchor constraintEqualToAnchor:statusTitle.bottomAnchor constant:8],
        [self.headsetValue.leadingAnchor constraintEqualToAnchor:statusTitle.leadingAnchor],
        [self.headsetValue.trailingAnchor constraintEqualToAnchor:statusCard.trailingAnchor constant:-14],
        [self.permissionValue.topAnchor constraintEqualToAnchor:self.headsetValue.bottomAnchor constant:10],
        [self.permissionValue.leadingAnchor constraintEqualToAnchor:statusTitle.leadingAnchor],
        [self.permissionValue.trailingAnchor constraintEqualToAnchor:self.headsetValue.trailingAnchor],

        [streamTitle.topAnchor constraintEqualToAnchor:streamCard.topAnchor constant:12],
        [streamTitle.leadingAnchor constraintEqualToAnchor:streamCard.leadingAnchor constant:14],
        [self.codecValue.topAnchor constraintEqualToAnchor:streamTitle.bottomAnchor constant:8],
        [self.codecValue.leadingAnchor constraintEqualToAnchor:streamTitle.leadingAnchor],
        [self.bitrateValue.topAnchor constraintEqualToAnchor:self.codecValue.bottomAnchor constant:4],
        [self.bitrateValue.leadingAnchor constraintEqualToAnchor:streamTitle.leadingAnchor],
        [self.fpsValue.topAnchor constraintEqualToAnchor:self.bitrateValue.bottomAnchor constant:4],
        [self.fpsValue.leadingAnchor constraintEqualToAnchor:streamTitle.leadingAnchor],
        [self.latencyValue.topAnchor constraintEqualToAnchor:self.fpsValue.bottomAnchor constant:4],
        [self.latencyValue.leadingAnchor constraintEqualToAnchor:streamTitle.leadingAnchor],

        [headsetCard.topAnchor constraintEqualToAnchor:statusCard.bottomAnchor constant:12],
        [headsetCard.leadingAnchor constraintEqualToAnchor:statusCard.leadingAnchor],
        [headsetCard.trailingAnchor constraintEqualToAnchor:streamCard.trailingAnchor],
        [headsetCard.heightAnchor constraintEqualToConstant:64],
        [self.trustedValue.leadingAnchor constraintEqualToAnchor:headsetCard.leadingAnchor constant:14],
        [self.trustedValue.trailingAnchor constraintEqualToAnchor:headsetCard.trailingAnchor constant:-14],
        [self.trustedValue.centerYAnchor constraintEqualToAnchor:headsetCard.centerYAnchor],

        [logTitle.topAnchor constraintEqualToAnchor:headsetCard.bottomAnchor constant:16],
        [logTitle.leadingAnchor constraintEqualToAnchor:root.leadingAnchor constant:22],
        [scroll.topAnchor constraintEqualToAnchor:logTitle.bottomAnchor constant:6],
        [scroll.leadingAnchor constraintEqualToAnchor:root.leadingAnchor constant:20],
        [scroll.trailingAnchor constraintEqualToAnchor:root.trailingAnchor constant:-20],
        [scroll.bottomAnchor constraintEqualToAnchor:root.bottomAnchor constant:-18],
    ]];
}

#pragma mark - Refresh

- (void)tick:(NSTimer*)timer {
    (void)timer;
    if (self.serviceRunning) App::Get().Tick();
    [self refreshUi];
    [self reloadLog];
    [self dumpUiState];
}

- (void)refreshUi {
    json state = self.serviceRunning ? App::Get().StateJson() : json{{"type", "state"}, {"session", nullptr}};
    [self applyState:state];
}

- (void)applyState:(const json&)state {
    const bool running = self.serviceRunning;
    self.startButton.enabled = !running;
    self.stopButton.enabled = running;

    json session = nullptr;
    if (state.contains("session") && !state["session"].is_null()) session = state["session"];
    const bool connected = session.is_object();
    self.disconnectButton.enabled = connected;

    NSString* headsetLine = @"No headset connected";
    NSString* streamLine = running ? @"Streaming: waiting" : @"Streaming: stopped";
    NSString* codec = @"—";
    NSString* bitrate = @"—";
    NSString* fps = @"—";
    NSString* latency = @"—";
    NSString* sub = running ? [NSString stringWithFormat:@"Running as %@  ·  v%s", NS(ComputerName()), RINCAST_VERSION_STRING]
                            : @"Streamer stopped. Press Start to listen for headsets.";

    if (connected) {
        headsetLine = [NSString stringWithFormat:@"%@  ·  %@", JString(session, "deviceName", @"Headset"),
                                                 JString(session, "address")];
        sub = [NSString stringWithFormat:@"Connected to %@", JString(session, "deviceName", @"headset")];
        if (session.contains("vr") && session["vr"].is_object()) {
            const json& vr = session["vr"];
            codec = JString(vr, "codec", @"—");
            bitrate = [NSString stringWithFormat:@"%.1f Mbit/s", JNum(vr, "mbps")];
            fps = [NSString stringWithFormat:@"%.0f", JNum(vr, "fps")];
            latency = [NSString stringWithFormat:@"%.0f ms  ·  rtt %.0f ms", JNum(vr, "latencyMs"), JNum(session, "rttMs")];
            streamLine = [NSString stringWithFormat:@"Streaming: VR  %@  %@ fps", codec, fps];
        } else if (session.contains("desktop") && session["desktop"].is_array() && !session["desktop"].empty()) {
            double mbps = 0, dfps = 0;
            for (const auto& d : session["desktop"]) {
                mbps += JNum(d, "mbps");
                dfps = std::max(dfps, JNum(d, "fps"));
            }
            codec = JString(session, "headsetCodec", @"auto");
            bitrate = [NSString stringWithFormat:@"%.1f Mbit/s", mbps];
            fps = [NSString stringWithFormat:@"%.0f", dfps];
            latency = [NSString stringWithFormat:@"rtt %.0f ms", JNum(session, "rttMs")];
            streamLine = [NSString stringWithFormat:@"Streaming: desktop  %@ fps", fps];
        } else {
            streamLine = @"Headset connected";
            latency = [NSString stringWithFormat:@"rtt %.0f ms", JNum(session, "rttMs")];
        }
        self.subline.textColor = RCGood();
    } else {
        self.subline.textColor = running ? RCAccent() : RCMuted();
    }

    self.headline.stringValue = @"RinCast Streamer";
    self.subline.stringValue = sub;
    self.headsetValue.stringValue = headsetLine;
    self.codecValue.stringValue = [@"Codec   " stringByAppendingString:codec];
    self.bitrateValue.stringValue = [@"Bitrate   " stringByAppendingString:bitrate];
    self.fpsValue.stringValue = [@"FPS   " stringByAppendingString:fps];
    self.latencyValue.stringValue = [@"Latency   " stringByAppendingString:latency];

    NSMutableArray* trusted = [NSMutableArray array];
    if (state.contains("settings") && state["settings"].contains("trustedDevices")) {
        for (const auto& d : state["settings"]["trustedDevices"]) {
            [trusted addObject:JString(d, "name", JString(d, "id"))];
        }
    }
    self.trustedValue.stringValue =
        trusted.count ? [@"Approved headsets: " stringByAppendingString:[trusted componentsJoinedByString:@", "]]
                      : @"Approved headsets: none yet. A new headset asks here, or in this window.";

    self.permissionValue.stringValue =
        [NSString stringWithFormat:@"Screen Recording: %@\nAccessibility: %@",
                                   [self screenRecordingAllowed] ? @"allowed" : @"not allowed",
                                   [self accessibilityAllowed] ? @"allowed" : @"not allowed"];

    self.statusHeadsetItem.title = [@"Headset: " stringByAppendingString:connected ? JString(session, "deviceName", @"connected") : @"none"];
    self.statusStreamItem.title = streamLine;
    self.statusItem.button.toolTip = [NSString stringWithFormat:@"RinCast — %@", streamLine];
}

- (void)reloadLog {
    const auto path = DataDir() / "logs" / "streamer.log";
    std::ifstream in(path);
    if (!in) return;
    in.seekg(0, std::ios::end);
    const auto size = in.tellg();
    const std::streamoff keep = 24 * 1024;
    if (size > keep) in.seekg(size - keep);
    else in.seekg(0);
    std::ostringstream ss;
    ss << in.rdbuf();
    NSString* text = NS(ss.str());
    if (![self.logView.string isEqualToString:text]) {
        self.logView.string = text ?: @"";
        [self.logView scrollToEndOfDocument:nil];
    }
}

- (void)appendLogLine:(NSString*)line {
    NSString* next = [NSString stringWithFormat:@"%@%@\n", self.logView.string ?: @"", line];
    self.logView.string = next;
    [self.logView scrollToEndOfDocument:nil];
}

- (void)dumpUiState {
    const char* dump = std::getenv("RINCAST_UI_DUMP");
    if (!dump || !*dump) return;
    json j{{"windowVisible", self.window.isVisible},
           {"statusItem", self.statusItem != nil},
           {"serviceRunning", self.serviceRunning ? true : false},
           {"screenRecording", [self screenRecordingAllowed]},
           {"accessibility", [self accessibilityAllowed]},
           {"headset", Cpp(self.headsetValue.stringValue)},
           {"stream", Cpp(self.statusStreamItem.title)},
           {"setupVisible", self.setupWindow.isVisible}};
    WriteFileAtomic(dump, j.dump(2));
}

#pragma mark - Actions

- (void)showWindow:(id)sender {
    (void)sender;
    [self.window makeKeyAndOrderFront:nil];
    [NSApp activateIgnoringOtherApps:YES];
}

- (void)openLogs:(id)sender {
    (void)sender;
    if (self.serviceRunning)
        App::Get().HandleUiMessage(R"({"type":"openLogs"})");
    else
        OpenExternal((DataDir() / "logs").string());
}

- (void)quitApp:(id)sender {
    (void)sender;
    self.quitting = YES;
    [NSApp terminate:nil];
}

- (void)startClicked:(id)sender {
    (void)sender;
    [self startService];
}

- (void)stopClicked:(id)sender {
    (void)sender;
    [self stopService];
}

- (void)disconnectClicked:(id)sender {
    (void)sender;
    if (self.serviceRunning) App::Get().HandleUiMessage(R"({"type":"disconnect"})");
}

- (void)approveAlways:(id)sender {
    (void)sender;
    [self answerApproval:YES remember:YES];
}
- (void)approveOnce:(id)sender {
    (void)sender;
    [self answerApproval:YES remember:NO];
}
- (void)denyHeadset:(id)sender {
    (void)sender;
    [self answerApproval:NO remember:NO];
}

- (void)answerApproval:(BOOL)allow remember:(BOOL)remember {
    if (!self.pendingDeviceId.length) return;
    json msg{{"type", allow ? "approve" : "deny"}, {"deviceId", Cpp(self.pendingDeviceId)}, {"remember", remember ? true : false}};
    App::Get().HandleUiMessage(msg.dump());
    self.pendingDeviceId = nil;
    self.approvalBar.hidden = YES;
    self.approvalHeight.constant = 0;
}

- (void)alert:(NSString*)title text:(NSString*)text {
    NSAlert* a = [NSAlert new];
    a.messageText = title;
    a.informativeText = text ?: @"";
    [a runModal];
}

@end
