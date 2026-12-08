// C3' app core: isolver:// deep links and DeepLinkRouter (contract C4, docs/design/node_paths.md §5-§6;
// gui.md §3.8, D36; package U5).
//
// Supported URLs:
//   isolver://open?sol=<solution_id>&file=<hint>&path=<canonical>&v=<ViewState>
//   isolver://solve?spec=<base64url of gs.spot/2 JSON>
//
// Links never carry a SpotKey (D36): they resolve by SolutionID (open window -> verified file hint -> Store
// index, rescanning once if the library moved), so favorites and links survive moving or renaming the Library.
#pragma once

#include <filesystem>
#include <optional>
#include <string>
#include <string_view>

#include "app/library.hpp"
#include "app/library_model.hpp"  // StoreRef
#include "app/view_state.hpp"
#include "gpusolver/api/engine.hpp"
#include "gpusolver/api/types.hpp"

namespace gs::app {

class AppModel;
class Workspace;

// Compact ViewState codec for deep links (node_paths.md §6: semicolon-separated t/m/g/u/f pairs).
// Decodes both the semicolon link form ("t=browser;m=ev;g=0;u=pot") and ViewState::encode()'s '&' form.
std::string encode_link_view(const ViewState& v);
ViewState decode_link_view(std::string_view s);

// RFC 4648 §5 base64url (no padding on encode; padded or unpadded accepted on decode).
std::string base64url_encode(std::string_view raw);
std::optional<std::string> base64url_decode(std::string_view b64);

struct DeepLink {
  enum class Kind : uint8_t { kOpen, kSolve };
  Kind kind = Kind::kOpen;
  // kOpen
  std::string solution_id;
  std::string file_hint;
  // False for links (any web page can carry one): the hint must be relative, without "..", and is looked up
  // under the library root. True for favorites (the app's own record): any path.
  bool trusted_hint = false;
  std::string path = "-";
  std::optional<ViewState> view;
  // kSolve
  std::string spot_json;
};

// Parses an isolver:// URL; returns nullopt and sets `error` on failure.
std::optional<DeepLink> parse_deep_link(std::string_view url, gs::api::Status* error = nullptr);
// True when `text` starts with "isolver://" (case-insensitive scheme).
bool is_deep_link(std::string_view text);

// Formats an isolver://open or isolver://solve URL.
std::string format_open_link(const std::string& solution_id, const std::string& file_hint, const std::string& path,
                             const std::optional<ViewState>& view = std::nullopt);
std::string format_solve_link(const std::string& spot_json);

struct RouteResult {
  gs::api::Status status;
  Workspace* workspace = nullptr;
  bool opened_new_window = false;
  bool needs_rescan = false;  // when allow_rescan==false and lookup missed: caller should resolve off UI thread
  std::filesystem::path resolved_file;
};

// Routes an isolver:// link or Favorite to an existing or newly opened Workspace. With allow_rescan=false
// (the UI thread) it only finds windows already open, touching neither the disk nor the Store, and sets
// RouteResult::needs_rescan so the shell resolves with resolve_solution_file_off_thread() on a worker.
class DeepLinkRouter {
 public:
  DeepLinkRouter(AppModel& model, gs::api::Store* store = nullptr) : model_(model), store_(store) {}
  void set_store(gs::api::Store* store) { store_ = store; }

  RouteResult route_url(std::string_view url, bool allow_rescan = true);
  RouteResult route_link(const DeepLink& link, bool allow_rescan = true);
  RouteResult route_favorite(const Favorite& fav, bool allow_rescan = true);

  // Resolves a SolutionID + optional file hint to an existing .isol file on disk (verifying SolutionID).
  // Checks the hint (see DeepLink::trusted_hint) first, then Store::get_json (rescanning once). With
  // allow_rescan=false it touches neither the disk nor the Store (UI thread) and finds nothing.
  std::optional<std::filesystem::path> resolve_solution_file(const std::string& solution_id,
                                                             const std::string& file_hint,
                                                             bool allow_rescan = true,
                                                             bool trusted_hint = false) const;

  // Off-UI-thread resolution including Store::rescan() fallback (opens Store on the worker if `store` is null).
  static std::optional<std::filesystem::path> resolve_solution_file_off_thread(
      const std::string& solution_id, const std::string& file_hint, const std::filesystem::path& library_root,
      StoreRef store, bool trusted_hint = false);

 private:
  AppModel& model_;
  gs::api::Store* store_ = nullptr;
};

}  // namespace gs::app
