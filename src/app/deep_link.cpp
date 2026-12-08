#include "app/deep_link.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <charconv>
#include <nlohmann/json.hpp>
#include <system_error>

#include "app/app_model.hpp"
#include "app/node_path.hpp"
#include "app/paths.hpp"
#include "app/spot_document.hpp"
#include "app/workspace.hpp"
#include "gpusolver/api/poker.hpp"

namespace gs::app {

namespace fs = std::filesystem;
using gs::api::Code;
using gs::api::Status;
using nlohmann::json;

namespace {

int hex_val(char c) {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'A' && c <= 'F') return c - 'A' + 10;
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  return -1;
}

std::string pct_encode(std::string_view s, bool keep_slash_colon) {
  static constexpr char kHex[] = "0123456789ABCDEF";
  std::string out;
  out.reserve(s.size());
  for (const unsigned char c : s) {
    const bool safe = std::isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~' ||
                      (keep_slash_colon && (c == '/' || c == ':'));
    if (safe) {
      out += char(c);
    } else {
      out += '%';
      out += kHex[c >> 4];
      out += kHex[c & 15];
    }
  }
  return out;
}

// Percent-decode; '+' stays literal (node_paths.md §3: seat ids like UTG+1).
std::string pct_decode(std::string_view s) {
  std::string out;
  out.reserve(s.size());
  for (size_t i = 0; i < s.size(); ++i) {
    if (s[i] == '%' && i + 2 < s.size()) {
      const int hi = hex_val(s[i + 1]);
      const int lo = hex_val(s[i + 2]);
      if (hi >= 0 && lo >= 0) {
        out += char((hi << 4) | lo);
        i += 2;
        continue;
      }
    }
    out += s[i];
  }
  return out;
}

std::string_view trim_sv(std::string_view s) {
  while (!s.empty() && std::isspace(static_cast<unsigned char>(s.front()))) s.remove_prefix(1);
  while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back()))) s.remove_suffix(1);
  return s;
}

std::string lower_str(std::string_view s) {
  std::string out(s);
  for (char& c : out) c = char(std::tolower(static_cast<unsigned char>(c)));
  return out;
}

bool probe_matches_id(const fs::path& p, const std::string& solution_id) {
  std::error_code ec;
  if (p.empty() || !fs::is_regular_file(p, ec)) return false;
  const gs::api::SolutionProbe pr = gs::api::probe_solution(p.string());
  if (!pr.status.ok()) return false;
  if (!pr.solution_id.empty()) return pr.solution_id == solution_id;
  const json h = json::parse(pr.header_json, nullptr, false);
  return h.is_object() && h.value("solution_id", "") == solution_id;
}

std::optional<fs::path> first_existing_from_store_json(const std::string& list_json) {
  const json j = json::parse(list_json, nullptr, false);
  if (!j.is_object()) return std::nullopt;
  const auto recs = j.find("records");
  if (recs == j.end() || !recs->is_array() || recs->empty()) return std::nullopt;
  const json& rec = (*recs)[0];
  const auto files = rec.find("files");
  if (files == rec.end() || !files->is_array()) return std::nullopt;
  std::error_code ec;
  for (const auto& f : *files) {
    if (!f.is_object()) continue;
    const std::string path = f.value("path", "");
    if (!path.empty() && fs::is_regular_file(path, ec)) return fs::path(path);
  }
  return std::nullopt;
}

