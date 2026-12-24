#pragma once

#import <Cocoa/Cocoa.h>

// The macOS shell around the streamer (App::Get()): its window shows the shared web UI, see
// RCWebUi.h. The command-line rincast-streamer has no window and is still used by scripts and CI.
@interface RCAppDelegate : NSObject <NSApplicationDelegate, NSWindowDelegate>
@end
