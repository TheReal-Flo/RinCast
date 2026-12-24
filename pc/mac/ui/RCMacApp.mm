// RinCast.app: a window with the same web UI as on Windows (pc/streamer/ui, through RCWebUi), a
// menu bar item, and what only macOS asks for: two privacy permissions and a place in Applications.
// Those are issues on the page's Home, like the firewall is on Windows. The streamer itself is
// App, as everywhere.
#import "RCMacApp.h"

#import <ApplicationServices/ApplicationServices.h>
#import <CoreGraphics/CoreGraphics.h>

#include <algorithm>
#include <cstdlib>
#include <fstream>
#include <string>

#import "RCWebUi.h"
#include "app.h"
#include "input/input_injector.h"
#include "settings.h"
#include "util.h"

using namespace rcs;

namespace {

NSString* NS(const std::string& s) { return [NSString stringWithUTF8String:s.c_str()] ?: @""; }
std::string Cpp(NSString* s) { return s.UTF8String ? std::string(s.UTF8String) : std::string(); }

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

// Where this copy of the app runs from, as the page's macIssues takes it. "temporary": from the
// disk image, or the read-only place macOS runs a downloaded app from until someone moves it.
const char* AppPlace() {
    NSString* path = NSBundle.mainBundle.bundlePath;
    NSNumber* readOnly = nil;
    [NSBundle.mainBundle.bundleURL getResourceValue:&readOnly forKey:NSURLVolumeIsReadOnlyKey error:nil];
    if (readOnly.boolValue || [path containsString:@"/AppTranslocation/"]) return "temporary";
    if ([path hasPrefix:@"/Applications/"] ||
        [path hasPrefix:[NSHomeDirectory() stringByAppendingString:@"/Applications/"]])
        return "yes";
    return "elsewhere";
}

double Number(const json& j, const char* key) {
    return j.contains(key) && j[key].is_number() ? j[key].get<double>() : 0;
}

NSString* Env(const char* name) {
    const char* value = std::getenv(name);
    return value && *value ? [NSString stringWithUTF8String:value] : nil;
}

}  // namespace

@interface RCAppDelegate () {
    json _mac;      // what the page last heard about permissions and the app's place
    json _session;  // the connected headset, null without one
}
@property(nonatomic, strong) NSWindow* window;
@property(nonatomic, strong) RCWebUi* page;
@property(nonatomic, strong) NSStatusItem* statusItem;
@property(nonatomic, strong) NSMenuItem* statusHeadsetItem;
@property(nonatomic, strong) NSMenuItem* statusStreamItem;
@property(nonatomic, strong) NSTimer* tickTimer;
@property(nonatomic, strong) id<NSObject> awake;
@property(nonatomic, assign) BOOL serviceRunning;
@property(nonatomic, assign) BOOL welcome;      // the first launch's welcome wasn't dismissed yet
@property(nonatomic, assign) BOOL pageAsked;    // the page runs: it asked for the state
@property(nonatomic, assign) BOOL picturesDone; // RINCAST_UI_SHOTS: every page has its picture
@property(nonatomic, assign) NSUInteger ticks;
@end

@implementation RCAppDelegate

- (void)applicationDidFinishLaunching:(NSNotification*)note {
    self.welcome = !LoadSetup().value("completed", false);
    [self buildMainMenu];
    if (![self startService]) {
        [NSApp terminate:nil];
        return;
    }
    if (![self buildWindow]) {
        [self alert:@"RinCast is damaged" text:@"Its window's files are missing. Download RinCast again."];
        [NSApp terminate:nil];
        return;
    }
    [self installStatusItem];
    if (![NSProcessInfo.processInfo.arguments containsObject:@"--minimized"]) [self showWindow:nil];

    // Without its window macOS would slow the app down, and with it the answer to a headset.
    self.awake = [NSProcessInfo.processInfo beginActivityWithOptions:NSActivityUserInitiatedAllowingIdleSystemSleep
                                                              reason:@"Waiting for a headset"];
    self.tickTimer = [NSTimer timerWithTimeInterval:1.0 target:self selector:@selector(tick:) userInfo:nil repeats:YES];
    [[NSRunLoop mainRunLoop] addTimer:self.tickTimer forMode:NSRunLoopCommonModes];
}

- (BOOL)applicationShouldTerminateAfterLastWindowClosed:(NSApplication*)sender {
    return NO;
}