std::optional<fs::path> resolve_with_params(const std::string& solution_id, const std::string& file_hint,
                                            const fs::path& root, gs::api::Store* store, bool allow_rescan) {
  if (solution_id.empty()) return std::nullopt;

  // 1. Verify file hint (exact path, or relative to library root / Solutions folder).
  if (!file_hint.empty()) {
    const fs::path h(file_hint);
    std::vector<fs::path> candidates;
    if (h.is_absolute()) {
      candidates.push_back(h);
    } else {
      if (!root.empty()) {
        candidates.push_back(library_folder(root, LibraryFolder::kSolutions) / h);
        candidates.push_back(root / h);
      }
      candidates.push_back(h);
    }
    for (const auto& c : candidates)
      if (probe_matches_id(c, solution_id)) return c;
  }

  // 2. Query the Store index by SolutionID (D36).
  auto lookup_store = [&](gs::api::Store* st) -> std::optional<fs::path> {
    if (!st) return std::nullopt;
    if (auto p = first_existing_from_store_json(st->get_json(solution_id)))
      if (probe_matches_id(*p, solution_id)) return p;
    if (!allow_rescan) return std::nullopt;
    // The Library folder may have been moved since the last scan: rescan once and retry.
    st->rescan();
    if (auto p = first_existing_from_store_json(st->get_json(solution_id)))
      if (probe_matches_id(*p, solution_id)) return p;
    return std::nullopt;
  };
  if (store) {
    if (auto p = lookup_store(store)) return p;
  } else if (allow_rescan && !root.empty()) {
    // Fallback when no long-lived Store was attached: open the library's Store on demand.
    Status st;
    if (gs::api::Store* tmp = gs::api::store_open(root.string(), st)) {
      auto p = lookup_store(tmp);
      gs_api_store_release(tmp);
      if (p) return p;
    }
  }
  return std::nullopt;
}

}  // namespace

