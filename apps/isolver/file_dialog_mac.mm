// macOS file dialogs: NSOpenPanel / NSSavePanel (file_dialog.hpp). Shown as a sheet on the document window
// when there is one (beginSheetModalForWindow: does not run a nested event loop, so the Slint / winit loop
// keeps running), else as a free panel (beginWithCompletionHandler:). The completion handler runs on the
// main thread outside Slint's event dispatch, so the result is posted with slint::invoke_from_event_loop.
#import <AppKit/AppKit.h>
#import <UniformTypeIdentifiers/UniformTypeIdentifiers.h>

#include "app.h"
#include "file_dialog.hpp"

namespace isolver {

namespace {

namespace fs = std::filesystem;

NSString* ns(const std::string& s) { return [NSString stringWithUTF8String:s.c_str()]; }

class MacDialogs final : public FileDialogs {
 public:
  std::string_view name() const override { return "macOS panels"; }

  void run(const DialogRequest& r, DialogDone done) override {
    @autoreleasepool {
      NSSavePanel* panel = nil;
      if (r.kind == DialogKind::kSave) {
        NSSavePanel* p = [NSSavePanel savePanel];
        p.canCreateDirectories = YES;
        if (!r.file_name.empty()) p.nameFieldStringValue = ns(r.file_name);
        panel = p;
      } else {
        NSOpenPanel* p = [NSOpenPanel openPanel];
        p.allowsMultipleSelection = NO;
        p.canChooseDirectories = r.kind == DialogKind::kFolder;
        p.canChooseFiles = r.kind != DialogKind::kFolder;
        p.canCreateDirectories = r.kind == DialogKind::kFolder;
        panel = p;
      }
      if (!r.title.empty()) {
        panel.title = ns(r.title);
        panel.message = ns(r.title);
      }
      if (!r.directory.empty()) {
        std::error_code ec;
        if (r.kind == DialogKind::kSave) fs::create_directories(r.directory, ec);
        panel.directoryURL = [NSURL fileURLWithPath:ns(r.directory.string()) isDirectory:YES];
      }
      if (r.kind != DialogKind::kFolder && !r.filters.empty()) {
        NSMutableArray<UTType*>* types = [NSMutableArray array];
        for (const auto& f : r.filters)
          for (const auto& e : f.extensions)
            if (UTType* t = [UTType typeWithFilenameExtension:ns(e)]) [types addObject:t];
        if (types.count > 0) panel.allowedContentTypes = types;
        // .ispot / .isol are declared in Info.plist; without the bundle (a bare binary) the dynamic types
        // still match by extension.
        if (r.kind == DialogKind::kSave) panel.allowsOtherFileTypes = NO;
      }
      auto shared_done = std::make_shared<DialogDone>(std::move(done));
      void (^handler)(NSModalResponse) = ^(NSModalResponse response) {
        std::optional<fs::path> result;
        if (response == NSModalResponseOK && panel.URL.fileSystemRepresentation)
          result = fs::path(panel.URL.fileSystemRepresentation);
        slint::invoke_from_event_loop([shared_done, result] { (*shared_done)(result); });
      };
      NSWindow* parent = nil;
      if (r.parent) {
        if (NSView* v = r.parent->appkit_view()) parent = v.window;
      }
      if (parent && parent.attachedSheet == nil)
        [panel beginSheetModalForWindow:parent completionHandler:handler];
      else
        [panel beginWithCompletionHandler:handler];
    }
  }
};

}  // namespace

std::unique_ptr<FileDialogs> make_native_dialogs(std::string_view which) {
  if (!which.empty() && which != "native") return nullptr;
  return std::make_unique<MacDialogs>();
}

}  // namespace isolver