- (BOOL)applicationShouldHandleReopen:(NSApplication*)sender hasVisibleWindows:(BOOL)flag {
    if (!flag) [self showWindow:nil];
    return YES;
}

- (void)applicationWillTerminate:(NSNotification*)note {
    [self.tickTimer invalidate];
    if (!self.serviceRunning) return;
    App::Get().SetUiSink(nullptr);
    App::Get().ShowWindowRequest = nullptr;
    App::Get().FolderPicker = nullptr;
    App::Get().Shutdown();
    self.serviceRunning = NO;
}

// Closing keeps streaming in the background, as on Windows. Quit is in the menus.
- (BOOL)windowShouldClose:(NSWindow*)sender {
    [sender orderOut:nil];
    return NO;
}

#pragma mark - Service

- (BOOL)startService {
    // A previous run may have been killed with a key still down: macOS keeps injected keys down
    // until their release comes.
    input::ReleaseAll();
    if (!App::Get().Init()) {
        App::Get().Shutdown();  // what did start: its threads would crash the app on the way out
        [self alert:@"RinCast could not start"
               text:@"Is another copy running? Quit the other RinCast or rincast-streamer first."];
        return NO;
    }
    __weak RCAppDelegate* weakSelf = self;
    App::Get().SetUiSink([weakSelf](const std::string& text) {
        NSString* copy = NS(text);
        dispatch_async(dispatch_get_main_queue(), ^{
            [weakSelf pushToPage:copy];
        });
    });
    App::Get().ShowWindowRequest = [weakSelf] {
        dispatch_async(dispatch_get_main_queue(), ^{
            [weakSelf showWindow:nil];
        });
    };
    // On the main thread: the page's messages arrive there.
    App::Get().FolderPicker = [weakSelf](const std::string& start) { return Cpp([weakSelf pickFolder:NS(start)]); };
    self.serviceRunning = YES;
    return YES;
}

// From the streamer to the page. The state also gets what only this app knows.
- (void)pushToPage:(NSString*)text {
    json message = json::parse(Cpp(text), nullptr, false);
    if (!message.is_object()) return;
    const std::string type = message.value("type", "");
    if (type == "state" || type == "stats") _session = message.value("session", json());
    else if (type == "session" && !message.value("connected", false)) _session = nullptr;
    [self refreshStatusItem];
    if (type == "state") {
        _mac = [self macState];
        message["system"]["mac"] = _mac;
        text = NS(message.dump());
    }
    [self.page deliver:text];
}

// From the page: what only this app can do, and the rest for the streamer, as on Windows.
- (void)handlePageMessage:(NSString*)text {
    const json message = json::parse(Cpp(text), nullptr, false);
    if (!message.is_object()) return;
    const std::string type = message.value("type", "");
    if (type == "allowScreenRecording") {
        [self allowScreenRecording];
    } else if (type == "allowAccessibility") {
        [self allowAccessibility];
    } else if (type == "copyToApplications") {
        NSString* error = [self copyToApplications];
        [self.page deliver:NS(json{{"type", "reply"},
                                   {"requestId", message.value("requestId", "")},
                                   {"ok", error == nil},
                                   {"error", Cpp(error)}}
                                  .dump())];
        if (!error) [NSApp terminate:nil];
    } else if (type == "dismissWelcome") {
        self.welcome = NO;
        json setup = LoadSetup();
        setup["completed"] = true;
        SaveSetup(setup);
        [self pushState];
    } else {
        if (type == "getState") self.pageAsked = YES;
        App::Get().HandleUiMessage(Cpp(text));
    }
}

- (void)pushState {
    App::Get().PushUi(App::Get().StateJson());
}

- (void)tick:(NSTimer*)timer {
    ++self.ticks;
    App::Get().Tick();
    // Permissions change in System Settings, behind the app's back.
    if (self.pageAsked && [self macState] != _mac) [self pushState];
    [self reportForTests];
}

#pragma mark - What macOS asks for

- (json)macState {
    static const std::string place = AppPlace();
    return json{{"screenRecording", bool(CGPreflightScreenCaptureAccess())},
                {"accessibility", bool(AXIsProcessTrusted())},
                {"applications", place},
                {"welcome", bool(self.welcome)}};
}

// macOS shows its own prompt once per app; the list in System Settings is the way after that.
- (void)allowScreenRecording {
    CGRequestScreenCaptureAccess();
    [self openPrivacySettings:@"Privacy_ScreenCapture"];
}

