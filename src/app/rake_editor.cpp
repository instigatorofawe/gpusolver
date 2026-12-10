#include "app/rake_editor.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>

namespace gs::app {

namespace {

std::string trim(std::string s) {
  while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back()))) s.pop_back();
  size_t i = 0;
  while (i < s.size() && std::isspace(static_cast<unsigned char>(s[i]))) ++i;
  return s.substr(i);
}

std::string lower(std::string s) {
  for (char& c : s) c = char(std::tolower(static_cast<unsigned char>(c)));
  return s;
}

// A number as typed: "5", "4.5", "0.6 bb", "5%" (the unit is optional). nullopt when it is not one.
std::optional<double> parse_number(const std::string& text, const char* unit) {
  std::string t = lower(trim(text));
  const std::string u = unit;
  if (!u.empty() && t.size() >= u.size() && t.compare(t.size() - u.size(), u.size(), u) == 0)
    t = trim(t.substr(0, t.size() - u.size()));
  if (t.empty()) return std::nullopt;
  char* end = nullptr;
  const double v = std::strtod(t.c_str(), &end);
  if (end != t.c_str() + t.size() || !std::isfinite(v)) return std::nullopt;
  return v;
}

std::optional<int> parse_players(const std::string& text) {
  const std::optional<double> v = parse_number(text, "");
  if (!v || *v != std::floor(*v)) return std::nullopt;
  return int(*v);
}

std::string num(double v) {
  char buf[64];
  std::snprintf(buf, sizeof buf, "%.4f", v);
  std::string s = buf;
  while (!s.empty() && s.back() == '0') s.pop_back();
  if (!s.empty() && s.back() == '.') s.pop_back();
  return s == "-0" ? "0" : s;
}

std::string quoted(const std::string& s) { return "“" + s + "”"; }

}  // namespace

RakeEditorModel::RakeEditorModel(RakeLibrary& library) : lib_(library) { refresh_entries(); }

void RakeEditorModel::open(const RakeStructure& start, Purpose purpose) {
  purpose_ = purpose;
  open_ = true;
  refresh_entries();
  RakeStructure s = start;
  // A rake the library has: the entry's name (the document keeps only the rake).
  if (s.name.empty())
    if (const RakeStructure* m = lib_.match(s)) s.name = m->name;
  load(s);
}

void RakeEditorModel::refresh_entries() { entries_ = lib_.all(); }

void RakeEditorModel::library_changed() {
  refresh_entries();
  touch();
}

void RakeEditorModel::select(int index) {
  if (index < 0 || index >= int(entries_.size())) return;
  load(entries_[size_t(index)]);
}

void RakeEditorModel::load(const RakeStructure& s) {
  fields_[kName] = s.name;
  fields_[kPct] = num(s.pct);
  fields_[kCap] = s.cap_bb ? num(*s.cap_bb) : std::string();
  no_flop_no_drop_ = s.no_flop_no_drop;
  by_saw_flop_ = s.by == RakeTierBasis::kSawFlop;
  tiers_.clear();
  for (const RakeTierRow& t : s.tiers) tiers_.push_back({std::to_string(t.players_gte), num(t.cap_bb), {}});
  touch();
}

const std::string& RakeEditorModel::text(int field) const {
  static const std::string kNone;
  return field >= 0 && field < kFieldCount ? fields_[field] : kNone;
}

std::string RakeEditorModel::field_message(int field) const {
  switch (field) {
    case kPct: {
      const std::optional<double> v = parse_number(fields_[kPct], "%");
      if (!v) return "a percentage, e.g. 5";
      if (*v < 0 || *v > 100) return "from 0 to 100%";
      return {};
    }
    case kCap: {
      if (trim(fields_[kCap]).empty()) return {};
      const std::optional<double> v = parse_number(fields_[kCap], "bb");
      if (!v) return "big blinds, e.g. 4 (empty: no cap)";
      if (*v < 0) return "0 bb or more (empty: no cap)";
      return {};
    }
    default:
      return {};
  }
}

std::string RakeEditorModel::message(int field) const { return field_message(field); }

void RakeEditorModel::set_text(int field, const std::string& text) {
  if (field < 0 || field >= kFieldCount || fields_[field] == text) return;
  fields_[field] = text;
  touch();
}

void RakeEditorModel::set_no_flop_no_drop(bool on) {
  if (no_flop_no_drop_ == on) return;
  no_flop_no_drop_ = on;
  touch();
}

void RakeEditorModel::set_tier_by(int by) {
  if (by_saw_flop_ == (by == 1)) return;
  by_saw_flop_ = by == 1;
  touch();
}

bool RakeEditorModel::add_tier() {
  if (int(tiers_.size()) >= kMaxRakeTierRows) return false;
  int players = kMinRakeTierPlayers + 1;  // below 3 the cap is the heads-up cap: the first tier usually starts at 3
  std::string cap = fields_[kCap];
  if (!tiers_.empty()) {
    const std::optional<int> p = parse_players(tiers_.back().players);
    players = std::min(kMaxRakeTierPlayers, p ? *p + 1 : kMaxRakeTierPlayers);
    cap = tiers_.back().cap;
  }
  if (trim(cap).empty()) cap = "0";
  tiers_.push_back({std::to_string(players), cap, {}});
  touch();
  return true;
}

