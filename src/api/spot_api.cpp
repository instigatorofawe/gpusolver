// gs::api facade slice of E4 (poker.hpp): size expressions, check_spot and PioSOLVER configuration text, over
// src/spot. engines() and estimate() are in registry.cpp.
#include <new>

#include "gpusolver/api/poker.hpp"
#include "spot/spot.hpp"
#include "spot/spot_key.hpp"

namespace gs::api {

SizeParse parse_sizes(const std::string& text, bool for_raise, bool pio_syntax) noexcept {
  SizeParse r;
  try {
    const spot::SizeList l = spot::parse_size_list(text, for_raise, pio_syntax);
    if (!l.ok()) {
      r.status = {Code::kParseError, l.error, ""};
      r.error_pos = l.error_pos;
      return r;
    }
    r.normalized = spot::engine_text(l.items);
  } catch (const std::bad_alloc&) {
    r.status = {Code::kOutOfMemory, "out of memory", ""};
  } catch (...) {
    r.status = {Code::kInternal, "parse_sizes failed", ""};
  }
  return r;
}

SpotCheck check_spot(const std::string& spot_json) noexcept {
  SpotCheck c;
  try {
    spot::CheckResult r = spot::check(spot_json);
    // MC6: a preflop-rooted spot is checked, normalized and keyed for the MCCFR engines (nlhe_mccfr,
    // pushfold_exact) instead of being refused for the heads-up engine (spot.hpp check_preflop).
    if (r.preflop_rooted) r = spot::check_preflop(spot_json);
    // MC14: a postflop-rooted spot of three seats is nlhe_mccfr's (abstracted three-way postflop).
    else if (r.multiway && !r.legacy) r = spot::check_multiway(spot_json);
    if (const Diagnostic* e = r.first_error())
      c.status = {r.legacy ? Code::kFormat : Code::kInvalidArgument, e->message, e->pointer};
    c.diagnostics = std::move(r.diagnostics);
    c.normalized_json = std::move(r.normalized_json);
    c.spot_key = std::move(r.spot_key);
  } catch (const std::bad_alloc&) {
    c.status = {Code::kOutOfMemory, "out of memory", ""};
  } catch (const std::exception& e) {
    c.status = {Code::kInternal, std::string("check_spot failed: ") + e.what(), ""};
  } catch (...) {
    c.status = {Code::kInternal, "check_spot failed", ""};
  }
  return c;
}

PioConfigText export_pio_config(const std::string& spot_json) noexcept {
  PioConfigText t;
  try {
    spot::PioExport e = spot::export_pio_config(spot_json);
    t.status = std::move(e.status);
    t.text = std::move(e.text);
    t.diagnostics = std::move(e.diagnostics);
  } catch (const std::bad_alloc&) {
    t.status = {Code::kOutOfMemory, "out of memory", ""};
  } catch (const std::exception& e) {
    t.status = {Code::kInternal, std::string("export_pio_config failed: ") + e.what(), ""};
  } catch (...) {
    t.status = {Code::kInternal, "export_pio_config failed", ""};
  }
  return t;
}

PioConfigImport import_pio_config(const std::string& text, const std::string& base_spot_json,
                                  bool tree_only) noexcept {
  PioConfigImport t;
  try {
    spot::PioImport i = spot::import_pio_config(text, base_spot_json, tree_only);
    t.status = std::move(i.status);
    t.spot_json = std::move(i.spot_json);
    t.diagnostics = std::move(i.diagnostics);
  } catch (const std::bad_alloc&) {
    t.status = {Code::kOutOfMemory, "out of memory", ""};
  } catch (const std::exception& e) {
    t.status = {Code::kInternal, std::string("import_pio_config failed: ") + e.what(), ""};
  } catch (...) {
    t.status = {Code::kInternal, "import_pio_config failed", ""};
  }
  return t;
}

std::string spot_family_key(const std::string& spot_json, Status& out) noexcept {
  out = {};
  try {
    return spot::spot_family_key(spot_json, out);
  } catch (const std::bad_alloc&) {
    out = {Code::kOutOfMemory, "out of memory", ""};
  } catch (const std::exception& e) {
    out = {Code::kInternal, std::string("spot_family_key failed: ") + e.what(), ""};
  } catch (...) {
    out = {Code::kInternal, "spot_family_key failed", ""};
  }
  return {};
}

}  // namespace gs::api