- (void)allowAccessibility {
    AXIsProcessTrustedWithOptions((__bridge CFDictionaryRef) @{(__bridge id)kAXTrustedCheckOptionPrompt : @YES});
    [self openPrivacySettings:@"Privacy_Accessibility"];
}

- (void)openPrivacySettings:(NSString*)list {
    NSString* url = [@"x-apple.systempreferences:com.apple.preference.security?" stringByAppendingString:list];
    [[NSWorkspace sharedWorkspace] openURL:[NSURL URLWithString:url]];
}

// Copies the app and has the copy open once this one has quit. Returns what went wrong, or nil.
- (NSString*)copyToApplications {
    NSFileManager* files = [NSFileManager defaultManager];
    NSString* src = NSBundle.mainBundle.bundlePath;
    NSString* folder = @"/Applications";
    if (![files isWritableFileAtPath:folder]) folder = [NSHomeDirectory() stringByAppendingPathComponent:@"Applications"];
    [files createDirectoryAtPath:folder withIntermediateDirectories:YES attributes:nil error:nil];
    NSString* dest = [folder stringByAppendingPathComponent:@"RinCast.app"];
    if ([src.stringByStandardizingPath isEqualToString:dest.stringByStandardizingPath])
        return @"This is the copy in Applications.";
    // The copy is complete before it takes the place of an older one: if it fails, that one stays.
    NSString* fresh = [folder stringByAppendingPathComponent:@".RinCast-copy.app"];
    [files removeItemAtPath:fresh error:nil];  // of a copy that was interrupted
    NSError* error = nil;
    BOOL copied = [files copyItemAtPath:src toPath:fresh error:&error];
    if (copied && [files fileExistsAtPath:dest])
        copied = [files replaceItemAtURL:[NSURL fileURLWithPath:dest]
                           withItemAtURL:[NSURL fileURLWithPath:fresh]
                          backupItemName:nil
                                 options:0
                        resultingItemURL:nil
                                   error:&error];
    else if (copied)
        copied = [files moveItemAtPath:fresh toPath:dest error:&error];
    if (!copied) return error.localizedDescription ?: @"Unknown error.";
    // Once this one has quit: two can't use the streamer's port. The user already let macOS open
    // this download; marked as one, the copy would run from a read-only place again instead of
    // from Applications.
    NSString* relaunch = @"while /bin/kill -0 \"$1\" 2>/dev/null; do /bin/sleep 0.2; done; "
                          "/usr/bin/xattr -dr com.apple.quarantine \"$2\"; exec /usr/bin/open \"$2\"";
    NSString* pid = [NSString stringWithFormat:@"%d", NSProcessInfo.processInfo.processIdentifier];
    NSTask* task = [NSTask new];
    task.executableURL = [NSURL fileURLWithPath:@"/bin/sh"];
    task.arguments = @[ @"-c", relaunch, @"sh", pid, dest ];
    if (![task launchAndReturnError:&error]) return error.localizedDescription ?: @"Unknown error.";
    return nil;
}

#pragma mark - Window

- (BOOL)buildWindow {
    NSString* index = [NSBundle.mainBundle pathForResource:@"index" ofType:@"html" inDirectory:@"ui"];
    NSString* bridgeFile = [NSBundle.mainBundle pathForResource:@"webview-bridge" ofType:@"js"];
    NSString* bridge =
        bridgeFile ? [NSString stringWithContentsOfFile:bridgeFile encoding:NSUTF8StringEncoding error:nil] : nil;
    if (!index || !bridge) return NO;

    // What's inside is as large as on Windows: Streaming fits without scrolling, status bar included.
    self.window = [[NSWindow alloc] initWithContentRect:NSMakeRect(0, 0, 900, 690)
                                              styleMask:NSWindowStyleMaskTitled | NSWindowStyleMaskClosable |
                                                        NSWindowStyleMaskMiniaturizable | NSWindowStyleMaskResizable
                                                backing:NSBackingStoreBuffered
                                                  defer:NO];
    self.window.title = @"RinCast Streamer";
    self.window.delegate = self;
    self.window.restorable = NO;
    self.window.releasedWhenClosed = NO;
    self.window.contentMinSize = NSMakeSize(760, 560);
    // The title bar belongs to the page: black, without a line between them.
    self.window.appearance = [NSAppearance appearanceNamed:NSAppearanceNameDarkAqua];
    self.window.backgroundColor = NSColor.blackColor;
    self.window.titlebarAppearsTransparent = YES;
    self.window.titlebarSeparatorStyle = NSTitlebarSeparatorStyleNone;
    [self.window center];

    self.page = [[RCWebUi alloc] initWithFolder:index.stringByDeletingLastPathComponent bridge:bridge];
    __weak RCAppDelegate* weakSelf = self;
    self.page.onMessage = ^(NSString* text) {
        [weakSelf handlePageMessage:text];
    };
    WKWebView* view = self.page.view;
    view.frame = self.window.contentView.bounds;
    view.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;
    [self.window.contentView addSubview:view];
    [self.page load];
    return YES;
}

