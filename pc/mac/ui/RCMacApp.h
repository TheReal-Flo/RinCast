#pragma once

#import <Cocoa/Cocoa.h>

// Native macOS shell around the existing streamer (App::Get()). The CLI
// binary rincast-streamer is unchanged and still used by scripts and CI.
@interface RCAppDelegate : NSObject <NSApplicationDelegate, NSWindowDelegate>
@end
