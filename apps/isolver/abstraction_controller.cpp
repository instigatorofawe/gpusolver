#include "abstraction_controller.hpp"

#include <algorithm>
#include <chrono>
#include <utility>

#include "app.hpp"
#include "app/preflop.hpp"
#include "app/preflop_tab_model.hpp"
#include "app/workspace.hpp"
#include "platform.hpp"

namespace isolver {

using gs::app::AbstractionSheetModel;
using gs::app::AbstractionTaskKind;
using gs::app::AbstractionTaskSnapshot;
using gs::app::AbstractionTaskState;

namespace {

slint::SharedString ss(const std::string& s) { return slint::SharedString(s); }

std::shared_ptr<slint::VectorModel<slint::SharedString>> strings(const std::vector<std::string>& v) {
  auto m = std::make_shared<slint::VectorModel<slint::SharedString>>();
  for (const auto& s : v) m->push_back(ss(s));
  return m;
}

bool same_strings(const std::shared_ptr<slint::Model<slint::SharedString>>& cur, const std::vector<std::string>& v) {
  bool same = cur && cur->row_count() == v.size();
  for (size_t i = 0; same && i < v.size(); ++i) same = cur->row_data(i) == ss(v[i]);
  return same;
}

template <class T>
void set_rows(const std::shared_ptr<slint::Model<T>>& cur, const std::vector<T>& rows,
              const std::function<void(std::shared_ptr<slint::Model<T>>)>& set) {
  bool same = cur && cur->row_count() == rows.size();
  for (size_t i = 0; same && i < rows.size(); ++i) same = *cur->row_data(i) == rows[i];
  if (!same) set(std::make_shared<slint::VectorModel<T>>(rows));
}

}  // namespace

AbstractionController::AbstractionController(App& app, DocumentWindow& window, Host host)
    : app_(app),
      window_(window),
      host_(std::move(host)),
      sheet_(app.model().abstraction_library(), app.model().abstraction_builds()) {
  // Ended tasks before this window opened are not its own.
  for (const auto& s : app_.model().abstraction_builds().finished_since(0)) seen_ = std::max(seen_, s.id);
  bind();
  push(true);
}

AbstractionController::~AbstractionController() {
  *alive_ = false;
  if (detached_) return;
  auto& g = window_.global<AbstractionSheetState>();
  g.on_page_set([](int) {});
  g.on_row_clicked([](int) {});
  g.on_name_edited([](slint::SharedString) {});
  g.on_rename([] {});
  g.on_delete([] {});
  g.on_delete_answer([](bool) {});
  g.on_reveal([] {});
  g.on_import([] {});
  g.on_build_selected([] {});
  g.on_use([] {});
  g.on_field_edited([](int, slint::SharedString) {});
  g.on_start_chosen([](int) {});
  g.on_build([] {});
  g.on_when_built_set([](int, bool) {});
  g.on_cancel_build([] {});
  g.on_close([] {});
  g.on_geometry([](int, float, float, float, float) {});
}

void AbstractionController::detach() {
  *alive_ = false;
  detached_ = true;
  host_ = Host{};
  window_.global<AbstractionSheetState>().set_open(false);
}

void AbstractionController::bind() {
  auto& g = window_.global<AbstractionSheetState>();
  std::weak_ptr<bool> alive = alive_;
  auto live = [alive] { return !alive.expired() && *alive.lock(); };
  auto open_live = [this, live] { return live() && sheet_.is_open(); };
  g.on_page_set([this, open_live](int p) {
    if (!open_live()) return;
    sheet_.set_page(p == 1 ? AbstractionSheetModel::Page::kNew : AbstractionSheetModel::Page::kLibrary);
    confirm_.clear();
    event(std::string("abstractions:page:") + (p == 1 ? "new" : "library"));
    push(true);
  });
  g.on_row_clicked([this, open_live](int i) {
    if (!open_live()) return;
    sheet_.select(i);
    confirm_.clear();
    if (const auto* e = sheet_.selected_entry()) event("abstractions:select:" + e->name);
    push(true);
  });
  g.on_name_edited([this, open_live](slint::SharedString t) {
    if (!open_live()) return;
    sheet_.edit_name(std::string(t));
    push(false);
  });
  g.on_rename([this, open_live] {
    if (!open_live() || !sheet_.can_rename()) return;
    if (sheet_.rename()) {
      event("abstractions:rename:" + sheet_.name_draft());
      status("Renamed the card abstraction “" + sheet_.name_draft() + "”");
      if (gs::app::PreflopTabModel* p = preflop()) p->sync();
      if (host_.changed) host_.changed();
    }
    push(true);
  });
  g.on_delete([this, open_live] {
    if (!open_live() || !sheet_.can_delete()) return;
    confirm_ = sheet_.delete_question();
    event("abstractions:delete-ask");
    push(false);
  });
  g.on_delete_answer([this, open_live](bool yes) {
    if (!open_live()) return;
    confirm_.clear();
    if (yes) {
      const auto* e = sheet_.selected_entry();
      const std::string name = e ? e->name : std::string();
      const bool removing = sheet_.delete_label() == "Remove";
      if (sheet_.delete_selected()) {
        event(std::string("abstractions:") + (removing ? "remove:" : "delete:") + name);
        status(removing ? "Removed “" + name + "” from the card abstractions"
                        : "Deleted the file of the card abstraction “" + name + "”");
      }
      if (gs::app::PreflopTabModel* p = preflop()) p->sync();
      if (host_.changed) host_.changed();
    } else {
      event("abstractions:delete-keep");
    }
    push(true);
  });
  g.on_reveal([this, open_live] {
    if (!open_live() || !sheet_.can_reveal()) return;
    event("abstractions:reveal");
    // The gate (test-table builds) does not open a file manager.
    if (!app_.model().abstraction_builds().test_tables()) reveal_in_file_manager(sheet_.reveal_path());
  });
  g.on_import([this, open_live] {
    if (!open_live() || !sheet_.can_import() || !host_.choose_file) return;
    std::weak_ptr<bool> a = alive_;
    host_.choose_file([this, a](std::optional<std::filesystem::path> p) {
      if (a.expired() || !*a.lock() || !p) return;
      import_file(*p, true);
    });
  });
  g.on_build_selected([this, open_live] {
    if (!open_live() || !sheet_.can_build_selected()) return;
    const auto* e = sheet_.selected_entry();
    const std::string name = e ? e->name : std::string();
    const uint64_t id = sheet_.build_selected();
    if (id) {
      mine_.push_back(id);
      event("abstractions:build:" + name);
      status("Building the card abstraction “" + name + "” in the background");
    }
    push(false);
  });
  g.on_use([this, open_live] {
    if (!open_live() || !sheet_.can_use()) return;
    gs::app::PreflopTabModel* p = preflop();
    const auto* e = sheet_.selected_entry();
    if (!p || !e) return;
    const bool changed = p->apply_abstraction(e->fingerprint, e->buckets());
    event(std::string("abstractions:use:") + (changed ? "changed" : "same"));
    status(changed ? "Card abstraction: " + e->name + " (Undo takes it back)" : "The document uses it already");
    close();
    if (changed && host_.changed) host_.changed();
  });
  g.on_field_edited([this, open_live](int f, slint::SharedString t) {
    if (!open_live()) return;
    sheet_.edit_field(f, std::string(t));
    push(false);
  });
  g.on_start_chosen([this, open_live](int i) {
    if (!open_live()) return;
    sheet_.start_from(i);
    event("abstractions:start:" + std::to_string(i));
    push(true);
  });
  g.on_build([this, open_live] {
    if (!open_live() || !sheet_.can_build()) return;
    // The sheet's own Build, plus this window's wait (Use / Solve when built).
    const auto spec = sheet_.spec();
    if (!spec) return;
    std::string name = sheet_.texts()[AbstractionSheetModel::kName];
    if (name.find_first_not_of(" \t") == std::string::npos) name = sheet_.placeholder(AbstractionSheetModel::kName);
    Wait w;
    w.use = sheet_.offer_use() && use_when_built_;
    w.solve = w.use && solve_when_built_;
    start_build(*spec, name, w);
    push(false);
  });
  g.on_when_built_set([this, open_live](int which, bool on) {
    if (!open_live()) return;
    (which == 0 ? use_when_built_ : solve_when_built_) = on;
    push(false);
  });
  g.on_cancel_build([this, open_live] {
    if (!open_live()) return;
    if (sheet_.cancel_build()) {
      event("abstractions:cancel");
      status("Cancelling the card abstraction build…");
    }
    push(false);
  });
  g.on_close([this, open_live] {
    if (!open_live()) return;
    event("abstractions:close");
    close();
  });
  g.on_geometry([this, live](int id, float x, float y, float w, float h) {
    if (live()) geo_[id] = Rect{x, y, w, h};
  });
}

uint64_t AbstractionController::start_build(const gs::api::AbstractionBuildSpec& spec, const std::string& name,
                                            Wait wait) {
  std::string err;
  gs::api::AbstractionBuildSpec s = spec;
  if (s.threads <= 0) s.threads = sheet_.default_threads();
  const uint64_t id = app_.model().abstraction_builds().start(s, name, &err);
  if (!id) {
    status("Card abstraction: " + err);
    event("abstractions:build-refused");
    return 0;
  }
  mine_.push_back(id);
  if (wait.use || wait.solve || wait.reopen) waits_[id] = wait;
  if (wait.use)
    if (gs::app::PreflopTabModel* p = preflop()) p->set_pending_build(id);
  event("abstractions:build:" + name);
  status("Building the card abstraction “" + name + "” in the background");
  if (host_.changed) host_.changed();
  return id;
}

void AbstractionController::import_file(const std::filesystem::path& p, bool from_sheet) {
  std::string err;
  const uint64_t id = from_sheet ? sheet_.import_file(p.string())
                                 : app_.model().abstraction_builds().import_file(
                                       p.string(), app_.model().abstraction_library().cache_dir().string(), &err);
  if (!id) {
    status("Import: " + (from_sheet ? sheet_.message() : err));
    push(false);
    return;
  }
  mine_.push_back(id);
  // Find… from the Postflop section: the document's abstraction comes from the file (when it is that one).
  if (!from_sheet) waits_[id] = Wait{};
  event("abstractions:import:" + p.filename().string());
  status("Importing " + p.filename().string() + "…");
  push(false);
}

bool AbstractionController::can(std::string_view id) const {
  if (detached_) return false;
  if (id == "abstraction.library" || id == "abstraction.new") return true;
  gs::app::PreflopTabModel* p = preflop();
  if (id == "abstraction.build") return p && p->abstraction_state().can_build;
  if (id == "abstraction.cancel") return app_.model().abstraction_builds().busy();
  if (id == "abstraction.find") return p && !app_.model().abstraction_builds().busy();
  if (id == "abstraction.build_for_solution") return !app_.model().abstraction_builds().busy();
  return false;
}

bool AbstractionController::command(std::string_view id) {
  if (detached_) return false;
  if (id == "abstraction.library") {
    std::string focus;
    if (gs::app::Workspace* w = host_.workspace ? host_.workspace() : nullptr) {
      const auto& d = w->document().doc();
      focus = gs::app::blueprint_abstraction(d.engine ? d.engine->options_json : std::string()).fingerprint;
    }
    open(AbstractionSheetModel::Page::kLibrary, focus);
    return true;
  }
  if (id == "abstraction.new") {
    open(AbstractionSheetModel::Page::kNew);
    return true;
  }
  if (id == "abstraction.cancel") {
    if (app_.model().abstraction_builds().cancel()) {
      event("abstractions:cancel");
      status("Cancelling the card abstraction build…");
    }
    return true;
  }
  if (id == "abstraction.build") {
    gs::app::PreflopTabModel* p = preflop();
    if (!p) return true;
    const auto st = p->abstraction_state();
    if (!st.can_build || !st.spec) {
      status("Card abstraction: nothing to build");
      return true;
    }
    gs::app::Workspace* w = host_.workspace ? host_.workspace() : nullptr;
    std::string name;
    if (w) {
      const auto& d = w->document().doc();
      const auto fp = gs::app::blueprint_abstraction(d.engine ? d.engine->options_json : std::string()).fingerprint;
      if (const auto* e = app_.model().abstraction_library().find(fp)) name = e->name;
    }
    if (name.empty()) name = gs::app::default_abstraction_name(st.spec->buckets);
    // The document names its fingerprint already: nothing to write when it ends (the state line follows).
    start_build(*st.spec, name, Wait{});
    return true;
  }
  if (id == "abstraction.find") {
    if (!host_.choose_file) return true;
    std::weak_ptr<bool> a = alive_;
    host_.choose_file([this, a](std::optional<std::filesystem::path> p) {
      if (a.expired() || !*a.lock() || !p) return;
      import_file(*p, false);
    });
    return true;
  }
  if (id == "abstraction.build_for_solution") {
    gs::app::Workspace* w = host_.workspace ? host_.workspace() : nullptr;
    if (!w) return true;
    const auto& d = w->document().doc();
    const gs::app::BlueprintAbstraction b =
        gs::app::blueprint_abstraction(d.engine ? d.engine->options_json : std::string());
    std::optional<gs::api::AbstractionBuildSpec> spec;
    std::string name;
    const auto presets = gs::api::abstraction_presets();
    if (b.preset >= 0) {
      gs::api::AbstractionBuildSpec s;
      if (gs::api::abstraction_spec_of_preset(presets[size_t(b.preset)].id, s)) spec = s;
      name = gs::app::abstraction_preset_title(presets[size_t(b.preset)]);
    } else if (const auto* e = app_.model().abstraction_library().find(b.fingerprint); e && e->spec) {
      spec = e->spec;
      name = e->name;
    }
    if (!spec) {
      // Settings not known here: the library (Import…, Find Abstraction File…).
      status("This solution's card abstraction cannot be built here (its settings are not known): find its file");
      open(AbstractionSheetModel::Page::kLibrary, b.fingerprint);
      return true;
    }
    Wait wt;
    wt.reopen = true;
    wt.expected = b.fingerprint;
    start_build(*spec, name, wt);
    return true;
  }
  return false;
}

void AbstractionController::open(AbstractionSheetModel::Page page, const std::string& focus) {
  if (detached_) return;
  gs::app::Workspace* w = host_.workspace ? host_.workspace() : nullptr;
  const bool offer_use = preflop() != nullptr && w && !w->browse_mode();
  const bool was_open = sheet_.is_open();
  sheet_.open(page, offer_use, focus);
  if (w && offer_use) {
    const std::string spot = w->document().doc().spot_json;
    const gs::api::EngineOptions opts = w->build_options();
    sheet_.set_store_estimator([spot, opts](const std::array<uint32_t, 3>& b) {
      return gs::app::blueprint_store_estimate(spot, opts, b);
    });
  } else {
    sheet_.set_store_estimator({});
  }
  confirm_.clear();
  push(true);
  if (!was_open && host_.covered) host_.covered();
  window_.invoke_focus_abstraction_sheet();
  event(std::string("abstractions:open:") + (page == AbstractionSheetModel::Page::kNew ? "new" : "library"));
}

void AbstractionController::close() {
  if (!sheet_.is_open()) return;
  sheet_.close();
  confirm_.clear();
  push(false);
  if (host_.closed) host_.closed();
}

void AbstractionController::push_strip() {
  auto& g = window_.global<AbstractionSheetState>();
  const auto st = sheet_.strip();
  const std::string key = std::to_string(st.shown) + st.title + st.phase + st.percent + st.elapsed + st.eta +
                          std::to_string(st.can_cancel) + std::to_string(st.running);
  if (key == strip_key_) return;
  strip_key_ = key;
  g.set_strip_shown(st.shown);
  g.set_strip_running(st.running);
  g.set_strip_can_cancel(st.can_cancel);
  g.set_strip_error(st.error);
  g.set_strip_title(ss(st.title));
  g.set_strip_phase(ss(st.phase));
  g.set_strip_percent(ss(st.percent));
  g.set_strip_elapsed(ss(st.elapsed));
  g.set_strip_eta(ss(st.eta));
  g.set_strip_fraction(float(st.fraction));
}

void AbstractionController::push(bool texts) {
  auto& g = window_.global<AbstractionSheetState>();
  if (!sheet_.is_open()) {
    g.set_open(false);
    return;
  }
  g.set_page(sheet_.page() == AbstractionSheetModel::Page::kNew ? 1 : 0);
  g.set_message(ss(sheet_.message()));
  // Library.
  std::vector<AbstractionRowData> rows;
  for (const auto& r : sheet_.rows())
    rows.push_back(AbstractionRowData{ss(r.title), ss(r.detail), ss(r.state), r.preset, r.problem});
  set_rows<AbstractionRowData>(g.get_rows(), rows, [&](auto m) { g.set_rows(m); });
  g.set_selected(sheet_.selected());
  std::vector<AbstractionPairData> det;
  for (const auto& d : sheet_.details()) {
    std::string v = d.value;
    if (d.label == "File") {  // a break opportunity after each '/': a long path wraps instead of running out
      std::string w;
      for (char c : v) {
        w += c;
        if (c == '/') w += "\u200b";
      }
      v = w;
    }
    det.push_back(AbstractionPairData{ss(d.label), ss(v), false});
  }
  set_rows<AbstractionPairData>(g.get_details(), det, [&](auto m) { g.set_details(m); });
  g.set_can_rename(sheet_.can_rename());
  g.set_can_delete(sheet_.can_delete());
  g.set_delete_label(ss(sheet_.delete_label()));
  g.set_confirm(ss(confirm_));
  g.set_can_reveal(sheet_.can_reveal());
  g.set_can_import(sheet_.can_import());
  g.set_can_build_selected(sheet_.can_build_selected());
  g.set_show_use(sheet_.offer_use());
  g.set_can_use(sheet_.can_use());
  g.set_use_note(ss(sheet_.use_blocked()));
  // New abstraction.
  std::vector<std::string> texts_v(sheet_.texts().begin(), sheet_.texts().end());
  std::vector<std::string> msgs(sheet_.field_messages().begin(), sheet_.field_messages().end());
  if (texts || !g.get_texts() || g.get_texts()->row_count() != texts_v.size()) g.set_texts(strings(texts_v));
  if (!same_strings(g.get_messages(), msgs)) g.set_messages(strings(msgs));
  g.set_name_placeholder(ss(sheet_.placeholder(AbstractionSheetModel::kName)));
  g.set_threads_placeholder(ss(sheet_.placeholder(AbstractionSheetModel::kThreads)));
  const auto items = sheet_.start_items();
  if (!same_strings(g.get_start_items(), items)) g.set_start_items(strings(items));
  g.set_start_choice(sheet_.start_choice());
  std::vector<AbstractionPairData> est;
  for (const auto& r : sheet_.estimate_rows()) est.push_back(AbstractionPairData{ss(r.label), ss(r.value), r.warn});
  set_rows<AbstractionPairData>(g.get_estimates(), est, [&](auto m) { g.set_estimates(m); });
  g.set_spec_note(ss(sheet_.spec_note()));
  g.set_can_build(sheet_.can_build());
  g.set_build_note(ss(sheet_.build_blocked()));
  g.set_use_when_built(use_when_built_);
  g.set_solve_when_built(solve_when_built_);
  if (texts) {
    g.set_name(ss(sheet_.name_draft()));
    g.set_text_rev(++text_rev_);
  }
  strip_key_.clear();
  push_strip();
  g.set_open(true);
}

void AbstractionController::ended(const AbstractionTaskSnapshot& s) {
  const bool own = std::find(mine_.begin(), mine_.end(), s.id) != mine_.end();
  const auto wit = waits_.find(s.id);
  const std::string what = s.kind == AbstractionTaskKind::kBuild ? s.name : s.import_path;
  if (own) {
    switch (s.state) {
      case AbstractionTaskState::kDone:
        status((s.kind == AbstractionTaskKind::kBuild ? "Built the card abstraction “" + s.name + "”"
                                                      : "Imported " +
                                                            std::filesystem::path(s.import_path).filename().string()) +
               " (" + gs::app::short_fingerprint(s.result.fingerprint) + ")");
        break;
      case AbstractionTaskState::kCancelled: status("Cancelled the card abstraction build “" + s.name + "”"); break;
      case AbstractionTaskState::kFailed:
        status((s.kind == AbstractionTaskKind::kBuild ? "Card abstraction build failed: " : "Import failed: ") +
               s.status.message);
        break;
      default: break;
    }
  }
  event(std::string("abstractions:ended:") +
        (s.state == AbstractionTaskState::kDone        ? "done"
         : s.state == AbstractionTaskState::kCancelled ? "cancelled"
                                                       : "failed") +
        (own ? ":own" : ""));
  gs::app::PreflopTabModel* p = preflop();
  // Still pending: no other abstraction was chosen in this document since the build started (apply_abstraction).
  const bool pending = p && p->pending_build() == s.id;
  if (pending) p->set_pending_build(0);
  if (wit == waits_.end()) {
    if (p) p->sync();
    if (host_.changed) host_.changed();
    return;
  }
  const Wait w = wit->second;
  waits_.erase(wit);
  if (s.state != AbstractionTaskState::kDone) {
    if (host_.changed) host_.changed();
    return;
  }
  gs::app::Workspace* ws = host_.workspace ? host_.workspace() : nullptr;
  if (w.reopen) {
    if (ws && ws->browse_mode() && (w.expected.empty() || w.expected == s.result.fingerprint) && host_.reopen) {
      event("abstractions:reopen");
      host_.reopen(s.result.path);
    } else if (!w.expected.empty() && w.expected != s.result.fingerprint) {
      status("The build gave another fingerprint (" + gs::app::short_fingerprint(s.result.fingerprint) +
             ") than the solution's: use Find Abstraction File…");
    }
    return;
  }
  if (s.kind == AbstractionTaskKind::kImport) {
    // Find…: the imported file is the document's abstraction now (when it names that one) or another of the library.
    if (p) p->sync();
    if (host_.changed) host_.changed();
    return;
  }
  if (w.use && !pending) {
    // Another abstraction was chosen while it built: keep that choice, and do not solve.
    event("abstractions:used:superseded");
    if (own)
      status("Built “" + s.name + "”: the document keeps the abstraction chosen since (the library has the new one)");
    if (host_.changed) host_.changed();
    return;
  }
  if (w.use && p && ws && !ws->browse_mode()) {
    const bool changed = p->apply_abstraction(s.result.fingerprint, s.result.buckets);
    event(std::string("abstractions:used:") + (changed ? "changed" : "same"));
    if (host_.changed) host_.changed();
    if (w.solve && host_.solve) {
      event("abstractions:solve");
      host_.solve();
    }
  }
}

void AbstractionController::tick() {
  if (detached_) return;
  auto& model = app_.model();
  // The library records what ended (once for the app), then this window's own waits.
  const std::vector<AbstractionTaskSnapshot> first = model.poll_abstractions();
  for (const auto& s : first)
    if (s.kind == AbstractionTaskKind::kBuild) request_attention();
  for (const auto& s : model.abstraction_builds().finished_since(seen_)) {
    seen_ = std::max(seen_, s.id);
    ended(s);
  }
  const uint64_t brev = model.abstraction_builds().revision();
  const bool running = model.abstraction_builds().busy();
  if (sheet_.is_open()) {
    // A periodic listing of the cache (another window's delete, a terminal build): at most once a second.
    const auto now = std::chrono::steady_clock::now();
    if (now - last_refresh_ > std::chrono::seconds(1)) {
      last_refresh_ = now;
      model.abstraction_library().refresh();
    }
    if (model.abstraction_library().revision() != lib_rev_ || brev != builds_rev_) {
      lib_rev_ = model.abstraction_library().revision();
      builds_rev_ = brev;
      push(false);
    } else if (running) {
      push_strip();
      // The rows show the build's percentage.
      std::vector<AbstractionRowData> rows;
      for (const auto& r : sheet_.rows())
        rows.push_back(AbstractionRowData{ss(r.title), ss(r.detail), ss(r.state), r.preset, r.problem});
      auto& g = window_.global<AbstractionSheetState>();
      set_rows<AbstractionRowData>(g.get_rows(), rows, [&](auto m) { g.set_rows(m); });
    }
  } else if (model.abstraction_library().revision() != lib_rev_) {
    lib_rev_ = model.abstraction_library().revision();
    if (gs::app::PreflopTabModel* p = preflop()) {
      p->sync();
      if (host_.changed) host_.changed();
    }
  }
}

std::optional<AbstractionController::Rect> AbstractionController::geometry(int id) const {
  if (!sheet_.is_open()) return std::nullopt;
  const auto it = geo_.find(id);
  if (it == geo_.end() || it->second.width <= 0 || it->second.height <= 0) return std::nullopt;
  if (id >= 0 && size_t(id) >= sheet_.rows().size()) return std::nullopt;
  return it->second;
}

}  // namespace isolver