- (void)showWindow:(id)sender {
    if (self.window.isMiniaturized) [self.window deminiaturize:nil];
    [self.window makeKeyAndOrderFront:nil];
    [NSApp activateIgnoringOtherApps:YES];
}

// The folder dialog, opened at start when that folder exists. "" = cancelled.
- (NSString*)pickFolder:(NSString*)start {
    NSOpenPanel* panel = [NSOpenPanel openPanel];
    panel.canChooseFiles = NO;
    panel.canChooseDirectories = YES;
    panel.canCreateDirectories = YES;
    BOOL folder = NO;
    if ([[NSFileManager defaultManager] fileExistsAtPath:start isDirectory:&folder] && folder)
        panel.directoryURL = [NSURL fileURLWithPath:start isDirectory:YES];
    return [panel runModal] == NSModalResponseOK ? panel.URL.path : @"";
}

#pragma mark - Menus

- (void)buildMainMenu {
    NSMenu* menubar = [NSMenu new];
    NSMenu* app = [self addMenu:@"RinCast" to:menubar];
    [app addItemWithTitle:@"About RinCast" action:@selector(orderFrontStandardAboutPanel:) keyEquivalent:@""];
    [app addItem:[NSMenuItem separatorItem]];
    [app addItemWithTitle:@"Show RinCast" action:@selector(showWindow:) keyEquivalent:@"0"];
    [app addItemWithTitle:@"Open Logs" action:@selector(openLogs:) keyEquivalent:@"l"];
    [app addItem:[NSMenuItem separatorItem]];
    [app addItemWithTitle:@"Hide RinCast" action:@selector(hide:) keyEquivalent:@"h"];
    [app addItemWithTitle:@"Quit RinCast" action:@selector(terminate:) keyEquivalent:@"q"];

    // Without these the shortcuts don't reach the page's fields: a password couldn't be pasted.
    NSMenu* edit = [self addMenu:@"Edit" to:menubar];
    [edit addItemWithTitle:@"Undo" action:NSSelectorFromString(@"undo:") keyEquivalent:@"z"];
    [edit addItemWithTitle:@"Redo" action:NSSelectorFromString(@"redo:") keyEquivalent:@"Z"];
    [edit addItem:[NSMenuItem separatorItem]];
    [edit addItemWithTitle:@"Cut" action:@selector(cut:) keyEquivalent:@"x"];
    [edit addItemWithTitle:@"Copy" action:@selector(copy:) keyEquivalent:@"c"];
    [edit addItemWithTitle:@"Paste" action:@selector(paste:) keyEquivalent:@"v"];
    [edit addItemWithTitle:@"Select All" action:@selector(selectAll:) keyEquivalent:@"a"];

    NSMenu* window = [self addMenu:@"Window" to:menubar];
    [window addItemWithTitle:@"Minimize" action:@selector(performMiniaturize:) keyEquivalent:@"m"];
    [window addItemWithTitle:@"Close" action:@selector(performClose:) keyEquivalent:@"w"];
    NSApp.mainMenu = menubar;
}

- (NSMenu*)addMenu:(NSString*)title to:(NSMenu*)menubar {
    NSMenuItem* item = [NSMenuItem new];
    item.submenu = [[NSMenu alloc] initWithTitle:title];
    [menubar addItem:item];
    return item.submenu;
}

