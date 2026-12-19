// UA2 (docs/design/unified_app.md §3.5, docs/design/ua2.md): AppModel's side of "Solve this flop exactly": the
// command, the back link, the in-session table of exact solves, the library lookup by spot_key, root values side by
// side and Compare Nodes across the blueprint and its exact solve. Helpers without windows are in exact_solves.cpp.
//
// Threads: everything here runs on the UI thread except the bodies submitted to exact_worker_, which touch no
// AppModel or Workspace state (they hold their own Solution and Store references) and post their results back;
// the posted part checks that the model and the windows it names still exist.
#include <algorithm>
#include <cmath>
#include <mutex>
#include <nlohmann/json.hpp>
#include <system_error>

#include "app/app_model.hpp"
#include "app/deep_link.hpp"
#include "app/errors.hpp"
#include "app/live_seats.hpp"
#include "app/plo_browser.hpp"
#include "app/spot_estimate.hpp"
#include "app/spot_setup.hpp"
#include "app/three_way.hpp"
#include "gpusolver/api/canon.hpp"
#include "gpusolver/api/poker.hpp"

namespace gs::app {

namespace fs = std::filesystem;
using gs::api::Code;
using gs::api::JobState;
using gs::api::Status;
using nlohmann::json;

struct AppModel::ExactLookup {
  Status status;
  std::string path;            // the blueprint node asked about
  gs::api::Projection proj;    // its projection
  gs::api::NodeView bp_root;   // the blueprint's flop decision with values (root values side by side)
  std::vector<ExactSolveRecord> library;  // saved solves of proj.spot_key
};

// The library store AppModel opens itself when the shell offers none (tests, or before the Library's store is up):
// used on the helper thread only; scanned once per root so saves of earlier sessions are indexed.
struct AppModel::OwnStore {
  std::mutex mu;
  fs::path root;
  StoreRef store;
};

namespace {

constexpr uint32_t kExactFields = gs::api::kStrategy | gs::api::kReach | gs::api::kValues | gs::api::kEquity;

bool running(const Workspace& w) {
  const JobState s = w.job().state();
  return s == JobState::kBuilding || s == JobState::kRunning || s == JobState::kStopping;
}

std::string pct(double v) { return NumberFormat::fixed(v, 2) + "% pot"; }

void show_at(Workspace& w, const std::string& path) {
  const std::string p = path.empty() ? "-" : path;
  w.set_tab(Tab::kBrowser);
  if (w.browser().source())
    w.browser().go_to(p);
  else
    w.document().set_ui_state(p, w.browser().view().encode());
}

bool mw3_prefers_c16(const std::string& spot_json) {
  const gs::api::Estimate est = gs::api::estimate(
      spot_json, {"mw3_postflop", 0, gs::api::Performance::kBalanced, R"({"isomorphism":true})"});
  return mw3_estimate_prefers_c16(est);
}

bool options_use_c16(const std::string& options_json) {
  if (options_json.empty()) return false;
  const json j = json::parse(options_json, nullptr, false);
  return j.is_object() && j.value("compressed_16bit", false);
}

}  // namespace

// ---- Bookkeeping -----------------------------------------------------------------------------------------------

bool AppModel::alive(const Workspace* w) const {
  return w && std::any_of(windows_.begin(), windows_.end(), [&](const auto& p) { return p.get() == w; });
}

Workspace* AppModel::window_with_solution(const std::string& solution_id) const {
  if (solution_id.empty()) return nullptr;
  for (const auto& w : windows_)
    if (w->solution_id() == solution_id) return w.get();
  return nullptr;
}

ExactSolveRecord AppModel::synced(const ExactSolveRecord& in) const {
  ExactSolveRecord e = in;
  if (!e.window || !alive(e.window)) {
    e.window = nullptr;
    return e;
  }
  const Workspace& w = *e.window;
  if (w.browse_mode()) {
    e.file = w.solution_file();
  } else if (const auto& s = w.job().last_save(); s && s->status.ok()) {
    e.file = s->file;
    e.save_mode = std::string(save_mode_name(w.job().last_save_mode()));
  }
  if (const std::string id = w.solution_id(); !id.empty()) e.solution_id = id;
  if (!w.browse_mode()) {
    if (const auto m = w.job().metric("exploitability_pct")) e.exploitability_pct = *m;
    e.iterations = w.job().progress().iteration;
  }
  return e;
}

std::vector<ExactSolveRecord> AppModel::exact_session() const {
  std::vector<ExactSolveRecord> out;
  for (const auto& e : exact_session_) out.push_back(synced(e));
  return out;
}

std::optional<ExactSolveRecord> AppModel::session_hit(const std::string& spot_key) const {
  std::optional<ExactSolveRecord> best;
  for (const auto& raw : exact_session_) {
    if (raw.spot_key != spot_key) continue;
    const ExactSolveRecord e = synced(raw);
    std::error_code ec;
    const bool file = !e.file.empty() && fs::exists(e.file, ec);
    if (!e.window && !file) continue;
    // An open window first (never a second copy of a solve), then the least exploitable saved one.
    const auto rank = [](const ExactSolveRecord& r) { return r.window ? 0 : 1; };
    if (!best || rank(e) < rank(*best) ||
        (rank(e) == rank(*best) && e.exploitability_pct &&
         (!best->exploitability_pct || *e.exploitability_pct < *best->exploitability_pct)))
      best = e;
  }
  return best;
}

void AppModel::note_exact(ExactSolveRecord r) {
  for (auto& e : exact_session_) {
    const bool same = (r.window && e.window == r.window) || (!r.file.empty() && e.file == r.file) ||
                      (!r.solution_id.empty() && e.solution_id == r.solution_id);
    if (!same) continue;
    if (r.window) e.window = r.window;
    if (!r.file.empty()) e.file = r.file;
    if (!r.solution_id.empty()) e.solution_id = r.solution_id;
    if (!r.save_mode.empty()) e.save_mode = r.save_mode;
    if (r.exploitability_pct) e.exploitability_pct = r.exploitability_pct;
    if (!r.spot_json.empty()) e.spot_json = r.spot_json;
    if (!r.derived_from_json.empty()) e.derived_from_json = r.derived_from_json;
    if (!r.spot_key.empty()) e.spot_key = r.spot_key;
    return;
  }
  exact_session_.push_back(std::move(r));
}

double AppModel::exact_target_pct() const {
  gs::api::Targets t = settings_.current().targets();
  WorkspaceEnv e = const_cast<AppModel*>(this)->env();
  if (e.adjust_targets) e.adjust_targets(t);
  return t.target_metric;
}

// ---- The lookup ------------------------------------------------------------------------------------------------

namespace {

StoreRef open_own_store(std::mutex& mu, fs::path& have_root, StoreRef& store, const fs::path& root) {
  std::lock_guard lk(mu);
  if (store && have_root == root) return store;
  Status st;
  store = adopt_store(gs::api::store_open(root.string(), st));
  have_root = root;
  if (store) store->scan("");  // index the library once (unchanged files are skipped on later scans)
  return store;
}

}  // namespace

void AppModel::exact_lookup(Workspace& blueprint, const std::string& path, std::function<void(ExactLookup&)> then) {
  auto l = std::make_shared<ExactLookup>();
  l->path = path;
  const SolutionRef src = blueprint.browser().source();
  if (!src) {
    l->status = {Code::kInvalidArgument, "no solution to project", ""};
    then(*l);
    return;
  }
  StoreRef store = library_store ? library_store() : StoreRef{};
  if (!own_store_) own_store_ = std::make_shared<OwnStore>();
  std::shared_ptr<OwnStore> own = own_store_;
  const fs::path root = library_root();
  std::weak_ptr<bool> alive = exact_alive_;
  UiPoster post = post_;
  exact_worker_.submit([l, src, store, own, root, alive, post, then]() mutable {
    l->proj = src->project(l->path);
    l->status = l->proj.status;
    if (l->status.ok()) {
      gs::api::NodeQuery q;
      q.path = l->proj.root_path;
      q.fields = kExactFields;
      q.with_line = false;
      l->bp_root = src->navigate(q).node;
      if (!store) store = open_own_store(own->mu, own->root, own->store, root);
      if (store) l->library = library_exact_solves(*store, l->proj.spot_key, int(l->proj.seats.size()));
    }
    post([l, alive, then] {
      if (alive.expired()) return;
      then(*l);
    });
  });
}

ExactLink AppModel::link_for(const ExactLookup& l, const ExactSolveRecord* hit, Workspace& blueprint) const {
  ExactLink link;
  SuitPerm map = identity_suits();
  if (hit && !hit->spot_json.empty() && hit->spot_json != l.proj.spot_json) {
    const gs::api::SuitMap m = gs::api::spot_suit_map(l.proj.spot_json, hit->spot_json);
    if (m.status.ok())
      if (const auto p = suit_perm_of(m.map)) map = *p;
  }
  link.derived_from_json =
      hit && !hit->derived_from_json.empty() ? hit->derived_from_json : l.proj.derived_from_json;
  link.link_json = relink(l.proj.derived_from_json, l.proj.root_path, map);
  if (link.link_json.empty()) link.link_json = l.proj.derived_from_json;
  link.suit_map = map;
  link.blueprint = &blueprint;
  link.blueprint_title = blueprint.window_title();
  set_blueprint_root(link.root, l.bp_root);
  if (hit) {
    link.hit_exploitability_pct = hit->exploitability_pct;
    link.target_pct = exact_target_pct();
    const bool live = hit->window && alive(hit->window) && !hit->window->browse_mode();
    link.offer_solve_further = !live && hit->exploitability_pct && link.target_pct > 0 &&
                               *hit->exploitability_pct > link.target_pct * (1 + 1e-6);
  }
  return link;
}

Workspace* AppModel::start_exact_solve(const std::string& spot_json, const std::string& name, const std::string& path,
                                       ExactLink link, Outcome* outcome, bool prefer_c16) {
  SpotDocument d;
  d.name = name;
  d.spot_json = spot_json;
  const bool mw3 = is_three_way_spot(spot_json);
  SpotDocument::Engine e;
  e.engine_id = mw3 ? std::string("mw3_postflop") : engine_id_;
  e.threads = settings_.current().solver.threads;
  e.perf = settings_.current().solver.perf;
  json opts = json::object();
  if (mw3) {
    opts["isomorphism"] = true;
    if (prefer_c16) opts["compressed_16bit"] = true;
  }
  const json df = json::parse(link.derived_from_json.empty() ? "null" : link.derived_from_json, nullptr, false);
  if (df.is_object()) opts["derived_from"] = df;  // provenance.derived_from of the solve and of every save
  e.options_json = opts.dump();
  d.engine = e;
  if (mw3) d.targets = settings_.current().targets();  // respect Settings' accuracy target and max iterations
  d.last_path = path.empty() ? "-" : path;  // the browser opens the solve at the node the command came from
  Workspace* w = new_window(std::move(d));
  w->set_tab(Tab::kBrowser);  // the solve as it runs, at the node the command came from
  w->set_exact_link(std::move(link));
  w->set_exact_autosave(true);
  const Outcome o = w->build_and_go();
  if (outcome) *outcome = o;
  return w;
}

// ---- Commands --------------------------------------------------------------------------------------------------

void AppModel::solve_flop_exactly(Workspace& blueprint, ExactDone done) {
  const std::string path = blueprint.browser().path();
  if (!blueprint.browser().source() || !flop_decision_of(path)) {
    ExactResult r;
    r.status = {Code::kInvalidArgument, "go to a flop of a 2-way or 3-way line first", path};
    r.message = "Solve This Flop Exactly: choose a flop first";
    done(r);
    return;
  }
  Workspace* bp = &blueprint;
  exact_lookup(blueprint, path, [this, bp, path, done](ExactLookup& l) {
    ExactResult r;
    if (!alive(bp)) {
      r.status = {Code::kCancelled, "the blueprint window closed", ""};
      done(r);
      return;
    }
    // Remember what the lookup found (the link bar of the blueprint window).
    auto it = std::find_if(availability_.begin(), availability_.end(), [&](const auto& p) { return p.first == bp; });
    if (it == availability_.end()) it = availability_.insert(availability_.end(), {bp, {}});
    it->second.a = {};
    it->second.a.status = l.status;
    it->second.a.root_path = l.status.ok() ? l.proj.root_path : flop_decision_of(path).value_or("");
    it->second.a.spot_key = l.proj.spot_key;
    it->second.library = l.library;
    if (!l.status.ok()) {
      r.status = l.status;
      r.message = "Solve This Flop Exactly: " + describe(l.status);
      done(r);
      return;
    }
    auto open_hit = [this, bp, path, done](const ExactLookup& lookup, const ExactSolveRecord& rec_in) {
      ExactResult res;
      ExactLink link = link_for(lookup, &rec_in, *bp);
      const gs::api::PathTranslation t = gs::api::to_projected_path(link.link_json, path, {});
      res.path = t.status.ok() ? t.path : "-";
      Workspace* w = rec_in.window && alive(rec_in.window) ? rec_in.window : nullptr;
      if (w) {
        show_at(*w, res.path);
      } else {
        const bool existed = find(rec_in.file) != nullptr;
        Status st;
        w = open_at(rec_in.file, res.path, std::nullopt, &st);
        if (!w) {
          res.status = st;
          res.message = "Cannot open the exact solve " + rec_in.file.filename().string() + ": " + describe(st);
          done(res);
          return;
        }
        res.created = !existed;
      }
      // Keep the exact half of the root values a window already has for this solve.
      if (const ExactLink* old = w->exact_link_state()) {
        link.root.exact_ev = old->root.exact_ev;
        link.root.exact_equity = old->root.exact_equity;
        link.root.exact_iteration = old->root.exact_iteration;
        link.root.exact_queried = old->root.exact_queried;
      }
      w->set_exact_link(std::move(link));
      ExactSolveRecord rec = rec_in;
      rec.window = w;
      note_exact(std::move(rec));
      res.window = w;
      res.message = std::string(rec_in.window ? "Showing" : "Opened") + " the exact solve of this flop" +
                    (rec_in.exploitability_pct ? " (" + pct(*rec_in.exploitability_pct) + ")" : std::string());
      if (auto av = std::find_if(availability_.begin(), availability_.end(), [&](const auto& p) { return p.first == bp; });
          av != availability_.end()) {
        av->second.a.hit = synced(rec_in);
      }
      done(res);
    };
    std::optional<ExactSolveRecord> hit = session_hit(l.proj.spot_key);
    if (!hit && !l.library.empty()) hit = l.library.front();
    if (hit) {
      open_hit(l, *hit);
      return;
    }
    auto launch = [this, bp, done](const ExactLookup& lookup, bool prefer_c16) {
      if (const std::string block = plo_exact_solve_block_reason(lookup.proj.spot_json); !block.empty()) {
        ExactResult res;
        res.status = {Code::kInvalidArgument, block, ""};
        res.message = block;
        done(res);
        return;
      }
      ExactResult res;
      ExactLink link = link_for(lookup, nullptr, *bp);
      std::string root_line = lookup.proj.root_path;
      if (const size_t d = root_line.rfind("/D"); d != std::string::npos) root_line = root_line.substr(0, d);
      const auto info = parse_exact_link(lookup.proj.derived_from_json);
      Outcome o;
      Workspace* w = start_exact_solve(lookup.proj.spot_json, exact_document_name(info ? info->board : "", root_line),
                                       lookup.proj.projected_path, std::move(link), &o, prefer_c16);
      ExactSolveRecord rec;
      rec.spot_key = lookup.proj.spot_key;
      rec.spot_json = lookup.proj.spot_json;
      rec.derived_from_json = lookup.proj.derived_from_json;
      rec.window = w;
      note_exact(rec);
      res.window = w;
      res.created = true;
      res.solving = o.status.ok();
      res.outcome = o;
      res.status = o.status;
      res.path = lookup.proj.projected_path;
      res.message = o.status.ok()
                        ? (lookup.proj.seats.size() == 3 ? "Solving this 3-way flop exactly in a new window"
                                                         : "Solving this flop exactly in a new window")
                        : "Solve This Flop Exactly: " + describe(o.status);
      done(res);
    };
    if (l.proj.seats.size() == 3) {
      // Only estimate mw3_postflop memory when actually launching a new 3-way solve, off the UI thread.
      auto lookup_copy = std::make_shared<ExactLookup>(l);
      std::weak_ptr<bool> alive_flag = exact_alive_;
      UiPoster post = post_;
      exact_worker_.submit([this, bp, alive_flag, post, lookup_copy, open_hit, launch, done]() mutable {
        const bool prefer_c16 = mw3_prefers_c16(lookup_copy->proj.spot_json);
        post([this, bp, alive_flag, lookup_copy, prefer_c16, open_hit, launch, done] {
          if (alive_flag.expired()) return;
          if (!alive(bp)) {
            ExactResult cancelled;
            cancelled.status = {Code::kCancelled, "the blueprint window closed", ""};
            done(cancelled);
            return;
          }
          if (const auto late_hit = session_hit(lookup_copy->proj.spot_key)) {
            open_hit(*lookup_copy, *late_hit);
            return;
          }
          launch(*lookup_copy, prefer_c16);
        });
      });
      return;
    }
    launch(l, false);
  });
}

void AppModel::open_blueprint_of(Workspace& exact, ExactDone done) {
  ExactResult r;
  const auto link = exact.exact_link();
  const auto info = link ? parse_exact_link(link->link_json) : std::nullopt;
  if (!link || !info) {
    r.status = {Code::kInvalidArgument, "this window is not an exact solve of a blueprint flop", ""};
    done(r);
    return;
  }
  if (!exact.exact_link_state()) exact.set_exact_link(*link);  // a window that opened the file: its provenance
  const gs::api::PathTranslation t = gs::api::to_blueprint_path(link->link_json, exact.browser().path(), {});
  r.path = t.status.ok() ? t.path : info->path;
  Workspace* bp = link->blueprint && alive(link->blueprint) ? link->blueprint : window_with_solution(info->solution_id);
  if (bp) {
    if (ExactLink* l = exact.exact_link_state()) {
      l->blueprint = bp;
      l->blueprint_title = bp->window_title();
    }
    show_at(*bp, r.path);
    r.window = bp;
    r.message = "Blueprint at " + r.path;
    done(r);
    return;
  }
  for (auto it = closed_files_.rbegin(); it != closed_files_.rend(); ++it) {  // closed this session
    std::error_code ec;
    if (it->first != info->solution_id || !fs::exists(it->second, ec)) continue;
    const bool existed = find(it->second) != nullptr;
    Status st;
    Workspace* w = open_at(it->second, r.path, std::nullopt, &st);
    if (!w) break;
    if (ExactLink* l = exact.exact_link_state()) {
      l->blueprint = w;
      l->blueprint_title = w->window_title();
    }
    r.window = w;
    r.created = !existed;
    r.message = "Blueprint at " + r.path;
    done(r);
    return;
  }
  if (info->solution_id.empty()) {
    r.status = {Code::kNotFound, "the blueprint was not saved when this flop was projected: open it from its window",
                ""};
    done(r);
    return;
  }
  // Its file by solution id (the store, off the UI thread), then open it at the translated node.
  StoreRef store = library_store ? library_store() : StoreRef{};
  const fs::path root = library_root();
  const std::string id = info->solution_id;
  std::weak_ptr<bool> alive_flag = exact_alive_;
  UiPoster post = post_;
  Workspace* ex = &exact;
  const std::string target = r.path;
  exact_worker_.submit([store, root, id, alive_flag, post, ex, target, done, this]() mutable {
    auto file = DeepLinkRouter::resolve_solution_file_off_thread(id, "", root, std::move(store), false);
    post([file, alive_flag, ex, target, done, id, this] {
      if (alive_flag.expired()) return;
      ExactResult r;
      r.path = target;
      if (!file) {
        r.status = {Code::kNotFound, "blueprint not found in the library (" + id + ")", id};
        r.message = "From Blueprint: the blueprint was not found in the library";
        done(r);
        return;
      }
      const bool existed = find(*file) != nullptr;
      Status st;
      Workspace* w = open_at(*file, target, std::nullopt, &st);
      if (!w) {
        r.status = st;
        done(r);
        return;
      }
      if (alive(ex))
        if (ExactLink* l = ex->exact_link_state()) {
          l->blueprint = w;
          l->blueprint_title = w->window_title();
        }
      r.window = w;
      r.created = !existed;
      r.message = "Blueprint at " + target;
      done(r);
    });
  });
}

void AppModel::solve_further(Workspace& exact, ExactDone done) {
  ExactResult r;
  if (!exact.exact_link_state())
    if (const auto l = exact.exact_link()) exact.set_exact_link(*l);
  ExactLink* l = exact.exact_link_state();
  if (!l) {
    r.status = {Code::kInvalidArgument, "this window is not an exact solve of a blueprint flop", ""};
    done(r);
    return;
  }
  if (exact.browse_mode() && exact.can_continue_solution()) {
    // A Full save continues in its window, then saves itself again when it reaches the target.
    l->offer_solve_further = false;
    l->root.exact_queried = false;
    exact.set_exact_autosave(true);
    r.outcome = exact.continue_and_go();
    r.status = r.outcome.status;
    r.window = &exact;
    r.solving = r.status.ok();
    r.message = r.status.ok() ? "Continuing the saved exact solve" : "Solve Further: " + describe(r.status);
    done(r);
    return;
  }
  // A Standard save has no regrets to continue from: solve the same spot again in a new linked window.
  ExactLink next = *l;
  next.offer_solve_further = false;
  next.hit_exploitability_pct.reset();
  next.root.exact_ev.clear();
  next.root.exact_equity.clear();
  next.root.exact_queried = false;
  const std::string spot = exact.active_spot_json();
  const auto info = parse_exact_link(next.derived_from_json);
  const std::string doc_name = exact_document_name(info ? info->board : "", info ? info->root : std::string());
  const std::string cur_path = exact.browser().path();
  bool prefer_c16 = false;
  bool need_mw3_estimate = false;
  if (is_three_way_spot(spot)) {
    if (const auto& eng = exact.document().doc().engine) prefer_c16 = options_use_c16(eng->options_json);
    if (!prefer_c16 && exact.browser().source()) {
      const json prov = json::parse(exact.browser().source()->provenance_json(), nullptr, false);
      if (prov.is_object() && prov.contains("options") && prov["options"].is_object())
        prefer_c16 = prov["options"].value("compressed_16bit", false);
    }
    need_mw3_estimate = !prefer_c16;
  }
  l->offer_solve_further = false;
  auto finish = [this, spot, doc_name, cur_path, next = std::move(next), done](bool use_c16,
                                                                               const std::string& spot_key) mutable {
    ExactResult res;
    const std::string df_json = next.derived_from_json;
    Outcome o;
    Workspace* w = start_exact_solve(spot, doc_name, cur_path, std::move(next), &o, use_c16);
    ExactSolveRecord rec;
    rec.spot_key = spot_key;
    rec.spot_json = spot;
    rec.derived_from_json = df_json;
    rec.window = w;
    note_exact(rec);
    res.window = w;
    res.created = true;
    res.solving = o.status.ok();
    res.outcome = o;
    res.status = o.status;
    res.message = o.status.ok() ? "Solving the spot again in a new window (a Standard save cannot continue)"
                                : "Solve Further: " + describe(o.status);
    done(res);
  };
  if (need_mw3_estimate) {
    Workspace* ex = &exact;
    std::weak_ptr<bool> alive_flag = exact_alive_;
    UiPoster post = post_;
    exact_worker_.submit([spot, ex, alive_flag, post, finish = std::move(finish), done, this]() mutable {
      const bool use_c16 = mw3_prefers_c16(spot);
      const std::string key = gs::api::spot_key_v3(spot).spot_key;
      post([use_c16, key, ex, alive_flag, finish = std::move(finish), done, this]() mutable {
        if (alive_flag.expired()) return;
        if (!alive(ex)) {
          ExactResult cancelled;
          cancelled.status = {Code::kCancelled, "the exact solve window closed", ""};
          done(cancelled);
          return;
        }
        finish(use_c16, key);
      });
    });
    return;
  }
  finish(prefer_c16, gs::api::spot_key_v3(spot).spot_key);
}

// ---- The blueprint's link bar ----------------------------------------------------------------------------------

void AppModel::exact_availability(Workspace& blueprint, std::function<void(const ExactAvailability&)> done) {
  const std::string path = blueprint.browser().path();
  const auto root = flop_decision_of(path);
  if (!root || !blueprint.browser().source()) return;
  auto it = std::find_if(availability_.begin(), availability_.end(), [&](const auto& p) { return p.first == &blueprint; });
  if (it != availability_.end() && it->second.a.root_path == *root) return;  // known or being looked up
  if (it == availability_.end()) it = availability_.insert(availability_.end(), {&blueprint, {}});
  it->second = {};
  it->second.a.root_path = *root;  // pending: a second call for this flop waits for this lookup
  it->second.a.status = {Code::kBusy, "looking up", ""};
  Workspace* bp = &blueprint;
  exact_lookup(blueprint, path, [this, bp, done](ExactLookup& l) {
    if (!alive(bp)) return;
    auto it = std::find_if(availability_.begin(), availability_.end(), [&](const auto& p) { return p.first == bp; });
    if (it == availability_.end()) return;
    it->second.a.status = l.status;
    if (l.status.ok()) it->second.a.root_path = l.proj.root_path;
    it->second.a.spot_key = l.proj.spot_key;
    it->second.library = l.library;
    if (done)
      if (const auto a = availability(*bp)) done(*a);
  });
}

std::optional<AppModel::ExactAvailability> AppModel::availability(const Workspace& blueprint) const {
  const auto it =
      std::find_if(availability_.begin(), availability_.end(), [&](const auto& p) { return p.first == &blueprint; });
  if (it == availability_.end()) return std::nullopt;
  const auto root = flop_decision_of(blueprint.browser().path());
  if (!root || it->second.a.root_path != *root || it->second.a.status.code == Code::kBusy) return std::nullopt;
  ExactAvailability a = it->second.a;
  a.hit.reset();
  a.solving = false;
  if (a.status.ok()) {
    a.hit = session_hit(a.spot_key);
    if (!a.hit && !it->second.library.empty()) a.hit = it->second.library.front();
    a.solving = a.hit && a.hit->window && running(*a.hit->window);
  }
  return a;
}

LinkBar AppModel::link_bar(const Workspace& w) const {
  LinkBar b;
  if (const auto link = w.exact_link()) {
    const auto info = parse_exact_link(link->link_json);
    if (!info) return b;
    b.visible = true;
    std::string who = !link->blueprint_title.empty() ? link->blueprint_title : std::string("its blueprint");
    if (info->is_three_way()) {
      b.text = "Exact for the 3-way projection of " + info->path + " in " + who;
      b.tip = "The blueprint's line as a 3-way postflop spot: the cards of preflop-folded players are ignored and "
              "each seat plays its effective stack behind. Root values: the blueprint's are estimates (≈).";
    } else {
      b.text = "Exact for the heads-up projection of " + info->path + " in " + who;
      b.tip = "The blueprint's line as a heads-up spot: the cards of folded players are ignored and both seats play "
              "the effective stack. Root values: the blueprint's are estimates (≈).";
    }
    NumberFormat f;
    f.units = w.browser().view().units;
    f.big_blind = spot_big_blind(w.active_spot_json());
    b.detail = root_values_text(link->root, f);
    if (link->offer_solve_further && link->hit_exploitability_pct)
      b.detail += std::string(b.detail.empty() ? "" : " · ") + "Saved solve at " + pct(*link->hit_exploitability_pct) +
                  " (target " + pct(link->target_pct) + ")";
    b.buttons = {{"From Blueprint", "analysis.from_blueprint"}, {"Compare with Blueprint…", "analysis.compare_blueprint"}};
    if (link->offer_solve_further) b.buttons.push_back({"Solve Further", "analysis.solve_further"});
    return b;
  }
  if (!w.preflop()) return b;
  const BrowserSnapshot* snap = w.browser().snapshot();
  if (!snap || !exact_solve_applies(snap->node())) return b;
  b.visible = true;
  const bool mw3 = three_way_pot(snap->node());
  const auto a = availability(w);
  // PL7a (plo_ui.md §3.3): SRP flop refusal for Omaha blueprints on the link bar.
  std::string plo_block;
  if ((is_omaha_variant(snap->node().hand_space.variant) ||
       is_omaha_variant(spot_variant(w.active_spot_json()))) &&
      snap->node().header.board.size() == 3) {
    const auto& hdr = snap->node().header;
    double eff = 0.0;
    bool have_eff = false;
    for (int32_t ls : snap->node().live_seats) {
      if (ls >= 0 && size_t(ls) < hdr.stacks.size()) {
        eff = have_eff ? std::min(eff, double(hdr.stacks[size_t(ls)])) : double(hdr.stacks[size_t(ls)]);
        have_eff = true;
      }
    }
    if (have_eff && hdr.pot > 0 && eff / double(hdr.pot) >= 5.0) {
      plo_block = "Single-raised-pot flops are too large to solve exactly. Solve a turn root, or study it in the blueprint.";
    }
  }
  if (!a) {
    if (!plo_block.empty()) {
      b.text = plo_block;
      return b;
    }
    b.text = mw3 ? "3-way flop: the values here are blueprint estimates"
                 : "Heads-up flop: the values here are blueprint estimates";
    b.buttons = {{"Solve This Flop Exactly", "analysis.solve_exact"}};
  } else if (!a->status.ok()) {
    b.text = "This flop cannot be solved exactly: " + a->status.message;
  } else if (a->hit) {
    b.text = mw3 ? (a->solving ? "An exact 3-way solve of this flop is running"
                               : "Exact 3-way solution available for this flop")
                 : (a->solving ? "An exact solve of this flop is running" : "Exact solution available for this flop");
    if (a->hit->exploitability_pct) b.detail = "Exploitability " + pct(*a->hit->exploitability_pct);
    b.buttons = {{"Open Exact Solution", "analysis.solve_exact"}};
  } else if (!plo_block.empty()) {
    b.text = plo_block;
  } else {
    b.text = mw3 ? "3-way flop: no exact solution yet (the values here are blueprint estimates)"
                 : "Heads-up flop: no exact solution yet (the values here are blueprint estimates)";
    b.buttons = {{"Solve This Flop Exactly", "analysis.solve_exact"}};
  }
  return b;
}

// ---- Root values and Compare -----------------------------------------------------------------------------------

bool AppModel::exact_root_due(const Workspace& exact) const {
  if (!exact.browser().source()) return false;
  if (std::find(root_queries_.begin(), root_queries_.end(), &exact) != root_queries_.end()) return false;
  const auto link = exact.exact_link();
  if (!link) return false;
  if (!exact.browse_mode() && running(exact)) return false;
  if (!link->root.exact_queried) return true;
  if (exact.browse_mode()) return false;
  return link->root.exact_iteration != exact.job().progress().values_iteration;
}

void AppModel::refresh_exact_root(Workspace& exact, std::function<void()> done) {
  const SolutionRef xs = exact.browser().source();
  if (!xs) return;
  if (!exact.exact_link_state())
    if (const auto l = exact.exact_link()) exact.set_exact_link(*l);
  ExactLink* link = exact.exact_link_state();
  if (!link) return;
  link->root.exact_queried = true;
  link->root.exact_iteration = exact.browse_mode() ? 0 : exact.job().progress().values_iteration;
  SolutionRef bs;
  std::string bpath;
  if (!link->root.has_blueprint()) {
    const auto info = parse_exact_link(link->link_json);
    Workspace* bp = link->blueprint && alive(link->blueprint) ? link->blueprint
                                                              : window_with_solution(info ? info->solution_id : "");
    if (bp && bp->browser().source() && info) {
      bs = bp->browser().source();
      bpath = info->path;
    }
  }
  root_queries_.push_back(&exact);
  Workspace* ex = &exact;
  std::weak_ptr<bool> alive_flag = exact_alive_;
  UiPoster post = post_;
  exact_worker_.submit([xs, bs, bpath, ex, alive_flag, post, done, this] {
    gs::api::NodeQuery q;
    q.path = "-";
    q.fields = kExactFields;
    q.with_line = false;
    auto xr = std::make_shared<gs::api::NodeView>(xs->navigate(q).node);
    auto br = std::make_shared<gs::api::NodeView>();
    if (bs) {
      q.path = bpath;
      *br = bs->navigate(q).node;
    }
    post([xr, br, ex, alive_flag, done, this] {
      if (alive_flag.expired()) return;
      root_queries_.erase(std::remove(root_queries_.begin(), root_queries_.end(), ex), root_queries_.end());
      if (!alive(ex)) return;
      ExactLink* l = ex->exact_link_state();
      if (!l) return;
      set_exact_root(l->root, *xr);
      if (br->status.ok() && !br->seats.empty() && !l->root.has_blueprint()) set_blueprint_root(l->root, *br);
      if (done) done();
    });
  });
}

void AppModel::compare_with_blueprint(Workspace& exact, std::function<void(const CrossCompare&)> done) {
  if (exact.browser().is_omaha() || exact.omaha()) {  // PL7e-3: the node's default chain
    PloCompareQuery q;
    q.chain.clear();
    compare_with_blueprint(exact, q, std::move(done));
    return;
  }
  compare_impl(exact, nullptr, std::move(done));
}

void AppModel::compare_with_blueprint(Workspace& exact, const PloCompareQuery& query,
                                      std::function<void(const CrossCompare&)> done) {
  if (!exact.browser().is_omaha() && !exact.omaha()) {
    compare_impl(exact, nullptr, std::move(done));
    return;
  }
  PloCompareQuery q = query;
  if (q.chain.empty()) {  // no hand view yet: the node's default chain
    if (const BrowserSnapshot* snap = exact.browser().snapshot()) {
      const auto caps = exact.capabilities();
      q.chain = default_plo_chain(snap->node(), caps ? &*caps : nullptr);
    }
    if (q.chain.empty()) q.chain = PloCompareQuery{}.chain;
  }
  compare_impl(exact, &q, std::move(done));
}

void AppModel::compare_impl(Workspace& exact, const PloCompareQuery* plo, std::function<void(const CrossCompare&)> done) {
  CrossCompare c;
  const auto link = exact.exact_link();
  const auto info = link ? parse_exact_link(link->link_json) : std::nullopt;
  const SolutionRef xs = exact.browser().source();
  if (!link || !info || !xs) {
    c.status = {Code::kInvalidArgument, "this window is not an exact solve of a blueprint flop", ""};
    done(c);
    return;
  }
  Workspace* bp = link->blueprint && alive(link->blueprint) ? link->blueprint : window_with_solution(info->solution_id);
  const SolutionRef bs = bp ? bp->browser().source() : SolutionRef{};
  if (!bs) {
    c.status = {Code::kNotFound, "open the blueprint first (From Blueprint)", ""};
    done(c);
    return;
  }
  const std::string xpath = exact.browser().path();
  const gs::api::PathTranslation t = gs::api::to_blueprint_path(link->link_json, xpath, {});
  if (!t.status.ok()) {
    c.status = t.status;
    done(c);
    return;
  }
  std::string bpath = t.path;
  if (plo && !bp->preflop()) {
    // PL7e-3: a postflop-rooted blueprint (its root is the linked flop decision itself, as the PLO stub blueprint's):
    // the translated path without the "<prefix>/D<flop>" part.
    const gs::api::PathTranslation root = gs::api::to_blueprint_path(link->link_json, "-", {});
    const std::string& r = root.path;
    if (root.status.ok() && !r.empty()) {
      if (bpath == r)
        bpath = "-";
      else if (bpath.size() > r.size() + 1 && bpath.compare(0, r.size(), r) == 0 && bpath[r.size()] == '/')
        bpath = bpath.substr(r.size() + 1);
    }
  }
  const SuitPerm back = inverse_suits(link->suit_map);  // the solve's suits -> the blueprint's
  const SuitPerm fwd = link->suit_map;
  std::weak_ptr<bool> alive_flag = exact_alive_;
  UiPoster post = post_;
  const std::optional<PloCompareQuery> pq = plo ? std::optional<PloCompareQuery>(*plo) : std::nullopt;
  const std::vector<std::string> link_seat_ids = info->seat_ids;
  exact_worker_.submit([xs, bs, xpath, bpath, back, fwd, pq, link_seat_ids, alive_flag, post, done] {
    gs::api::NodeQuery q;
    q.fields = kExactFields | (pq ? 0u : uint32_t(gs::api::kMatchups));
    q.with_line = false;
    auto cc = std::make_shared<CrossCompare>();
    q.path = bpath;
    cc->before = bs->navigate(q).node;
    q.path = xpath;
    cc->after = xs->navigate(q).node;
    if (pq) {
      // PL7e-3: the hand tables of both sides; a blueprint without node views here (PLO4 blueprints serve hand
      // tables at postflop paths only) gets its range-level numbers from the tables.
      cc->plo = true;
      cc->plo_query = *pq;
      cc->before_source = bs;
      cc->after_source = xs;
      cc->before_path = bpath;
      cc->after_path = xpath;
      cc->suit_map = fwd;
      if (!cc->after.status.ok()) {
        cc->status = cc->after.status;
      } else {
        cc->after = permute_node_suits(cc->after, back);
        const gs::api::NodeView after2 = two_seat_view(cc->after);
        for (const auto& s : after2.seats) cc->after_seats.push_back(int(s.index));
        if (!cc->before.status.ok() || cc->before.seats.empty()) {
          // The range-level numbers from the tables over each seat's whole range (as navigate's node), for the
          // blueprint's own seats of the two rows (its numbering need not be the exact solve's {0, 1}).
          gs::api::Status seat_status;
          const std::vector<int> bseats = plo_blueprint_seats(after2, link_seat_ids, bs->spot_json(), seat_status);
          if (seat_status.ok())
            cc->before = plo_range_node(*bs, bpath, after2, bseats);
          else
            cc->before.status = seat_status;
        } else {
          cc->before = three_way_pot(cc->before) ? three_seat_pot_view(cc->before) : two_seat_view(cc->before);
        }
        if (!cc->before.status.ok()) {
          cc->status = cc->before.status;
        } else {
          for (const auto& s : cc->before.seats) cc->before_seats.push_back(int(s.index));
          cc->plo_pages = fetch_plo_compare(*bs, bpath, -1, *xs, xpath, -1, *pq, back);
          cc->status = cc->plo_pages.status;
        }
      }
    } else {
      if (!cc->before.status.ok())
        cc->status = cc->before.status;
      else if (!cc->after.status.ok())
        cc->status = cc->after.status;
      cc->before = three_way_pot(cc->before) ? three_seat_pot_view(cc->before) : two_seat_view(cc->before);
      cc->after = permute_node_suits(cc->after, back);
    }
    cc->before_label = "Blueprint";
    cc->after_label = "Exact";
    post([cc, alive_flag, done] {
      if (alive_flag.expired()) return;
      done(*cc);
    });
  });
}

}  // namespace gs::app