void RakeEditorModel::remove_tier(int row) {
  if (row < 0 || row >= int(tiers_.size())) return;
  tiers_.erase(tiers_.begin() + row);
  touch();
}

void RakeEditorModel::set_tier_players(int row, const std::string& text) {
  if (row < 0 || row >= int(tiers_.size()) || tiers_[size_t(row)].players == text) return;
  tiers_[size_t(row)].players = text;
  touch();
}

void RakeEditorModel::set_tier_cap(int row, const std::string& text) {
  if (row < 0 || row >= int(tiers_.size()) || tiers_[size_t(row)].cap == text) return;
  tiers_[size_t(row)].cap = text;
  touch();
}

void RakeEditorModel::touch() {
  // Row messages: each row on its own, then the order against the row above.
  int prev = 0;
  for (size_t i = 0; i < tiers_.size(); ++i) {
    TierRow& r = tiers_[i];
    r.message.clear();
    const std::optional<int> p = parse_players(r.players);
    const std::optional<double> c = parse_number(r.cap, "bb");
    if (!p || *p < kMinRakeTierPlayers || *p > kMaxRakeTierPlayers)
      r.message = "players from " + std::to_string(kMinRakeTierPlayers) + " to " + std::to_string(kMaxRakeTierPlayers);
    else if (*p <= prev)
      r.message = "more players than the row above (" + std::to_string(prev) + ")";
    else if (!c || *c < 0)
      r.message = "a cap in big blinds, 0 or more";
    if (p) prev = std::max(prev, *p);
  }
  selected_ = -1;
  if (const std::optional<RakeStructure> d = draft())
    for (size_t i = 0; i < entries_.size(); ++i)
      if (lower(trim(entries_[i].name)) == lower(trim(d->name)) && same_rake(entries_[i], *d)) {
        selected_ = int(i);
        break;
      }
  ++revision_;
}

std::string RakeEditorModel::error() const {
  for (int f : {kPct, kCap})
    if (std::string m = field_message(f); !m.empty()) return (f == kPct ? "Rake: " : "Cap: ") + m;
  for (size_t i = 0; i < tiers_.size(); ++i)
    if (!tiers_[i].message.empty()) return "Tier " + std::to_string(i + 1) + ": " + tiers_[i].message;
  return {};
}

std::optional<RakeStructure> RakeEditorModel::draft() const {
  if (!error().empty()) return std::nullopt;
  RakeStructure s;
  s.name = trim(fields_[kName]);
  s.pct = *parse_number(fields_[kPct], "%");
  if (!trim(fields_[kCap]).empty()) s.cap_bb = *parse_number(fields_[kCap], "bb");
  s.no_flop_no_drop = no_flop_no_drop_;
  s.by = by_saw_flop_ ? RakeTierBasis::kSawFlop : RakeTierBasis::kDealt;
  for (const TierRow& r : tiers_) s.tiers.push_back({*parse_players(r.players), *parse_number(r.cap, "bb")});
  if (!validate_rake(s).empty()) return std::nullopt;
  return s;
}

std::string RakeEditorModel::summary() const {
  if (const std::optional<RakeStructure> d = draft()) return rake_summary(*d);
  const std::string e = error();
  return e.empty() ? std::string("-") : e;
}

bool RakeEditorModel::can_save() const {
  const std::optional<RakeStructure> d = draft();
  if (!d || d->name.empty()) return false;
  const RakeStructure* f = lib_.find(d->name);
  return !(f && f->builtin);
}

std::string RakeEditorModel::save_note() const {
  const std::optional<RakeStructure> d = draft();
  if (!d) return error();
  if (d->name.empty()) return "Name the structure to save it in the library";
  const RakeStructure* f = lib_.find(d->name);
  if (f && f->builtin) return quoted(f->name) + " is built in: save under another name";
  if (f && same_rake(*f, *d)) return quoted(f->name) + " is in the library";
  // An unreadable library file is moved aside by the save, never written over: say so before the click.
  const std::string aside = lib_.unreadable() ? " (the unreadable " + lib_.file().filename().string() +
                                                    " is kept as " + lib_.backup_path().filename().string() + ")"
                                              : std::string();
  if (f) return "Save replaces " + quoted(f->name) + aside;
  return "Save adds " + quoted(d->name) + " to the library" + aside;
}

bool RakeEditorModel::save(std::string* error, std::string* note) {
  const std::optional<RakeStructure> d = draft();
  if (!d) {
    if (error) *error = this->error();
    return false;
  }
  if (std::string why = lib_.put(*d); !why.empty()) {
    if (error) *error = why;
    return false;
  }
  refresh_entries();
  touch();
  return lib_.save(error, note);
}

bool RakeEditorModel::can_delete() const {
  return selected_ >= 0 && selected_ < int(entries_.size()) && !entries_[size_t(selected_)].builtin;
}

bool RakeEditorModel::remove_selected(std::string* error, std::string* note) {
  if (!can_delete()) {
    if (error) *error = "only your own structures can be deleted";
    return false;
  }
  const std::string name = entries_[size_t(selected_)].name;
  lib_.remove(name);
  refresh_entries();
  touch();
  return lib_.save(error, note);
}

}  // namespace gs::app
