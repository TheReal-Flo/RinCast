// WebView2's window.chrome.webview for the shared page (pc/streamer/ui) in RinCast.app's
// WKWebView, so that app.js is the same file on Windows and macOS. RCWebUi.mm runs this before
// the page's own scripts: what the page posts goes to its "rincast" handler as text, and what
// the streamer pushes comes back as "message" events with the parsed JSON, as WebView2's
// PostWebMessageAsJson delivers it.
(() => {
  if (window.chrome?.webview) return;
  const events = new EventTarget();
  const streamer = window.webkit.messageHandlers.rincast;
  window.chrome = Object.assign(window.chrome || {}, {
    webview: {
      postMessage: (message) => streamer.postMessage(typeof message === "string" ? message : JSON.stringify(message)),
      addEventListener: (...args) => events.addEventListener(...args),
      removeEventListener: (...args) => events.removeEventListener(...args),
      rincastDeliver: (json) => events.dispatchEvent(new MessageEvent("message", { data: JSON.parse(json) })),
    },
  });
  // WebView2 has its context menu (Back, Reload, ...) switched off as well.
  window.addEventListener("contextmenu", (e) => e.preventDefault());
})();
