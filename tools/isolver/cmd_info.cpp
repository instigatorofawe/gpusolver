// isolver info: a solution file's header (probe_solution: reads the JSON header only) and, with --open, the
// root of the loaded solution (solution_open: rebuilds the tree, checks the fingerprints, allocates the arena).
#include <cstdio>
#include <string>

#include "cli.hpp"
#include "gpusolver/api/engine.hpp"
#include "nlohmann/json.hpp"

namespace isolver {

namespace {

const char* const kHelp =
    "usage: isolver info FILE.isol [--json] [--open [--browse-only]]\n"
    "\n"
    "Shows a solution file's header: spot, engine settings, iterations, exploitability and EVs, and the memory\n"
    "opening it needs. Reads the header only, unless --open.\n"
    "\n"
    "Options:\n"
    "  --json        machine-readable report on stdout (the whole header, plus the probe results)\n"
    "  --open        also load the solution (as the GUI does: rebuilds and checks the tree, allocates the\n"
    "                arena) and show the root strategy and EVs\n"
    "  --browse-only with --open: open for browsing only (no regret region: less memory, never continued)\n"
    "  -h, --help    show this help\n"
    "\n"
    "Exit codes: 0 ok, 1 not a readable gs.sol/2 file (or --open failed), 2 usage error.\n";

using ojson = nlohmann::ordered_json;

struct SolRef {
  gs::api::Solution* p = nullptr;
  ~SolRef() {
    if (p) gs_api_solution_release(p);
  }
};

// The root node of the loaded solution: actor, actions with range frequencies, seat EVs.
ojson open_root(const std::string& file, bool browse_only) {
  gs::api::Status st;
  SolRef s;
  s.p = gs::api::solution_open(file, browse_only ? gs::api::kLoadBrowseOnly : gs::api::kLoadDefault, st);
  if (!s.p) throw Failure("open " + file + ": " + status_text(st));
  gs::api::NodeQuery q;
  q.path = "-";
  q.fields = gs::api::kStrategy | gs::api::kValues;
  q.with_line = false;
  const gs::api::NodeView v = s.p->node(q);
  if (!v.status.ok()) throw Failure("open " + file + ": root: " + status_text(v.status));
  ojson r;
  r["memory_bytes"] = s.p->memory_bytes();
  r["browse_only"] = browse_only;
  r["resumable"] = s.p->capabilities().resumable;
  r["iteration"] = v.iteration;
  const int actor = v.header.actor;
  r["actor"] = actor >= 0 && size_t(actor) < v.seats.size() ? v.seats[size_t(actor)].id : std::string();
  ojson acts = ojson::array();
  for (size_t i = 0; i < v.header.actions.size(); ++i)
    acts.push_back({{"token", v.header.actions[i].token},
                    {"label", v.header.actions[i].label},
                    {"frequency", i < v.action_freq.size() ? v.action_freq[i] : 0.0}});
  r["actions"] = acts;
  ojson seats = ojson::array();
  for (size_t i = 0; i < v.seats.size(); ++i) {
    ojson o = {{"id", v.seats[i].id}, {"role", v.seats[i].role}};
    if (i < v.seat_ev.size()) o["ev"] = v.seat_ev[i];
    seats.push_back(o);
  }
  r["seats"] = seats;
  return r;
}

std::string str(const ojson& j, const char* key) {
  const auto it = j.find(key);
  if (it == j.end()) return {};
  return it->is_string() ? it->get<std::string>() : it->dump();
}

}  // namespace

int cmd_info(int argc, char** argv, int first) {
  const Args a = parse_args("info", argc, argv, first, {{"json", false}, {"open", false}, {"browse-only", false}});
  if (a.help) {
    std::fputs(kHelp, stdout);
    return kExitOk;
  }
  if (a.positional.size() != 1) throw UsageError("info", "expected one solution file");
  const std::string file = a.positional[0];
  if (file == "-") throw UsageError("info", "a solution must be a file, not stdin");

  const gs::api::SolutionProbe pr = gs::api::probe_solution(file);
  if (!pr.status.ok()) throw Failure(file + ": " + status_text(pr.status));
  const ojson h = ojson::parse(pr.header_json, nullptr, false);
  if (h.is_discarded() || !h.is_object()) throw Failure(file + ": the header is not a JSON object");
  ojson root;
  if (a.flag("browse-only") && !a.flag("open")) throw UsageError("info", "--browse-only needs --open");
  if (a.flag("open")) root = open_root(file, a.flag("browse-only"));

  if (a.flag("json")) {
    ojson r;
    r["file"] = file;
    r["open_bytes"] = pr.open_bytes;
    r["fits_ram"] = pr.fits_ram;
    r["browse_bytes"] = pr.browse_bytes;
    r["browse_fits_ram"] = pr.browse_fits_ram;
    r["resumable"] = pr.resumable;
    if (h.contains("abstraction")) r["abstraction_available"] = pr.abstraction_available;
    r["header"] = h;
    if (!root.is_null()) r["root"] = root;
    std::printf("%s\n", r.dump(2).c_str());
    return kExitOk;
  }

  const ojson empty = ojson::object();
  const ojson& prov = h.contains("provenance") && h["provenance"].is_object() ? h["provenance"] : empty;
  const ojson& spot = h.contains("spot") && h["spot"].is_object() ? h["spot"] : empty;
  std::printf("%s: %s, save mode %s\n", file.c_str(), str(h, "schema").c_str(), str(h, "save_mode").c_str());
  std::printf("  solution id   %s\n", str(h, "solution_id").c_str());
  if (h.contains("spot_key")) std::printf("  spot key      %s\n", str(h, "spot_key").c_str());
  // MC6: nlhe_mccfr / pushfold_exact solutions; MC10: blueprints (with an abstracted postflop)
  const bool blueprint = str(h, "game") == "nlhe_blueprint";
  const bool preflop = str(h, "game") == "nlhe_preflop" || blueprint;
  if (preflop) {
    std::string seats;
    if (spot.contains("seats") && spot["seats"].is_array())
      for (const ojson& pl : spot["seats"])
        if (pl.is_object()) seats += (seats.empty() ? "" : ", ") + str(pl, "id") + " stack " + str(pl, "stack");
    std::printf("  spot          preflop, %s seats; %s\n", str(h, "seats").c_str(), seats.c_str());
    if (blueprint && h.contains("abstraction") && h["abstraction"].is_object()) {
      const ojson& ab = h["abstraction"];
      std::string b;
      if (h.contains("layout") && h["layout"].contains("buckets"))
        b = str(h["layout"]["buckets"], "flop") + " / " + str(h["layout"]["buckets"], "turn") + " / " +
            str(h["layout"]["buckets"], "river");
      std::printf("  postflop      abstracted, buckets %s, abstraction %s%s\n", b.c_str(), str(ab, "fingerprint").c_str(),
                  pr.abstraction_available ? "" : " (file not found: preflop only)");
    }
  } else if (spot.contains("start") && spot["start"].is_object()) {
    const ojson& s = spot["start"];
    std::printf("  spot          %s %s, pot %s", str(s, "street").c_str(), str(s, "board").c_str(),
                str(s, "pot").c_str());
    if (spot.contains("seats") && spot["seats"].is_array()) {
      // gs.spot/2 seats in postflop action order: heads-up the first is OOP, the second IP.
      static const char* const kRoles[] = {"OOP", "IP"};
      std::string seats;
      size_t i = 0;
      for (const ojson& pl : spot["seats"]) {
        if (!pl.is_object()) continue;
        seats += (seats.empty() ? "" : ", ") + str(pl, "id");
        if (spot["seats"].size() == 2 && i < 2) seats += std::string(" (") + kRoles[i] + ")";
        seats += " stack " + str(pl, "stack");
        ++i;
      }
      std::printf("; %s", seats.c_str());
    }
    std::printf("\n");
  }
  if (preflop) {
    std::printf("  engine        %s %s, %s, terminal model %s, showdown %s, options %s\n", str(prov, "engine").c_str(),
                str(prov, "engine_version").c_str(),
                prov.contains("sampler") ? (str(prov, "sampler") + " " + str(prov, "mode")).c_str() : "full width",
                str(prov, "terminal_model").c_str(), str(prov, "showdown").c_str(), str(prov, "options").c_str());
  } else
  std::printf("  engine        %s %s, backend %s, options %s\n", str(prov, "engine").c_str(),
              str(prov, "version").c_str(), str(prov, "backend").c_str(), str(prov, "options").c_str());
  const double wall = prov.contains("wall_s") && prov["wall_s"].is_number() ? prov["wall_s"].get<double>() : 0.0;
  std::printf("  solve         %s iterations, %.2f s, created %s on %s\n", str(prov, "iterations").c_str(), wall,
              str(prov, "created").c_str(), str(prov, "machine").c_str());
  if (prov.contains("metrics") && prov["metrics"].is_object()) {
    const ojson& m = prov["metrics"];
    auto num = [&](const char* k) { return m.contains(k) && m[k].is_number() ? m[k].get<double>() : 0.0; };
    if (m.contains("exploitability_pct"))
      std::printf("  exploitable   %.4f%% pot (%.4f chips)\n", num("exploitability_pct"), num("exploitability_chips"));
    if (preflop) {
      for (const char* k : {"nashconv_mbb", "avg_pos_regret_mbb"})
        if (m.contains(k)) std::printf("  %-13s %.6g mbb/hand\n", k, num(k));
      // Sampled engines record the standard errors (provenance.ev_estimate); exact EVs have none.
      const ojson* est =
          prov.contains("ev_estimate") && prov["ev_estimate"].is_object() ? &prov["ev_estimate"] : nullptr;
      const ojson* se =
          est && est->contains("se_mbb") && (*est)["se_mbb"].is_array() ? &(*est)["se_mbb"] : nullptr;
      std::string evs;
      for (int i = 0; i < 10; ++i) {
        const std::string k = "ev_seat" + std::to_string(i);
        if (!m.contains(k)) break;
        char buf[64];
        if (se && size_t(i) < se->size() && (*se)[size_t(i)].is_number())
          std::snprintf(buf, sizeof buf, "%s%.1f ± %.1f", evs.empty() ? "" : ", ", num(k.c_str()),
                        (*se)[size_t(i)].get<double>());
        else
          std::snprintf(buf, sizeof buf, "%s%.3f", evs.empty() ? "" : ", ", num(k.c_str()));
        evs += buf;
      }
      if (!evs.empty()) {
        if (se)
          std::printf(
              "  EV            %s mbb/hand (seat order; sampled over %s deals, ± one standard error)\n",
              evs.c_str(), str(*est, "deals").c_str());
        else
          std::printf("  EV            %s mbb/hand (seat order)\n", evs.c_str());
      }
    } else if (m.contains("ev_seat0"))
      std::printf("  EV            OOP %.4f, IP %.4f chips (MES %.4f / %.4f)\n", num("ev_seat0"), num("ev_seat1"),
                  num("mes_seat0"), num("mes_seat1"));
  }
  if (h.contains("tree") && h["tree"].is_object())
    std::printf("  tree          %s nodes, %s\n", str(h["tree"], "nodes").c_str(), str(h["tree"], "fingerprint").c_str());
  if (preflop && h.contains("layout") && h["layout"].is_object())
    std::printf("  layout        %s hand classes, quantization %s\n", str(h["layout"], "classes").c_str(),
                str(h["layout"], "quant").c_str());
  else if (h.contains("layout") && h["layout"].is_object())
    std::printf("  layout        isomorphism %s, quantization %s\n", str(h["layout"], "isomorphism").c_str(),
                str(h["layout"], "quant").c_str());
  std::printf("  open needs    %s (%s)\n", fmt_bytes(pr.open_bytes).c_str(),
              pr.fits_ram ? "fits in memory" : "does NOT fit in memory");
  std::printf("  browse needs  %s (%s)%s\n", fmt_bytes(pr.browse_bytes).c_str(),
              pr.browse_fits_ram ? "fits in memory" : "does NOT fit in memory",
              pr.resumable ? "; a Full save: isolver solve --continue resumes it" : "");
  if (!root.is_null()) {
    std::printf("  root          %s to act:", root["actor"].get<std::string>().c_str());
    for (const ojson& act : root["actions"])
      std::printf("  %s %.1f%%", act["label"].get<std::string>().c_str(), 100.0 * act["frequency"].get<double>());
    std::printf("\n");
    std::string evs;
    for (const ojson& s : root["seats"])
      if (s.contains("ev")) {
        char buf[96];
        std::snprintf(buf, sizeof buf, "%s%s %.4f", evs.empty() ? "" : ", ", s["id"].get<std::string>().c_str(),
                      s["ev"].get<double>());
        evs += buf;
      }
    if (!evs.empty()) std::printf("  root EV       %s chips\n", evs.c_str());
  }
  return kExitOk;
}

}  // namespace isolver
