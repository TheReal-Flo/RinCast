#import "RCWebUi.h"

namespace {

// A scheme of our own instead of file://, where WebKit refuses to load the page's ES modules.
NSString* const kScheme = @"rincast";
NSString* const kStartPage = @"rincast://app/index.html";

NSString* MimeType(NSString* file) {
    // Modules only run with a script's type.
    NSDictionary<NSString*, NSString*>* types = @{
        @"html" : @"text/html; charset=utf-8",
        @"js" : @"text/javascript; charset=utf-8",
        @"css" : @"text/css; charset=utf-8",
        @"json" : @"application/json",
        @"svg" : @"image/svg+xml",
        @"png" : @"image/png",
        @"jpg" : @"image/jpeg",
        @"woff2" : @"font/woff2",
    };
    return types[file.pathExtension.lowercaseString] ?: @"application/octet-stream";
}

// Links leave the app for the browser.
void OpenInBrowser(NSURL* url) {
    if ([url.scheme isEqualToString:@"https"] || [url.scheme isEqualToString:@"http"])
        [[NSWorkspace sharedWorkspace] openURL:url];
}

}  // namespace

@interface RCWebUi ()
@property(nonatomic, strong, readwrite) WKWebView* view;
@property(nonatomic, copy) NSString* folder;
@end

@implementation RCWebUi

- (instancetype)initWithFolder:(NSString*)folder bridge:(NSString*)bridge {
    if (!(self = [super init])) return nil;
    self.folder = folder.stringByResolvingSymlinksInPath;

    WKWebViewConfiguration* config = [WKWebViewConfiguration new];
    [config setURLSchemeHandler:self forURLScheme:kScheme];
    config.preferences.tabFocusesLinks = YES;  // Tab reaches buttons and options too, as on Windows
    [config.userContentController addScriptMessageHandler:self name:@"rincast"];
    [config.userContentController
        addUserScript:[[WKUserScript alloc] initWithSource:bridge
                                             injectionTime:WKUserScriptInjectionTimeAtDocumentStart
                                          forMainFrameOnly:YES]];

    self.view = [[WKWebView alloc] initWithFrame:NSZeroRect configuration:config];
    self.view.navigationDelegate = self;
    self.view.UIDelegate = self;
    self.view.allowsLinkPreview = NO;
    self.view.underPageBackgroundColor = NSColor.blackColor;
    self.view.hidden = YES;  // white until the page is there
#ifndef NDEBUG
    if (@available(macOS 13.3, *)) self.view.inspectable = YES;
#endif
    return self;
}

- (void)load {
    [self.view loadRequest:[NSURLRequest requestWithURL:[NSURL URLWithString:kStartPage]]];
}

- (void)deliver:(NSString*)json {
    // As an argument, not as script text: nothing in it can run.
    [self.view callAsyncJavaScript:@"window.chrome?.webview?.rincastDeliver(json)"
                         arguments:@{@"json" : json}
                           inFrame:nil
                    inContentWorld:WKContentWorld.pageWorld
                 completionHandler:nil];
}

#pragma mark - The page's files

// rincast://app/<path>: a file of the ui folder, and nothing outside it.
- (void)webView:(WKWebView*)webView startURLSchemeTask:(id<WKURLSchemeTask>)task {
    NSURL* url = task.request.URL;
    NSString* file =
        [self.folder stringByAppendingPathComponent:url.path ?: @""].stringByResolvingSymlinksInPath;
    NSData* data = nil;
    if ([file hasPrefix:[self.folder stringByAppendingString:@"/"]]) data = [NSData dataWithContentsOfFile:file];
    if (!data) {
        [task didFailWithError:[NSError errorWithDomain:NSURLErrorDomain code:NSURLErrorFileDoesNotExist userInfo:nil]];
        return;
    }
    NSDictionary<NSString*, NSString*>* headers = @{
        @"Content-Type" : MimeType(file),
        @"Content-Length" : [NSString stringWithFormat:@"%lu", (unsigned long)data.length],
        @"Cache-Control" : @"no-store",  // an updated app brings its own page
    };
    [task didReceiveResponse:[[NSHTTPURLResponse alloc] initWithURL:url
                                                         statusCode:200
                                                        HTTPVersion:@"HTTP/1.1"
                                                       headerFields:headers]];
    [task didReceiveData:data];
    [task didFinish];
}

- (void)webView:(WKWebView*)webView stopURLSchemeTask:(id<WKURLSchemeTask>)task {
    // Each one is answered in full right away.
}

#pragma mark - Messages and navigation

- (void)userContentController:(WKUserContentController*)controller didReceiveScriptMessage:(WKScriptMessage*)message {
    // Only our own page may tell the streamer what to do.
    if (!message.frameInfo.isMainFrame || ![message.frameInfo.securityOrigin.protocol isEqualToString:kScheme]) return;
    if ([message.body isKindOfClass:[NSString class]] && self.onMessage) self.onMessage((NSString*)message.body);
}

- (void)webView:(WKWebView*)webView
    decidePolicyForNavigationAction:(WKNavigationAction*)action
                    decisionHandler:(void (^)(WKNavigationActionPolicy))decide {
    NSURL* url = action.request.URL;
    if ([url.scheme isEqualToString:kScheme]) {
        decide(WKNavigationActionPolicyAllow);
        return;
    }
    decide(WKNavigationActionPolicyCancel);  // also a file dropped onto the window
    OpenInBrowser(url);
}

- (WKWebView*)webView:(WKWebView*)webView
    createWebViewWithConfiguration:(WKWebViewConfiguration*)configuration
               forNavigationAction:(WKNavigationAction*)action
                    windowFeatures:(WKWindowFeatures*)features {
    OpenInBrowser(action.request.URL);
    return nil;
}

- (void)webView:(WKWebView*)webView didFinishNavigation:(WKNavigation*)navigation {
    webView.hidden = NO;
    [webView.window makeFirstResponder:webView];
}

// macOS may end the page's process to get memory back. The streamer goes on, and so does the page.
- (void)webViewWebContentProcessDidTerminate:(WKWebView*)webView {
    [self load];
}

#pragma mark - Checking the app

- (void)openPage:(NSString*)page {
    [self.view callAsyncJavaScript:@"document.querySelector(`#nav [data-page=\"${CSS.escape(page)}\"]`)?.click()"
                         arguments:@{@"page" : page}
                           inFrame:nil
                    inContentWorld:WKContentWorld.pageWorld
                 completionHandler:nil];
}

- (void)savePicture:(NSString*)path done:(void (^)(BOOL saved))done {
    [self.view takeSnapshotWithConfiguration:nil
                           completionHandler:^(NSImage* image, NSError* error) {
                               NSData* tiff = image.TIFFRepresentation;
                               NSBitmapImageRep* pixels = tiff ? [NSBitmapImageRep imageRepWithData:tiff] : nil;
                               NSData* png = [pixels representationUsingType:NSBitmapImageFileTypePNG properties:@{}];
                               done(png && [png writeToFile:path atomically:YES]);
                           }];
}

@end