std::string base64url_encode(std::string_view raw) {
  static constexpr char kAlpha[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
  std::string out;
  out.reserve((raw.size() * 4 + 2) / 3);
  size_t i = 0;
  while (i + 3 <= raw.size()) {
    const uint32_t v = (uint32_t(static_cast<unsigned char>(raw[i])) << 16) |
                       (uint32_t(static_cast<unsigned char>(raw[i + 1])) << 8) |
                       uint32_t(static_cast<unsigned char>(raw[i + 2]));
    out += kAlpha[(v >> 18) & 63];
    out += kAlpha[(v >> 12) & 63];
    out += kAlpha[(v >> 6) & 63];
    out += kAlpha[v & 63];
    i += 3;
  }
  const size_t rem = raw.size() - i;
  if (rem == 1) {
    const uint32_t v = uint32_t(static_cast<unsigned char>(raw[i])) << 16;
    out += kAlpha[(v >> 18) & 63];
    out += kAlpha[(v >> 12) & 63];
  } else if (rem == 2) {
    const uint32_t v = (uint32_t(static_cast<unsigned char>(raw[i])) << 16) |
                       (uint32_t(static_cast<unsigned char>(raw[i + 1])) << 8);
    out += kAlpha[(v >> 18) & 63];
    out += kAlpha[(v >> 12) & 63];
    out += kAlpha[(v >> 6) & 63];
  }
  return out;
}

std::optional<std::string> base64url_decode(std::string_view b64) {
  static constexpr auto make_table = [] {
    std::array<int8_t, 256> t{};
    t.fill(-1);
    for (int i = 0; i < 26; ++i) t[size_t('A' + i)] = int8_t(i);
    for (int i = 0; i < 26; ++i) t[size_t('a' + i)] = int8_t(26 + i);
    for (int i = 0; i < 10; ++i) t[size_t('0' + i)] = int8_t(52 + i);
    t[size_t('-')] = 62;
    t[size_t('+')] = 62;
    t[size_t('_')] = 63;
    t[size_t('/')] = 63;
    return t;
  };
  static constexpr auto kTable = make_table();

  while (!b64.empty() && b64.back() == '=') b64.remove_suffix(1);
  if (b64.size() % 4 == 1) return std::nullopt;
  std::string out;
  out.reserve((b64.size() * 3) / 4);
  uint32_t acc = 0;
  int bits = 0;
  for (const unsigned char c : b64) {
    const int8_t v = kTable[c];
    if (v < 0) return std::nullopt;
    acc = (acc << 6) | uint32_t(v);
    bits += 6;
    if (bits >= 8) {
      bits -= 8;
      out += char((acc >> bits) & 0xFF);
    }
  }
  return out;
}

std::string encode_link_view(const ViewState& v) {
  std::string s = "t=";
  s += v.tab == Tab::kBrowser ? "browser" : "tree";
  s += ";m=";
  s += mode_name(v.mode);
  s += ";g=";
  s += v.grid.kind == GridSelection::Kind::kActor ? "actor"
       : v.grid.kind == GridSelection::Kind::kAll ? "all"
                                                  : std::to_string(v.grid.seat);
  s += ";u=";
  s += v.units == Units::kPotPercent ? "pot" : v.units == Units::kBigBlinds ? "bb" : "chips";
  if (!v.filter.empty()) {
    json fj = json::object();
    if (!v.filter.picks.empty()) {
      json arr = json::array();
      for (const auto& p : v.filter.picks) arr.push_back((p.negated ? "!" : "") + p.row);
      fj["picks"] = std::move(arr);
    } else if (!v.filter.typed.empty()) {
      fj["expr"] = v.filter.typed;
    }
    if (!v.filter.suits.empty()) {
      json arr = json::array();
      for (const uint8_t m : v.filter.suits) arr.push_back(int(m));
      fj["suits"] = std::move(arr);
    }
    s += ";f=" + base64url_encode(fj.dump());
  }
  return s;
}

ViewState decode_link_view(std::string_view s) {
  if (s.find('&') != std::string_view::npos && s.find(';') == std::string_view::npos) return ViewState::decode(s);
  ViewState v;
  v.tab = Tab::kBrowser;  // node_paths.md §6 default when absent
  while (!s.empty()) {
    const size_t sep = s.find(';');
    const std::string_view item = s.substr(0, sep);
    s = sep == std::string_view::npos ? std::string_view{} : s.substr(sep + 1);
    if (item.empty()) continue;
    const size_t eq = item.find('=');
    const std::string_view key = item.substr(0, eq);
    const std::string_view val = eq == std::string_view::npos ? std::string_view{} : item.substr(eq + 1);
    if (key == "t" || key == "tab") {
      v.tab = val == "tree" ? Tab::kTree : Tab::kBrowser;
    } else if (key == "m" || key == "mode") {
      v.mode = mode_from_name(val).value_or(ViewMode::kStrategy);
    } else if (key == "g" || key == "grid") {
      int seat = 0;
      const auto r = std::from_chars(val.data(), val.data() + val.size(), seat);
      if (val == "all")
        v.grid = {GridSelection::Kind::kAll, 0};
      else if (r.ec == std::errc() && r.ptr == val.data() + val.size() && seat >= 0)
        v.grid = {GridSelection::Kind::kSeat, seat};
      else
        v.grid = {};
    } else if (key == "u" || key == "units") {
      v.units = (val == "pot" || val == "pct") ? Units::kPotPercent : val == "bb" ? Units::kBigBlinds : Units::kChips;
    } else if (key == "f") {
      if (const auto raw = base64url_decode(val)) {
        const json fj = json::parse(*raw, nullptr, false);
        if (fj.is_object()) {
          if (fj.contains("picks") && fj["picks"].is_array()) {
            for (const auto& x : fj["picks"]) {
              if (!x.is_string()) continue;
              std::string id = x.get<std::string>();
              RowPick p;
              if (id.starts_with("!")) p.negated = true, id.erase(0, 1);
              if (!row_group(id).empty()) p.row = std::move(id), v.filter.picks.push_back(std::move(p));
            }
          } else if (fj.contains("expr") && fj["expr"].is_string()) {
            v.filter.typed = fj["expr"].get<std::string>();
          }
          if (fj.contains("suits") && fj["suits"].is_array()) {
            for (const auto& x : fj["suits"])
              if (x.is_number_integer()) {
                const int m = x.get<int>();
                v.filter.suits.push_back(m >= 0 && m <= 15 ? uint8_t(m) : 0);
              }
            while (!v.filter.suits.empty() && v.filter.suits.back() == 0) v.filter.suits.pop_back();
          }
        }
      }
    }
  }
  return v;
}

bool is_deep_link(std::string_view text) {
  text = trim_sv(text);
  return text.size() >= 10 && lower_str(text.substr(0, 10)) == "isolver://";
}

std::optional<DeepLink> parse_deep_link(std::string_view url, Status* error) {
  auto fail = [&](Code c, std::string msg) -> std::optional<DeepLink> {
    if (error) *error = {c, std::move(msg), ""};
    return std::nullopt;
  };
  url = trim_sv(url);
  if (!is_deep_link(url)) return fail(Code::kInvalidArgument, "not an isolver:// link");
  const std::string_view rest = url.substr(10);
  const size_t qpos = rest.find('?');
  std::string host = lower_str(rest.substr(0, qpos));
  while (!host.empty() && host.back() == '/') host.pop_back();
  const std::string_view query = qpos == std::string_view::npos ? std::string_view{} : rest.substr(qpos + 1);

  std::vector<std::pair<std::string, std::string>> params;
  std::string_view rem = query;
  while (!rem.empty()) {
    const size_t amp = rem.find('&');
    const std::string_view item = rem.substr(0, amp);
    rem = amp == std::string_view::npos ? std::string_view{} : rem.substr(amp + 1);
    if (item.empty()) continue;
    const size_t eq = item.find('=');
    const std::string k = lower_str(item.substr(0, eq));
    const std::string v = eq == std::string_view::npos ? std::string() : pct_decode(item.substr(eq + 1));
    params.emplace_back(k, v);
  }
  auto param = [&](std::string_view k) -> std::optional<std::string> {
    for (const auto& [pk, pv] : params)
      if (pk == k) return pv;
    return std::nullopt;
  };

  if (host == "open") {
    DeepLink d;
    d.kind = DeepLink::Kind::kOpen;
    const auto sol = param("sol");
    if (!sol || sol->empty()) return fail(Code::kInvalidArgument, "isolver://open link is missing sol=");
    d.solution_id = *sol;
    if (const auto f = param("file")) d.file_hint = *f;
    if (const auto p = param("path"); p && !p->empty()) {
      if (!is_valid_path(*p)) return fail(Code::kInvalidArgument, "invalid canonical path in link: " + *p);
      d.path = *p;
    }
    if (const auto vs = param("v"); vs && !vs->empty()) d.view = decode_link_view(*vs);
    if (error) *error = {};
    return d;
  }
  if (host == "solve") {
    DeepLink d;
    d.kind = DeepLink::Kind::kSolve;
    const auto spec = param("spec");
    if (!spec || spec->empty()) return fail(Code::kInvalidArgument, "isolver://solve link is missing spec=");
    const auto decoded = base64url_decode(*spec);
    if (!decoded) return fail(Code::kInvalidArgument, "isolver://solve spec is not valid base64url");
    const json j = json::parse(*decoded, nullptr, false);
    if (!j.is_object()) return fail(Code::kInvalidArgument, "isolver://solve spec is not a JSON object");
    d.spot_json = j.dump();
    if (error) *error = {};
    return d;
  }
  return fail(Code::kInvalidArgument, "unknown isolver:// action: " + host);
}

std::string format_open_link(const std::string& solution_id, const std::string& file_hint, const std::string& path,
                             const std::optional<ViewState>& view) {
  if (solution_id.empty()) return {};
  std::string link = "isolver://open?sol=" + pct_encode(solution_id, false);
  if (!file_hint.empty()) link += "&file=" + pct_encode(file_hint, true);
  link += "&path=" + pct_encode(path.empty() ? "-" : path, true);
  if (view) link += "&v=" + pct_encode(encode_link_view(*view), false);
  return link;
}

std::string format_solve_link(const std::string& spot_json) {
  if (spot_json.empty()) return {};
  return "isolver://solve?spec=" + base64url_encode(spot_json);
}

// ---------------------------------------------------------------------------------------------------------
// DeepLinkRouter
// ---------------------------------------------------------------------------------------------------------

std::optional<fs::path> DeepLinkRouter::resolve_solution_file(const std::string& solution_id,
                                                              const std::string& file_hint,
                                                              bool allow_rescan) const {
  return resolve_with_params(solution_id, file_hint, model_.library_root(), store_, allow_rescan);
}

std::optional<fs::path> DeepLinkRouter::resolve_solution_file_off_thread(const std::string& solution_id,
                                                                         const std::string& file_hint,
                                                                         const fs::path& library_root,
                                                                         StoreRef store) {
  return resolve_with_params(solution_id, file_hint, library_root, store.get(), true);
}

RouteResult DeepLinkRouter::route_url(std::string_view url, bool allow_rescan) {
  RouteResult r;
  const auto link = parse_deep_link(url, &r.status);
  if (!link) return r;
  return route_link(*link, allow_rescan);
}

RouteResult DeepLinkRouter::route_link(const DeepLink& link, bool allow_rescan) {
  RouteResult r;
  if (link.kind == DeepLink::Kind::kSolve) {
    const gs::api::SpotCheck chk = gs::api::check_spot(link.spot_json);
    for (const auto& d : chk.diagnostics) {
      if (d.severity >= 2) {
        r.status = {Code::kInvalidArgument, "spot in link: " + d.message, d.pointer};
        return r;
      }
    }
    SpotDocument doc;
    doc.spot_json = link.spot_json;
    doc.name = "Linked Spot";
    r.workspace = model_.new_window(std::move(doc));
    r.opened_new_window = r.workspace != nullptr;
    if (!r.workspace) r.status = {Code::kInternal, "could not open linked spot", ""};
    return r;
  }

  // kOpen: 1. Already open in an existing window (matching SolutionID)?
  const std::string target = link.path.empty() ? "-" : link.path;
  for (Workspace* w : model_.windows()) {
    if (w->solution_id() == link.solution_id) {
      r.workspace = w;
      r.opened_new_window = false;
      r.resolved_file = w->browse_mode() ? w->solution_file() : fs::path();
      if (link.view) {
        ViewState v = *link.view;
        v.tab = Tab::kBrowser;
        w->browser().set_view(v);
        w->document().set_ui_state(target, v.encode());
      } else {
        w->set_tab(Tab::kBrowser);
        w->document().set_ui_state(target, w->browser().view().encode());
      }
      if (w->browser().source()) w->browser().go_to(target);
      return r;
    }
  }

  // 2. Resolve file by SolutionID (hint -> Store [-> rescan if allowed]).
  const auto file = resolve_solution_file(link.solution_id, link.file_hint, allow_rescan);
  if (!file) {
    if (!allow_rescan) {
      r.needs_rescan = true;
      return r;
    }
    r.status = {Code::kNotFound, "solution not found in library (" + link.solution_id + ")", link.solution_id};
    return r;
  }
  r.resolved_file = *file;
  const bool existed = model_.find(*file) != nullptr;
  r.workspace = model_.open_at(*file, target, link.view, &r.status);
  r.opened_new_window = r.workspace != nullptr && !existed;
  return r;
}

RouteResult DeepLinkRouter::route_favorite(const Favorite& fav, bool allow_rescan) {
  DeepLink d;
  d.kind = DeepLink::Kind::kOpen;
  d.solution_id = fav.solution_id;
  d.file_hint = fav.file;
  d.path = fav.path.empty() ? "-" : fav.path;
  if (!fav.view.empty()) d.view = decode_link_view(fav.view);
  return route_link(d, allow_rescan);
}

std::optional<fs::path> resolve_with_params(const std::string& solution_id, const std::string& file_hint,
                                            const fs::path& root, gs::api::Store* store, bool allow_rescan) {
  if (solution_id.empty()) return std::nullopt;

  // 1. Verify file hint (exact path, or relative to library root / Solutions folder).
  if (!file_hint.empty()) {
    const fs::path h(file_hint);
    std::vector<fs::path> candidates;
    if (h.is_absolute()) {
      candidates.push_back(h);
    } else {
      if (!root.empty()) {
        candidates.push_back(library_folder(root, LibraryFolder::kSolutions) / h);
        candidates.push_back(root / h);
      }
      candidates.push_back(h);
    }
    for (const auto& c : candidates)
      if (probe_matches_id(c, solution_id)) return c;
  }

  // 2. Query the Store index by SolutionID (D36).
  auto lookup_store = [&](gs::api::Store* st) -> std::optional<fs::path> {
    if (!st) return std::nullopt;
    if (auto p = first_existing_from_store_json(st->get_json(solution_id)))
      if (probe_matches_id(*p, solution_id)) return p;
    if (!allow_rescan) return std::nullopt;
    // The Library folder may have been moved since the last scan: rescan once and retry.
    st->rescan();
    if (auto p = first_existing_from_store_json(st->get_json(solution_id)))
      if (probe_matches_id(*p, solution_id)) return p;
    return std::nullopt;
  };
  if (store) {
    if (auto p = lookup_store(store)) return p;
  } else if (allow_rescan && !root.empty()) {
    // Fallback when no long-lived Store was attached: open the library's Store on demand.
    Status st;
    if (gs::api::Store* tmp = gs::api::store_open(root.string(), st)) {
      auto p = lookup_store(tmp);
      gs_api_store_release(tmp);
      if (p) return p;
    }
  }
  return std::nullopt;
}

}  // namespace gs::app
