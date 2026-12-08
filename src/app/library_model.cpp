#include "app/library_model.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <map>
#include <nlohmann/json.hpp>
#include <set>
#include <system_error>

#include "app/errors.hpp"
#include "app/format.hpp"
#include "app/library.hpp"
#include "app/paths.hpp"
#include "app/spot_document.hpp"
#include "gpusolver/api/poker.hpp"

namespace gs::app {

namespace fs = std::filesystem;
using gs::api::Code;
using gs::api::Status;
using nlohmann::json;

StoreRef adopt_store(gs::api::Store* retained) {
  if (!retained) return nullptr;
  return StoreRef(retained, [](gs::api::Store* s) { gs_api_store_release(s); });
}

namespace {

std::string lower_s(std::string s) {
  for (char& c : s) c = char(std::tolower(static_cast<unsigned char>(c)));
  return s;
}

std::string normalize_path_str(const fs::path& p) {
  std::error_code ec;
  fs::path a = fs::absolute(p, ec);
  std::string s = (ec ? p : a).lexically_normal().generic_string();
  while (s.size() > 1 && s.back() == '/') s.pop_back();
  return s;
}

std::string relative_str(const std::string& path, const std::string& root) {
  if (!root.empty() && path.size() > root.size() && path.compare(0, root.size(), root) == 0 && path[root.size()] == '/')
    return path.substr(root.size() + 1);
  return path;
}

bool contains_ci(const std::string& haystack, const std::string& needle) {
  if (needle.empty()) return true;
  return lower_s(haystack).find(lower_s(needle)) != std::string::npos;
}

bool is_legacy_message(const std::string& msg) {
  const std::string l = lower_s(msg);
  return l.find("older version") != std::string::npos || l.find("gs.sol/1") != std::string::npos ||
         l.find("gs.spot/1") != std::string::npos || l.find("gs.spotdoc/1") != std::string::npos;
}

LibraryRecord parse_record(const json& r) {
  LibraryRecord out;
  out.solution_id = r.value("solution_id", "");
  out.spot_key = r.value("spot_key", "");
  out.parent_id = r.value("parent_id", "");
  out.title = r.value("title", "");
  out.save_mode = r.value("save_mode", "standard");
  out.engine = r.value("engine", "");
  out.engine_version = r.value("engine_version", "");
  out.backend = r.value("backend", "");
  out.created = r.value("created", "");
  out.iterations = r.value("iterations", int64_t(0));
  if (r.contains("wall_s") && r["wall_s"].is_number()) out.wall_s = r["wall_s"].get<double>();
  if (r.contains("exploitability_pct") && r["exploitability_pct"].is_number())
    out.exploitability_pct = r["exploitability_pct"].get<double>();
  out.isomorphism = r.value("isomorphism", false);
  out.variant = r.value("variant", "");
  out.board = r.value("board", "");
  out.street = r.value("street", "");
  out.pot = r.value("pot", 0.0);
  out.eff_stack = r.value("eff_stack", 0.0);
  out.bb = r.value("bb", 0.0);
  out.rake_pct = r.value("rake_pct", 0.0);
  out.missing = r.value("missing", false);
  if (r.contains("seats") && r["seats"].is_array()) {
    for (const auto& s : r["seats"]) {
      if (!s.is_object()) continue;
      LibrarySeat seat;
      seat.index = s.value("index", 0);
      seat.id = s.value("id", "");
      seat.role = s.value("role", "");
      if (s.contains("ev") && s["ev"].is_number()) seat.ev = s["ev"].get<double>();
      if (s.contains("equity") && s["equity"].is_number()) seat.equity = s["equity"].get<double>();
      if (s.contains("mes") && s["mes"].is_number()) seat.mes = s["mes"].get<double>();
      out.seats.push_back(std::move(seat));
    }
  }
  if (r.contains("tags") && r["tags"].is_array()) {
    for (const auto& t : r["tags"])
      if (t.is_string()) out.tags.push_back(t.get<std::string>());
  }
  if (r.contains("files") && r["files"].is_array()) {
    for (const auto& f : r["files"]) {
      if (!f.is_object()) continue;
      LibraryFile lf;
      lf.path = f.value("path", "");
      if (f.contains("relative") && f["relative"].is_string()) lf.relative = f["relative"].get<std::string>();
      lf.bytes = f.value("bytes", uint64_t(0));
      lf.mtime = f.value("mtime", "");
      lf.missing = f.value("missing", false);
      out.files.push_back(std::move(lf));
    }
  }
  return out;
}

LibraryDetail parse_detail(const json& r) {
  LibraryDetail d;
  d.record = parse_record(r);
  if (r.contains("spot") && r["spot"].is_object()) d.spot_json = r["spot"].dump();
  if (r.contains("provenance") && r["provenance"].is_object()) {
    const json& prov = r["provenance"];
    d.provenance_json = prov.dump();
    if (prov.contains("metrics") && prov["metrics"].is_object()) {
      const auto& m = prov["metrics"];
      if (m.contains("exploitability_chips") && m["exploitability_chips"].is_number())
        d.exploitability_chips = m["exploitability_chips"].get<double>();
    }
    if (prov.contains("trace") && prov["trace"].is_array()) {
      for (const auto& pt : prov["trace"]) {
        if (pt.is_array() && pt.size() >= 3 && pt[1].is_number() && pt[2].is_number()) {
          // gs.sol/2 provenance.trace stores [iteration, seconds, value] (gsol.cpp:806).
          const double x = pt[1].get<double>(), y = pt[2].get<double>();
          if (std::isfinite(x) && std::isfinite(y)) d.trace.emplace_back(float(x), float(y));
        } else if (pt.is_array() && pt.size() == 2 && pt[0].is_number() && pt[1].is_number()) {
          const double x = pt[0].get<double>(), y = pt[1].get<double>();
          if (std::isfinite(x) && std::isfinite(y)) d.trace.emplace_back(float(x), float(y));
        } else if (pt.is_object() && pt.contains("seconds") && pt.contains("value") &&
                   pt["seconds"].is_number() && pt["value"].is_number()) {
          const double x = pt["seconds"].get<double>(), y = pt["value"].get<double>();
          if (std::isfinite(x) && std::isfinite(y)) d.trace.emplace_back(float(x), float(y));
        }
      }
    }
  }
  return d;
}

const char* sort_name(LibrarySort s) {
  switch (s) {
    case LibrarySort::kCreated: return "created";
    case LibrarySort::kTitle: return "title";
    case LibrarySort::kExploitability: return "exploitability";
    case LibrarySort::kBoard: return "board";
    case LibrarySort::kBytes: return "bytes";
  }
  return "created";
}

std::string format_record_detail(const LibraryRecord& r) {
  std::string s;
  if (r.exploitability_pct) s += NumberFormat::fixed(*r.exploitability_pct, 2) + "% pot";
  if (r.iterations > 0) s += (s.empty() ? "" : " · ") + std::string("it ") + NumberFormat::thousands(r.iterations);
  if (r.bytes() > 0) s += (s.empty() ? "" : " · ") + NumberFormat::bytes(r.bytes());
  if (!r.backend.empty()) s += (s.empty() ? "" : " · ") + r.backend;
  return s;
}

std::string mode_badge(const LibraryRecord& r) {
  if (r.missing) return "Missing";
  if (r.save_mode == "full") return "Full";
  if (r.save_mode == "standard") return "Standard";
  if (r.save_mode == "no_rivers") return "No rivers";
  if (r.save_mode == "no_turns") return "No turns";
  return r.save_mode;
}

struct ScanExtras {
  int total_solutions = 0;
  int full_count = 0;
  std::vector<LibraryTagCount> tags;
  std::vector<LibraryFolderCount> folders;
  std::vector<LibrarySpotDoc> unsolved_spots;
  std::vector<LibraryIssueItem> issues;
};

// Runs on the worker thread after Store::scan("") (or add_file): collects tags, folder counts,
// unsolved .ispot documents under Trees/, and old-version / unreadable files (MC0b decision).
ScanExtras collect_scan_extras(gs::api::Store* store, const fs::path& root) {
  ScanExtras out;
  if (!store) return out;
  const std::string root_norm = normalize_path_str(root);

  // 1. All indexed solutions -> counts, folders, indexed paths, and solved spot keys.
  std::set<std::string> indexed_paths;
  std::set<std::string> solved_spot_keys;
  std::map<std::string, int> folder_counts;
  {
    const json q = {{"schema", "gs.store.query/1"}, {"limit", 10000}, {"include_missing", true}};
    const json resp = json::parse(store->list_json(q.dump()), nullptr, false);
    if (resp.is_object() && resp.contains("records") && resp["records"].is_array()) {
      out.total_solutions = resp.value("total", int(resp["records"].size()));
      for (const auto& r : resp["records"]) {
        if (!r.is_object()) continue;
        if (r.value("save_mode", "") == "full") ++out.full_count;
        if (const std::string sk = r.value("spot_key", ""); !sk.empty()) solved_spot_keys.insert(sk);
        std::set<std::string> rec_folders;
        if (r.contains("files") && r["files"].is_array()) {
          for (const auto& f : r["files"]) {
            if (!f.is_object()) continue;
            const std::string p = f.value("path", "");
            if (!p.empty()) indexed_paths.insert(p);
            if (f.contains("relative") && f["relative"].is_string()) {
              const std::string rel = f["relative"].get<std::string>();
              // Every enclosing folder: selecting a folder lists its subfolders' files too (the Store's
              // folder filter is a prefix), so its count includes them.
              for (size_t slash = rel.find('/'); slash != std::string::npos; slash = rel.find('/', slash + 1))
                rec_folders.insert(rel.substr(0, slash));
            }
          }
        }
        for (const auto& fld : rec_folders) ++folder_counts[fld];
      }
    }
  }
  for (const auto& [fld, count] : folder_counts) {
    std::string label = fld;
    if (label.starts_with("Solutions/")) label = label.substr(10);
    out.folders.push_back({fld, label, count});
  }

  // 2. Tags from Store::tags_json().
  {
    const json tj = json::parse(store->tags_json(), nullptr, false);
    if (tj.is_object() && tj.contains("tags") && tj["tags"].is_array()) {
      for (const auto& t : tj["tags"]) {
        if (!t.is_object()) continue;
        const std::string tag = t.value("tag", "");
        const int count = t.value("count", 0);
        if (!tag.empty() && count > 0) out.tags.push_back({tag, count});
      }
    }
  }

  // The exact (normalized) spots solved under one spot_key, queried only for keys an unsolved .ispot shares.
  std::map<std::string, std::set<std::string>> solved_by_key;
  auto solved_spots_of_key = [&](const std::string& key) -> const std::set<std::string>& {
    auto it = solved_by_key.find(key);
    if (it != solved_by_key.end()) return it->second;
    std::set<std::string>& spots = solved_by_key[key];
    const json q = {{"schema", "gs.store.query/1"}, {"spot_key", key}, {"include", {"spot"}}, {"limit", 10000}};
    const json resp = json::parse(store->list_json(q.dump()), nullptr, false);
    if (resp.is_object() && resp.contains("records") && resp["records"].is_array())
      for (const auto& r : resp["records"])
        if (r.is_object() && r.contains("spot") && r["spot"].is_object())
          if (const auto c = gs::api::check_spot(r["spot"].dump()); !c.normalized_json.empty())
            spots.insert(c.normalized_json);
    return spots;
  };

  // 3. Walk library root to discover:
  //    (a) .isol files NOT indexed by Store -> probe to flag old-version ("Made by an older version") vs corrupt;
  //    (b) .ispot files under Trees/ -> old-version (gs.spot/1) vs valid spots without a solution.
  const fs::path trees_dir = library_folder(root, LibraryFolder::kTrees);
  const std::string trees_norm = normalize_path_str(trees_dir);
  std::function<void(const fs::path&, int)> walk = [&](const fs::path& dir, int depth) {
    if (depth > 8) return;
    std::error_code ec;
    for (fs::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
      const fs::path p = it->path();
      const std::string fname = p.filename().string();
      if (fname.empty() || fname[0] == '.') continue;  // skips .index and hidden files
      std::error_code e2;
      if (it->is_directory(e2) && !it->is_symlink(e2)) {
        walk(p, depth + 1);
        continue;
      }
      if (!it->is_regular_file(e2)) continue;
      const std::string ext = lower_s(p.extension().string());
      const std::string norm = normalize_path_str(p);
      const uint64_t bytes = fs::file_size(p, e2);
      if (ext == ".isol") {
        if (indexed_paths.count(norm)) continue;  // already valid and indexed
        const gs::api::SolutionProbe pr = gs::api::probe_solution(norm);
        if (!pr.status.ok()) {
          LibraryIssueItem item;
          item.path = p;
          item.relative = relative_str(norm, root_norm);
          item.file_name = fname;
          item.bytes = bytes;
          item.is_solution = true;
          item.is_legacy = is_legacy_message(pr.status.message);
          item.status_label = item.is_legacy ? "Made by an older version" : "Unreadable solution";
          item.message = pr.status.message.empty() ? describe(pr.status) : pr.status.message;
          out.issues.push_back(std::move(item));
        }
      } else if (ext == ".ispot" && norm.size() > trees_norm.size() &&
                 norm.compare(0, trees_norm.size(), trees_norm) == 0 && norm[trees_norm.size()] == '/') {
        Status st;
        const auto doc = load_spot_document(p, &st);
        if (!doc) {
          LibraryIssueItem item;
          item.path = p;
          item.relative = relative_str(norm, root_norm);
          item.file_name = fname;
          item.bytes = bytes;
          item.is_solution = false;
          item.is_legacy = st.code == Code::kFormat && is_legacy_message(st.message);
          item.status_label = item.is_legacy ? "Made by an older version" : "Unreadable spot";
          item.message = st.message.empty() ? describe(st) : st.message;
          out.issues.push_back(std::move(item));
        } else {
          const gs::api::SpotCheck chk = gs::api::check_spot(doc->spot_json);
          // spot_key groups suit-isomorphic spots (MC0b): QhJs2s8d3c shares a key with QsJh2h8d3c but is
          // another spot. A spot counts as solved only when a solution of its key has exactly this spot.
          if (!chk.spot_key.empty() && solved_spot_keys.count(chk.spot_key) &&
              solved_spots_of_key(chk.spot_key).count(chk.normalized_json))
            continue;
          LibrarySpotDoc sd;
          sd.path = p;
          sd.relative = relative_str(norm, root_norm);
          sd.title = doc->name.empty() ? p.stem().string() : doc->name;
          sd.spot_key = chk.spot_key;
          sd.bytes = bytes;
          const json sp = json::parse(doc->spot_json, nullptr, false);
          if (sp.is_object()) {
            if (sp.contains("start") && sp["start"].is_object()) {
              sd.board = sp["start"].value("board", "");
              const double pot = sp["start"].value("pot", 0.0);
              if (!sd.board.empty()) sd.summary = sd.board;
              if (pot > 0) sd.summary += (sd.summary.empty() ? "" : " · ") + std::string("pot ") + NumberFormat::fixed(pot, 1);
            }
          }
          if (sd.summary.empty()) sd.summary = NumberFormat::bytes(bytes);
          out.unsolved_spots.push_back(std::move(sd));
        }
      }
    }
  };
  std::error_code ec;
  if (!root.empty() && fs::is_directory(root, ec)) walk(root, 0);

  std::sort(out.unsolved_spots.begin(), out.unsolved_spots.end(),
            [](const LibrarySpotDoc& a, const LibrarySpotDoc& b) { return lower_s(a.title) < lower_s(b.title); });
  std::sort(out.issues.begin(), out.issues.end(), [](const LibraryIssueItem& a, const LibraryIssueItem& b) {
    if (a.is_legacy != b.is_legacy) return a.is_legacy > b.is_legacy;  // older-version files first
    return lower_s(a.file_name) < lower_s(b.file_name);
  });
  return out;
}

}  // namespace

std::string LibraryRecord::primary_path() const {
  for (const auto& f : files)
    if (!f.missing && !f.path.empty()) return f.path;
  return files.empty() ? std::string() : files.front().path;
}

std::string LibraryRecord::file_name() const {
  const std::string p = primary_path();
  return p.empty() ? std::string() : fs::path(p).filename().string();
}

uint64_t LibraryRecord::bytes() const {
  for (const auto& f : files)
    if (!f.missing) return f.bytes;
  return files.empty() ? 0 : files.front().bytes;
}

std::vector<std::string> parse_tags_input(std::string_view text) {
  std::vector<std::string> out;
  size_t pos = 0;
  while (pos <= text.size()) {
    const size_t comma = text.find(',', pos);
    std::string_view part =
        text.substr(pos, comma == std::string_view::npos ? std::string_view::npos : comma - pos);
    while (!part.empty() && std::isspace(static_cast<unsigned char>(part.front()))) part.remove_prefix(1);
    while (!part.empty() && std::isspace(static_cast<unsigned char>(part.back()))) part.remove_suffix(1);
    if (!part.empty()) out.emplace_back(part);
    if (comma == std::string_view::npos) break;
    pos = comma + 1;
  }
  return out;
}

std::string format_tags_input(const std::vector<std::string>& tags) {
  std::string out;
  for (size_t i = 0; i < tags.size(); ++i) {
    if (i) out += ", ";
    out += tags[i];
  }
  return out;
}

// ---------------------------------------------------------------------------------------------------------
// LibraryModel
// ---------------------------------------------------------------------------------------------------------

LibraryModel::LibraryModel(UiPoster post_to_ui) : post_(std::move(post_to_ui)) {}

LibraryModel::~LibraryModel() { alive_->store(false, std::memory_order_release); }

void LibraryModel::post(UiTask task) {
  if (!post_) return;
  auto alive = alive_;
  post_([alive = std::move(alive), task = std::move(task)]() mutable {
    if (alive->load(std::memory_order_acquire)) task();
  });
}

void LibraryModel::notify() {
  if (on_changed) on_changed();
}

int LibraryModel::legacy_count() const {
  int n = 0;
  for (const auto& i : issues_)
    if (i.is_legacy) ++n;
  return n;
}

void LibraryModel::set_root(const fs::path& root) {
  root_ = root;
  ++root_gen_;
  store_.reset();
  records_.clear();
  unsolved_spots_.clear();
  issues_.clear();
  tags_.clear();
  folders_.clear();
  rows_.clear();
  detail_.reset();
  total_solutions_ = 0;
  full_count_ = 0;
  error_.clear();
  search_error_.clear();
  pending_add_files_.clear();
  if (root_.empty()) {
    scanning_ = false;
    status_text_ = "No library folder configured";
    notify();
    return;
  }
  // Open Store and perform initial scan completely off the UI thread (gui_contracts.md §4.6).
  scanning_ = true;
  status_text_ = "Scanning library...";
  notify();
  const fs::path target = root_;
  const uint64_t rgen = root_gen_;
  worker_.submit([this, target, rgen] {
    ensure_library(target);
    Status open_st;
    StoreRef opened = adopt_store(gs::api::store_open(target.string(), open_st));
    gs::api::StoreScan scan;
    ScanExtras extras;
    if (opened) {
      scan = opened->scan("");
      extras = collect_scan_extras(opened.get(), target);
    }
    post([this, opened = std::move(opened), open_st, scan, extras = std::move(extras), rgen]() mutable {
      if (rgen != root_gen_) return;
      scanning_ = false;
      if (!opened) {
        error_ = describe(open_st);
        status_text_ = "Library index error: " + error_;
        notify();
        return;
      }
      store_ = std::move(opened);
      total_solutions_ = extras.total_solutions;
      full_count_ = extras.full_count;
      tags_ = std::move(extras.tags);
      folders_ = std::move(extras.folders);
      unsolved_spots_ = std::move(extras.unsolved_spots);
      issues_ = std::move(extras.issues);
      if (!scan.status.ok()) {
        error_ = describe(scan.status);
        status_text_ = "Scan failed: " + error_;
      } else {
        const int leg = legacy_count();
        std::string msg = std::to_string(total_solutions_) + (total_solutions_ == 1 ? " solution" : " solutions");
        if (!unsolved_spots_.empty())
          msg += " · " + std::to_string(unsolved_spots_.size()) +
                 (unsolved_spots_.size() == 1 ? " spot without solution" : " spots without solution");
        if (leg > 0) msg += " · " + std::to_string(leg) + " older version";
        status_text_ = std::move(msg);
      }
      auto queued = std::move(pending_add_files_);
      pending_add_files_.clear();
      for (const auto& f : queued) add_file(f);
      query();
    });
  });
}

void LibraryModel::rescan() {
  if (!store_) {
    if (!root_.empty() && !scanning_) set_root(root_);
    return;
  }
  scanning_ = true;
  status_text_ = "Scanning library...";
  error_.clear();
  notify();
  const StoreRef st = store_;
  const fs::path root = root_;
  const uint64_t rgen = root_gen_;
  worker_.submit([this, st, root, rgen] {
    const gs::api::StoreScan scan = st->scan("");
    ScanExtras extras = collect_scan_extras(st.get(), root);
    post([this, scan, extras = std::move(extras), rgen]() mutable {
      if (rgen != root_gen_) return;
      scanning_ = false;
      total_solutions_ = extras.total_solutions;
      full_count_ = extras.full_count;
      tags_ = std::move(extras.tags);
      folders_ = std::move(extras.folders);
      unsolved_spots_ = std::move(extras.unsolved_spots);
      issues_ = std::move(extras.issues);
      if (!scan.status.ok()) {
        error_ = describe(scan.status);
        status_text_ = "Scan failed: " + error_;
      } else {
        const int leg = legacy_count();
        std::string msg = std::to_string(total_solutions_) + (total_solutions_ == 1 ? " solution" : " solutions");
        if (!unsolved_spots_.empty())
          msg += " · " + std::to_string(unsolved_spots_.size()) +
                 (unsolved_spots_.size() == 1 ? " spot without solution" : " spots without solution");
        if (leg > 0) msg += " · " + std::to_string(leg) + " older version";
        status_text_ = std::move(msg);
      }
      query();
    });
  });
}

void LibraryModel::add_file(const fs::path& file) {
  if (file.empty()) return;
  if (!store_) {
    if (scanning_) pending_add_files_.push_back(file);
    return;
  }
  const StoreRef st = store_;
  const fs::path root = root_;
  const uint64_t rgen = root_gen_;
  worker_.submit([this, st, root, file, rgen] {
    st->add_file(file.string());
    ScanExtras extras = collect_scan_extras(st.get(), root);
    post([this, extras = std::move(extras), rgen]() mutable {
      if (rgen != root_gen_) return;
      total_solutions_ = extras.total_solutions;
      full_count_ = extras.full_count;
      tags_ = std::move(extras.tags);
      folders_ = std::move(extras.folders);
      unsolved_spots_ = std::move(extras.unsolved_spots);
      issues_ = std::move(extras.issues);
      const int leg = legacy_count();
      std::string msg = std::to_string(total_solutions_) + (total_solutions_ == 1 ? " solution" : " solutions");
      if (!unsolved_spots_.empty())
        msg += " · " + std::to_string(unsolved_spots_.size()) +
               (unsolved_spots_.size() == 1 ? " spot without solution" : " spots without solution");
      if (leg > 0) msg += " · " + std::to_string(leg) + " older version";
      status_text_ = std::move(msg);
      query();
    });
  });
}

void LibraryModel::set_section(LibrarySection section, std::string arg) {
  section_ = section;
  section_arg_ = std::move(arg);
  if (section_ == LibrarySection::kUnsolvedSpots || section_ == LibrarySection::kOlderVersion) {
    search_error_.clear();
    rebuild_rows();
    notify();
    return;
  }
  query();
}

void LibraryModel::set_search(std::string text) {
  if (search_ == text) return;
  search_ = std::move(text);
  if (section_ == LibrarySection::kUnsolvedSpots || section_ == LibrarySection::kOlderVersion) {
    search_error_.clear();
    rebuild_rows();
    notify();
    return;
  }
  query();
}

void LibraryModel::set_sort(LibrarySort sort, bool descending) {
  sort_ = sort;
  descending_ = descending;
  query();
}

void LibraryModel::set_group_by_spot(bool on) {
  if (group_by_spot_ == on) return;
  group_by_spot_ = on;
  rebuild_rows();
  notify();
}

void LibraryModel::query() {
  if (section_ == LibrarySection::kUnsolvedSpots || section_ == LibrarySection::kOlderVersion) {
    rebuild_rows();
    notify();
    return;
  }
  if (!store_) {
    records_.clear();
    rebuild_rows();
    notify();
    return;
  }
  json q = {{"schema", "gs.store.query/1"},
            {"order_by", sort_name(section_ == LibrarySection::kRecent ? LibrarySort::kCreated : sort_)},
            {"descending", section_ == LibrarySection::kRecent ? true : descending_},
            {"limit", section_ == LibrarySection::kRecent ? kRecentLimit : 2000},
            {"include_missing", true}};
  std::string text = search_;
  if (section_ == LibrarySection::kFull) {
    text = text.empty() ? std::string("mode:full") : ("mode:full " + text);
  }
  if (!text.empty()) q["text"] = text;
  if (section_ == LibrarySection::kFolder && !section_arg_.empty()) q["folder"] = section_arg_;
  if (section_ == LibrarySection::kTag && !section_arg_.empty()) q["tags"] = json::array({section_arg_});

  loading_ = true;
  const uint64_t qgen = ++query_gen_;
  const uint64_t rgen = root_gen_;
  const StoreRef st = store_;
  const std::string qstr = q.dump();
  worker_.submit([this, st, qstr, qgen, rgen] {
    const std::string resp = st->list_json(qstr);
    post([this, resp, qgen, rgen] {
      if (rgen != root_gen_ || qgen != query_gen_) return;
      loading_ = false;
      const json j = json::parse(resp, nullptr, false);
      if (!j.is_object()) {
        search_error_ = "Invalid index response";
        records_.clear();
        rebuild_rows();
        notify();
        return;
      }
      const auto st_it = j.find("status");
      if (st_it != j.end() && st_it->is_object() && st_it->value("code", "ok") != "ok") {
        search_error_ = st_it->value("message", "Invalid search query");
        records_.clear();
        rebuild_rows();
        notify();
        return;
      }
      search_error_.clear();
      records_.clear();
      if (j.contains("records") && j["records"].is_array()) {
        for (const auto& r : j["records"])
          if (r.is_object()) records_.push_back(parse_record(r));
      }
      listed_total_ = std::max(j.value("total", int(records_.size())), int(records_.size()));
      rebuild_rows();
      notify();
    });
  });
}

void LibraryModel::load_detail(const std::string& solution_id) {
  if (!store_ || solution_id.empty()) {
    detail_.reset();
    notify();
    return;
  }
  const uint64_t dgen = ++detail_gen_;
  const uint64_t rgen = root_gen_;
  const StoreRef st = store_;
  worker_.submit([this, st, solution_id, dgen, rgen] {
    const std::string resp = st->get_json(solution_id);
    post([this, resp, dgen, rgen] {
      if (rgen != root_gen_ || dgen != detail_gen_) return;
      const json j = json::parse(resp, nullptr, false);
      if (j.is_object() && j.contains("records") && j["records"].is_array() && !j["records"].empty() &&
          j["records"][0].is_object()) {
        detail_ = parse_detail(j["records"][0]);
      } else {
        detail_.reset();
      }
      notify();
    });
  });
}

void LibraryModel::set_tags(const std::string& solution_id, const std::vector<std::string>& tags) {
  if (!store_ || solution_id.empty()) return;
  status_text_ = "Saving tags...";
  notify();
  const StoreRef st = store_;
  const uint64_t rgen = root_gen_;
  worker_.submit([this, st, solution_id, tags, rgen] {
    const Status res = st->set_tags(solution_id, tags);
    const std::string tags_resp = st->tags_json();
    const std::string detail_resp = st->get_json(solution_id);
    post([this, res, tags_resp, detail_resp, rgen] {
      if (rgen != root_gen_) return;
      if (!res.ok()) {
        error_ = describe(res);
        status_text_ = "Tags: " + error_;
        notify();
        return;
      }
      error_.clear();
      tags_.clear();
      const json tj = json::parse(tags_resp, nullptr, false);
      if (tj.is_object() && tj.contains("tags") && tj["tags"].is_array()) {
        for (const auto& t : tj["tags"]) {
          if (!t.is_object()) continue;
          const std::string tag = t.value("tag", "");
          const int count = t.value("count", 0);
          if (!tag.empty() && count > 0) tags_.push_back({tag, count});
        }
      }
      const json dj = json::parse(detail_resp, nullptr, false);
      if (dj.is_object() && dj.contains("records") && dj["records"].is_array() && !dj["records"].empty())
        detail_ = parse_detail(dj["records"][0]);
      status_text_ = "Tags saved";
      query();
    });
  });
}

void LibraryModel::remove_solution(const std::string& solution_id, bool delete_file) {
  if (!store_ || solution_id.empty()) return;
  const StoreRef st = store_;
  const fs::path root = root_;
  const uint64_t rgen = root_gen_;
  worker_.submit([this, st, root, solution_id, delete_file, rgen] {
    const Status res = st->remove(solution_id, delete_file);
    ScanExtras extras = collect_scan_extras(st.get(), root);
    post([this, res, solution_id, delete_file, extras = std::move(extras), rgen]() mutable {
      if (rgen != root_gen_) return;
      if (!res.ok()) {
        error_ = describe(res);
        status_text_ = "Remove failed: " + error_;
        notify();
        return;
      }
      error_.clear();
      if (detail_ && detail_->record.solution_id == solution_id) detail_.reset();
      total_solutions_ = extras.total_solutions;
      full_count_ = extras.full_count;
      tags_ = std::move(extras.tags);
      folders_ = std::move(extras.folders);
      unsolved_spots_ = std::move(extras.unsolved_spots);
      issues_ = std::move(extras.issues);
      status_text_ = delete_file ? "Deleted solution file" : "Removed from index";
      query();
    });
  });
}

void LibraryModel::delete_disk_file(const fs::path& file) {
  if (file.empty()) return;
  const fs::path target = file;
  worker_.submit([this, target] {
    std::error_code ec;
    const bool ok = fs::remove(target, ec) || !ec;
    const std::string msg = ec ? ec.message() : std::string();
    post([this, ok, msg, name = target.filename().string()] {
      if (!ok) {
        error_ = "Cannot delete " + name + ": " + msg;
        status_text_ = error_;
        notify();
        return;
      }
      status_text_ = "Deleted " + name;
      rescan();
    });
  });
}

void LibraryModel::rebuild_rows() {
  rows_.clear();
  if (section_ == LibrarySection::kUnsolvedSpots) {
    for (size_t i = 0; i < unsolved_spots_.size(); ++i) {
      const auto& s = unsolved_spots_[i];
      if (!search_.empty() && !contains_ci(s.title + " " + s.board + " " + s.relative, search_)) continue;
      LibraryRow row;
      row.kind = LibraryRow::Kind::kSpotDoc;
      row.index = int(i);
      row.title = s.title;
      row.subtitle = s.relative;
      row.badge = "No solution";
      row.detail = s.summary;
      rows_.push_back(std::move(row));
    }
    return;
  }
  if (section_ == LibrarySection::kOlderVersion) {
    for (size_t i = 0; i < issues_.size(); ++i) {
      const auto& it = issues_[i];
      if (!it.is_legacy) continue;
      if (!search_.empty() && !contains_ci(it.file_name + " " + it.status_label + " " + it.message, search_)) continue;
      LibraryRow row;
      row.kind = LibraryRow::Kind::kIssue;
      row.index = int(i);
      row.title = it.file_name;
      row.subtitle = it.relative;
      row.badge = it.status_label;
      row.detail = NumberFormat::bytes(it.bytes) + (it.is_solution ? " · solution" : " · spot");
      row.legacy = it.is_legacy;
      rows_.push_back(std::move(row));
    }
    return;
  }

  auto make_solution_row = [&](size_t i) {
    const auto& r = records_[i];
    LibraryRow row;
    row.kind = LibraryRow::Kind::kSolution;
    row.index = int(i);
    row.title = r.title.empty() ? r.file_name() : r.title;
    row.subtitle = r.file_name();
    row.badge = mode_badge(r);
    row.detail = format_record_detail(r);
    row.tags_text = format_tags_input(r.tags);
    row.missing = r.missing;
    row.resumable = r.resumable();
    return row;
  };

  if (group_by_spot_ && !records_.empty()) {
    // Group by spot_key (MC0b: suit-isomorphic spots share spot_key, while each row keeps its own board/title).
    std::vector<std::string> group_order;
    std::map<std::string, std::vector<size_t>> groups;
    for (size_t i = 0; i < records_.size(); ++i) {
      const std::string& k = records_[i].spot_key;
      if (!groups.count(k)) group_order.push_back(k);
      groups[k].push_back(i);
    }
    for (const auto& k : group_order) {
      const auto& idxs = groups[k];
      if (idxs.size() > 1) {
        const auto& first = records_[idxs.front()];
        LibraryRow hdr;
        hdr.kind = LibraryRow::Kind::kGroupHeader;
        hdr.index = -1;
        hdr.title = first.title;
        hdr.badge = std::to_string(idxs.size()) + " solutions";
        hdr.detail = "Spot group (" + first.board + ")";
        hdr.subtitle = hdr.badge + " · " + hdr.detail;
        rows_.push_back(std::move(hdr));
      }
      for (const size_t i : idxs) rows_.push_back(make_solution_row(i));
    }
  } else {
    for (size_t i = 0; i < records_.size(); ++i) rows_.push_back(make_solution_row(i));
  }

  // MC0b decision: in "All", also list old-version files explicitly as "Made by an older version" instead of
  // hiding them behind a scan-error counter.
  if (section_ == LibrarySection::kAll && search_error_.empty()) {
    const bool has_structured_filter = search_.find(':') != std::string::npos || search_.find('<') != std::string::npos;
    if (!has_structured_filter) {
      for (size_t i = 0; i < issues_.size(); ++i) {
        const auto& it = issues_[i];
        if (!it.is_legacy) continue;
        if (!search_.empty() && !contains_ci(it.file_name + " " + it.status_label + " " + it.relative, search_))
          continue;
        LibraryRow row;
        row.kind = LibraryRow::Kind::kIssue;
        row.index = int(i);
        row.title = it.file_name;
        row.subtitle = it.relative;
        row.badge = it.status_label;
        row.detail = NumberFormat::bytes(it.bytes) + (it.is_solution ? " · solution" : " · spot");
        row.legacy = true;
        rows_.push_back(std::move(row));
      }
    }
  }
}

}  // namespace gs::app
