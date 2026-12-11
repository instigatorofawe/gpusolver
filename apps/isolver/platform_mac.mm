// macOS hooks (platform.hpp): the "open documents" Apple Event, Finder reveal, app activation and the
// native-menu key-equivalent audit.
#import <AppKit/AppKit.h>
#import <Carbon/Carbon.h>

#include <algorithm>
#include <cstdint>
#include <memory>

#include "app.h"
#include "platform.hpp"

namespace {
std::function<void(std::vector<std::filesystem::path>)>* g_on_open = nullptr;
std::function<void(std::string)>* g_on_url = nullptr;
std::vector<std::function<void()>>* g_on_launched = nullptr;
std::function<void()>* g_on_quit = nullptr;
bool g_launched = false;
struct WindowFocusEntry {
  uint64_t token = 0;
  void* ns_window = nullptr;
  std::function<void()> cb;
};
std::vector<WindowFocusEntry>* g_focus_entries = nullptr;
uint64_t g_next_focus_token = 1;
}

// Receives kAEOpenDocuments. Installed before NSApplication finishes launching and again from
// applicationWillFinishLaunching (handlers installed there take precedence over NSApplication's own), so
// the documents of a launch by `open` / Finder arrive here too.
// kAEQuitApplication goes to the same object (handleQuit:) while a quit handler is set.
@interface ISolverOpenHandler : NSObject
- (void)handleOpen:(NSAppleEventDescriptor*)event withReply:(NSAppleEventDescriptor*)reply;
- (void)handleGetURL:(NSAppleEventDescriptor*)event withReply:(NSAppleEventDescriptor*)reply;
- (void)handleQuit:(NSAppleEventDescriptor*)event withReply:(NSAppleEventDescriptor*)reply;
- (void)install;
- (void)installURL;
- (void)installQuit;
@end

@implementation ISolverOpenHandler
- (void)install {
  [[NSAppleEventManager sharedAppleEventManager] setEventHandler:self
                                                     andSelector:@selector(handleOpen:withReply:)
                                                   forEventClass:kCoreEventClass
                                                      andEventID:kAEOpenDocuments];
  [self installURL];
  [self installQuit];
}
- (void)installURL {
  if (!g_on_url) return;
  [[NSAppleEventManager sharedAppleEventManager] setEventHandler:self
                                                     andSelector:@selector(handleGetURL:withReply:)
                                                   forEventClass:kInternetEventClass
                                                      andEventID:kAEGetURL];
}
- (void)handleGetURL:(NSAppleEventDescriptor*)event withReply:(NSAppleEventDescriptor*)reply {
  NSString* s = [[event paramDescriptorForKeyword:keyDirectObject] stringValue];
  if (!s || !g_on_url) return;
  std::string url(s.UTF8String ?: "");
  if (url.empty()) return;
  auto cb = *g_on_url;
  slint::invoke_from_event_loop([cb, url = std::move(url)] { cb(url); });
}
- (void)installQuit {
  if (!g_on_quit) return;
  [[NSAppleEventManager sharedAppleEventManager] setEventHandler:self
                                                     andSelector:@selector(handleQuit:withReply:)
                                                   forEventClass:kCoreEventClass
                                                      andEventID:kAEQuitApplication];
}
- (void)willFinishLaunching:(NSNotification*)n {
  [self install];
}
- (void)handleQuit:(NSAppleEventDescriptor*)event withReply:(NSAppleEventDescriptor*)reply {
  if (!g_on_quit) {
    [NSApp terminate:nil];
    return;
  }
  // Not terminate: the app quits once every document agreed (App::request_quit). During a logout the system
  // waits for that, and reports the app as having cancelled it if the user does.
  auto cb = *g_on_quit;
  slint::invoke_from_event_loop([cb] { cb(); });
}
- (void)didFinishLaunching:(NSNotification*)n {
  g_launched = true;
  if (!g_on_launched) return;
  for (auto& f : *g_on_launched) slint::invoke_from_event_loop(std::move(f));
  g_on_launched->clear();
}
- (void)handleOpen:(NSAppleEventDescriptor*)event withReply:(NSAppleEventDescriptor*)reply {
  NSAppleEventDescriptor* list = [event paramDescriptorForKeyword:keyDirectObject];
  std::vector<std::filesystem::path> paths;
  const NSInteger n = list.numberOfItems;
  for (NSInteger i = 1; i <= n; ++i) {
    NSAppleEventDescriptor* d = [[list descriptorAtIndex:i] coerceToDescriptorType:typeFileURL];
    if (!d) continue;
    NSString* s = [[NSString alloc] initWithData:d.data encoding:NSUTF8StringEncoding];
    NSURL* url = [NSURL URLWithString:s];
    if (url.fileURL && url.fileSystemRepresentation) paths.emplace_back(url.fileSystemRepresentation);
  }
  if (n == 0) {  // a single descriptor rather than a list
    if (NSAppleEventDescriptor* d = [list coerceToDescriptorType:typeFileURL]) {
      NSString* s = [[NSString alloc] initWithData:d.data encoding:NSUTF8StringEncoding];
      NSURL* url = [NSURL URLWithString:s];
      if (url.fileURL && url.fileSystemRepresentation) paths.emplace_back(url.fileSystemRepresentation);
    }
  }
  if (paths.empty() || !g_on_open) return;
  auto cb = *g_on_open;
  slint::invoke_from_event_loop([cb, paths] { cb(paths); });
}
@end

