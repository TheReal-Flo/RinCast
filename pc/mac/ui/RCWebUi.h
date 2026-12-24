#pragma once

#import <Cocoa/Cocoa.h>
#import <WebKit/WebKit.h>

// The streamer's web UI (pc/streamer/ui) in a WKWebView: the same files WebView2 shows on
// Windows, unchanged. webview-bridge.js gives the page the interface it knows from there.
@interface RCWebUi : NSObject <WKURLSchemeHandler, WKScriptMessageHandler, WKNavigationDelegate, WKUIDelegate>

@property(nonatomic, readonly) WKWebView* view;
// A message from the page, as JSON. On the main thread, like everything here.
@property(nonatomic, copy) void (^onMessage)(NSString* json);

// folder holds index.html; bridge is the text of webview-bridge.js.
- (instancetype)initWithFolder:(NSString*)folder bridge:(NSString*)bridge;
- (void)load;
// A message for the page, as JSON.
- (void)deliver:(NSString*)json;

// For checking the app (RINCAST_UI_SHOTS): turns to a page of the rail, and saves what's shown.
- (void)openPage:(NSString*)page;
- (void)savePicture:(NSString*)path done:(void (^)(BOOL saved))done;

@end