- (void)installStatusItem {
    self.statusItem = [[NSStatusBar systemStatusBar] statusItemWithLength:NSVariableStatusItemLength];
    NSImage* icon = [NSImage imageNamed:@"MenuBarIcon"];  // with its @2x
    if (!icon)
        icon = [NSImage imageWithSystemSymbolName:@"dot.radiowaves.left.and.right" accessibilityDescription:@"RinCast"];
    [icon setTemplate:YES];
    icon.size = NSMakeSize(18, 18);
    self.statusItem.button.image = icon;
    self.statusItem.button.imagePosition = NSImageOnly;
    self.statusItem.button.accessibilityTitle = @"RinCast";

    NSMenu* menu = [NSMenu new];
    self.statusHeadsetItem = [menu addItemWithTitle:@"" action:nil keyEquivalent:@""];
    self.statusStreamItem = [menu addItemWithTitle:@"" action:nil keyEquivalent:@""];
    [menu addItem:[NSMenuItem separatorItem]];
    [menu addItemWithTitle:@"Show RinCast" action:@selector(showWindow:) keyEquivalent:@""].target = self;
    [menu addItemWithTitle:@"Open Logs" action:@selector(openLogs:) keyEquivalent:@""].target = self;
    [menu addItem:[NSMenuItem separatorItem]];
    [menu addItemWithTitle:@"Quit RinCast" action:@selector(terminate:) keyEquivalent:@""].target = NSApp;
    self.statusItem.menu = menu;
    [self refreshStatusItem];
}

- (void)refreshStatusItem {
    NSString* headset = @"none";
    NSString* stream = @"waiting";
    if (_session.is_object()) {
        headset = NS(_session.value("deviceName", "connected"));
        const json vr = _session.value("vr", json()), desktops = _session.value("desktop", json::array());
        if (vr.is_object()) {
            stream = [NSString stringWithFormat:@"VR, %@, %.0f fps", NS(vr.value("codec", "")), Number(vr, "fps")];
        } else if (!desktops.empty()) {
            double fps = 0;
            for (const json& desktop : desktops) fps = std::max(fps, Number(desktop, "fps"));
            stream = [NSString stringWithFormat:@"desktop, %.0f fps", fps];
        }
    }
    self.statusHeadsetItem.title = [@"Headset: " stringByAppendingString:headset];
    self.statusStreamItem.title = [@"Streaming: " stringByAppendingString:stream];
    self.statusItem.button.toolTip = [@"RinCast, streaming: " stringByAppendingString:stream];
}

- (void)openLogs:(id)sender {
    App::Get().HandleUiMessage(R"({"type":"openLogs"})");
}

- (void)alert:(NSString*)title text:(NSString*)text {
    NSAlert* alert = [NSAlert new];
    alert.messageText = title;
    alert.informativeText = text;
    [alert runModal];
}

#pragma mark - For scripts/test-mac-app.sh

// RINCAST_UI_DUMP=<file>: what the app is doing, as JSON, every second.
// RINCAST_UI_SHOTS=<folder>: a picture of every page once, then of Home every few seconds.
- (void)reportForTests {
    if (NSString* file = Env("RINCAST_UI_DUMP")) {
        const json report{{"windowVisible", bool(self.window.isVisible)},
                          {"windowNumber", self.window.windowNumber},
                          {"page", bool(self.pageAsked)},
                          {"pictures", bool(self.picturesDone)},
                          {"headset", Cpp(self.statusHeadsetItem.title)},
                          {"stream", Cpp(self.statusStreamItem.title)},
                          {"mac", [self macState]}};
        WriteFileAtomic(Cpp(file), report.dump(2));
    }
    NSString* folder = Env("RINCAST_UI_SHOTS");
    if (!folder || !self.pageAsked || !self.window.isVisible) return;
    if (self.picturesDone) {
        if (self.ticks % 3 == 0) [self.page savePicture:[folder stringByAppendingPathComponent:@"home.png"] done:^(BOOL) {}];
        return;
    }
    static BOOL started = NO;
    if (started) return;
    started = YES;
    [self takePictures:@[ @"video", @"audio", @"vr", @"devices", @"general", @"account", @"home" ] into:folder];
}

- (void)takePictures:(NSArray<NSString*>*)pages into:(NSString*)folder {
    if (!pages.count) {
        self.picturesDone = YES;
        return;
    }
    NSString* name = pages.firstObject;
    [self.page openPage:name];
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, int64_t(NSEC_PER_SEC / 2)), dispatch_get_main_queue(), ^{
        [self.page savePicture:[folder stringByAppendingPathComponent:[name stringByAppendingString:@".png"]]
                          done:^(BOOL) {
                              [self takePictures:[pages subarrayWithRange:NSMakeRange(1, pages.count - 1)] into:folder];
                          }];
    });
}

@end