@interface ISolverWindowFocusObserver : NSObject
- (void)windowActivated:(NSNotification*)n;
@end

@implementation ISolverWindowFocusObserver
- (void)windowActivated:(NSNotification*)n {
  if (!g_focus_entries || !n.object) return;
  void* win = (__bridge void*)n.object;
  std::vector<std::function<void()>> cbs;
  for (const auto& e : *g_focus_entries)
    if (e.ns_window == win && e.cb) cbs.push_back(e.cb);
  for (auto& cb : cbs) slint::invoke_from_event_loop(std::move(cb));
}
@end

namespace isolver {

namespace {
ISolverOpenHandler* g_handler = nil;
ISolverWindowFocusObserver* g_focus_observer = nil;

// The ANSI virtual key code of a Slint key name (Carbon kVK_*; US layout), as a real key press carries it.
unsigned short key_code(std::string_view k) {
  static const std::pair<std::string_view, unsigned short> kCodes[] = {
      {"A", 0},  {"S", 1},  {"D", 2},  {"F", 3},  {"H", 4},  {"G", 5},  {"Z", 6},  {"X", 7},  {"C", 8},
      {"V", 9},  {"B", 11}, {"Q", 12}, {"W", 13}, {"E", 14}, {"R", 15}, {"Y", 16}, {"T", 17}, {"O", 31},
      {"U", 32}, {"I", 34}, {"P", 35}, {"L", 37}, {"J", 38}, {"K", 40}, {"N", 45}, {"M", 46},
      {"Digit1", 18}, {"Digit2", 19}, {"Digit3", 20}, {"Digit4", 21}, {"Digit6", 22}, {"Digit5", 23},
      {"Digit9", 25}, {"Digit7", 26}, {"Digit8", 28}, {"Digit0", 29},
      {"Plus", 24}, {"Equal", 24}, {"HyphenMinus", 27}, {"CloseBracket", 30}, {"OpenBracket", 33},
      {"Return", 36}, {"Semicolon", 41}, {"Comma", 43}, {"Slash", 44}, {"Period", 47}, {"Tab", 48},
      {"Space", 49}, {"Backspace", 51}, {"Escape", 53}, {"F11", 103}, {"F12", 111},
      {"LeftArrow", 123}, {"RightArrow", 124}, {"DownArrow", 125}, {"UpArrow", 126}};
  for (const auto& [n, c] : kCodes)
    if (n == k) return c;
  return 0xFFFF;
}
}  // namespace

void install_open_files_handler(std::function<void(std::vector<std::filesystem::path>)> on_open) {
  delete g_on_open;
  g_on_open = new std::function<void(std::vector<std::filesystem::path>)>(std::move(on_open));
  if (!g_handler) {
    g_handler = [[ISolverOpenHandler alloc] init];
    [[NSNotificationCenter defaultCenter] addObserver:g_handler
                                             selector:@selector(willFinishLaunching:)
                                                 name:NSApplicationWillFinishLaunchingNotification
                                               object:nil];
    [[NSNotificationCenter defaultCenter] addObserver:g_handler
                                             selector:@selector(didFinishLaunching:)
                                                 name:NSApplicationDidFinishLaunchingNotification
                                               object:nil];
  }
  [g_handler install];
}

void install_open_url_handler(std::function<void(std::string)> on_url) {
  delete g_on_url;
  g_on_url = on_url ? new std::function<void(std::string)>(std::move(on_url)) : nullptr;
  if (g_on_url) {
    if (!g_handler) install_open_files_handler([](std::vector<std::filesystem::path>) {});
    [g_handler installURL];
  }
}

void install_quit_handler(std::function<void()> on_quit) {
  delete g_on_quit;
  g_on_quit = on_quit ? new std::function<void()>(std::move(on_quit)) : nullptr;
  if (g_on_quit) {
    if (!g_handler) install_open_files_handler([](std::vector<std::filesystem::path>) {});
    [g_handler installQuit];
  }
  // Uninstalled: handleQuit: falls back to terminate:, AppKit's own answer.
}

int dispatch_quit_apple_event() {
  @autoreleasepool {
    const ProcessSerialNumber psn = {0, kCurrentProcess};
    NSAppleEventDescriptor* target = [NSAppleEventDescriptor descriptorWithDescriptorType:typeProcessSerialNumber
                                                                                    bytes:&psn
                                                                                   length:sizeof psn];
    NSAppleEventDescriptor* ev = [NSAppleEventDescriptor appleEventWithEventClass:kCoreEventClass
                                                                          eventID:kAEQuitApplication
                                                                 targetDescriptor:target
                                                                         returnID:kAutoGenerateReturnID
                                                                    transactionID:kAnyTransactionID];
    AppleEvent reply = {typeNull, nullptr};
    static int refcon = 0;  // unused by the handler; the API wants a non-null value
    const OSErr err = [[NSAppleEventManager sharedAppleEventManager] dispatchRawAppleEvent:ev.aeDesc
                                                                              withRawReply:&reply
                                                                             handlerRefCon:&refcon];
    AEDisposeDesc(&reply);
    return err == noErr ? 1 : 0;
  }
}

void when_launched(std::function<void()> f) {
  if (g_launched || !g_handler) {  // already running (or the open handler was never installed)
    slint::invoke_from_event_loop(std::move(f));
    return;
  }
  if (!g_on_launched) g_on_launched = new std::vector<std::function<void()>>();
  g_on_launched->push_back(std::move(f));
}

void reveal_in_file_manager(const std::filesystem::path& p) {
  @autoreleasepool {
    NSURL* url = [NSURL fileURLWithPath:[NSString stringWithUTF8String:p.string().c_str()]];
    [[NSWorkspace sharedWorkspace] activateFileViewerSelectingURLs:@[ url ]];
  }
}

void activate_app() { [NSApp activateIgnoringOtherApps:YES]; }

void request_attention() {  // UA7
  if (NSApp && !NSApp.active) [NSApp requestUserAttention:NSInformationalRequest];
}

int native_menu_key_equivalent(std::string_view key, bool primary, bool shift, bool alt, bool control) {
  @autoreleasepool {
    const unsigned short code = key_code(key);
    if (!NSApp.mainMenu || code == 0xFFFF) return -1;
    // A key-down built by Quartz from the virtual key code, as the HID system delivers it: the characters
    // come from the current keyboard layout. Not posted anywhere; only offered to the main menu.
    CGEventRef cg = CGEventCreateKeyboardEvent(nullptr, CGKeyCode(code), true);
    if (!cg) return -1;
    CGEventFlags flags = 0;
    if (primary) flags |= kCGEventFlagMaskCommand;
    // '+' is ⇧= on the ANSI layout: a real ⌘+ press carries Shift.
    if (shift || key == "Plus") flags |= kCGEventFlagMaskShift;
    if (alt) flags |= kCGEventFlagMaskAlternate;
    if (control) flags |= kCGEventFlagMaskControl;
    if (code >= 96 && code != 117) flags |= kCGEventFlagMaskSecondaryFn;  // arrows and F keys
    CGEventSetFlags(cg, flags);
    NSEvent* e = [NSEvent eventWithCGEvent:cg];
    CFRelease(cg);
    if (!e) return -1;
    return [NSApp.mainMenu performKeyEquivalent:e] ? 1 : 0;
  }
}

namespace {
NSMenuItem* find_item(NSMenu* m, NSString* title) {
  for (NSMenuItem* i in m.itemArray) {
    if ([i.title isEqualToString:title]) return i;
    if (i.submenu)
      if (NSMenuItem* f = find_item(i.submenu, title)) return f;
  }
  return nil;
}
}  // namespace

std::string native_menu_item_info(std::string_view title) {
  @autoreleasepool {
    NSMenuItem* i = find_item(NSApp.mainMenu, [NSString stringWithUTF8String:std::string(title).c_str()]);
    if (!i) return "";
    char buf[200];
    std::snprintf(buf, sizeof buf, "key='%s' mask=%lx enabled=%d", i.keyEquivalent.UTF8String ?: "",
                  (unsigned long)i.keyEquivalentModifierMask, int(i.isEnabled));
    return buf;
  }
}

int native_menu_activate(std::string_view title) {
  @autoreleasepool {
    NSMenuItem* i = find_item(NSApp.mainMenu, [NSString stringWithUTF8String:std::string(title).c_str()]);
    if (!i || !i.menu) return -1;
    if (!i.isEnabled) return 0;
    [i.menu performActionForItemAtIndex:[i.menu indexOfItem:i]];
    return 1;
  }
}

std::vector<std::string> native_menu_titles() {
  std::vector<std::string> out;
  for (NSMenuItem* item in NSApp.mainMenu.itemArray) out.emplace_back(item.title.UTF8String ?: "");
  return out;
}

uint64_t register_window_activated(const slint::Window& w, std::function<void()> on_activated) {
  @autoreleasepool {
    NSView* v = w.appkit_view();
    if (!v || !v.window || !on_activated) return 0;
    if (!g_focus_entries) g_focus_entries = new std::vector<WindowFocusEntry>();
    if (!g_focus_observer) {
      g_focus_observer = [[ISolverWindowFocusObserver alloc] init];
      [[NSNotificationCenter defaultCenter] addObserver:g_focus_observer
                                               selector:@selector(windowActivated:)
                                                   name:NSWindowDidBecomeKeyNotification
                                                 object:nil];
      [[NSNotificationCenter defaultCenter] addObserver:g_focus_observer
                                               selector:@selector(windowActivated:)
                                                   name:NSWindowDidBecomeMainNotification
                                                 object:nil];
    }
    const uint64_t tok = g_next_focus_token++;
    g_focus_entries->push_back({tok, (__bridge void*)v.window, std::move(on_activated)});
    return tok;
  }
}

void unregister_window_activated(uint64_t token) {
  if (token == 0 || !g_focus_entries) return;
  g_focus_entries->erase(
      std::remove_if(g_focus_entries->begin(), g_focus_entries->end(),
                     [token](const WindowFocusEntry& e) { return e.token == token; }),
      g_focus_entries->end());
}

int window_is_active(const slint::Window& w) {
  @autoreleasepool {
    NSView* v = w.appkit_view();
    if (!v || !v.window) return -1;
    return (v.window.isKeyWindow || v.window.isMainWindow) ? 1 : 0;
  }
}

}  // namespace isolver
