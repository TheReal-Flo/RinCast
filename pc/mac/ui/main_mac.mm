// RinCast.app entry: a regular AppKit app (Dock icon + window + menu bar item).
// Closing the window hides it; Quit from the menu or Dock stops the streamer.
#import <Cocoa/Cocoa.h>
#include <signal.h>

#include <cstdio>
#include <cstring>

#import "RCMacApp.h"

int main(int argc, char** argv) {
    @autoreleasepool {
        for (int i = 1; i < argc; ++i) {
            if (std::strcmp(argv[i], "--help") == 0 || std::strcmp(argv[i], "-h") == 0) {
                fprintf(stderr,
                             "RinCast.app — macOS streamer with a window and menu bar item.\n"
                             "  --minimized     start without showing the window\n"
                             "The command-line streamer is rincast-streamer.\n");
                return 0;
            }
        }
        signal(SIGPIPE, SIG_IGN);  // a connection that closes is an error to handle, not the end
        NSApplication* app = [NSApplication sharedApplication];
        RCAppDelegate* delegate = [RCAppDelegate new];
        app.delegate = delegate;
        [app setActivationPolicy:NSApplicationActivationPolicyRegular];
        [app run];
    }
    return 0;
}
