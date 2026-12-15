// TR2: board-free flop-set family keys (spot_family_key), Store::families_json, family_key search/filter,
// and indexing preflop (pushfold_exact / nlhe_preflop) .isol files alongside postflop solutions.
#include <chrono>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <string>
#include <thread>

#include "../test_framework.hpp"
#include "gpusolver/api/engine.hpp"
#include "gpusolver/api/poker.hpp"
#include "gsol/json.hpp"
#include "store/search.hpp"

using namespace gs;
namespace fs = std::filesystem;
namespace sj = gs::solfile::json;

#ifdef _WIN32
#include <process.h>
#else
#include <unistd.h>
#endif

namespace {

std::string unique_suffix() {
#ifdef _WIN32
  const long long pid = static_cast<long long>(_getpid());
#else
  const long long pid = static_cast<long long>(getpid());
#endif
  const auto ts = std::chrono::steady_clock::now().time_since_epoch().count();
  return "_" + std::to_string(pid) + "_" + std::to_string(ts);
}

template <class T, void (*Release)(T*)>
struct Ref {
  T* p = nullptr;
  explicit Ref(T* x = nullptr) : p(x) {}
  Ref(const Ref&) = delete;
  Ref& operator=(const Ref&) = delete;
  ~Ref() {
    if (p) Release(p);
  }
  T* operator->() const { return p; }
  explicit operator bool() const { return p != nullptr; }
};
using StoreRef = Ref<api::Store, gs_api_store_release>;
using JobRef = Ref<api::Job, gs_api_job_release>;

std::string make_hu_flop_spot(const std::string& board, int pot = 100, int stack = 200,
                              const std::string& bb_range = "AA,KK,QQ,JJ,TT,99,AQs,KQs",
                              const std::string& btn_range = "AA,KK,QQ,JJ,AKs,AQs,AJs",
                              const std::string& flop_bet = "50") {
  return R"({"schema":"gs.spot/2","game":{"variant":"nlhe","bb":2,"chip_unit":1},)"
         R"("start":{"street":"flop","board":")" +
         board + R"(","pot":)" + std::to_string(pot) +
         R"(},"seats":[{"id":"BB","stack":)" + std::to_string(stack) + R"(,"range":")" + bb_range +
         R"("},{"id":"BTN","stack":)" + std::to_string(stack) + R"(,"range":")" + btn_range +
         R"("}],"tree":{"kind":"sizes","syntax":"pio","sizes":{)"
         R"("flop":[{"seat":"BB","bet":")" +
         flop_bet + R"(","raise":""},{"seat":"BTN","bet":")" + flop_bet +
         R"(","raise":""}],)"
         R"("turn":[{"seat":"BB","bet":"50","raise":""},{"seat":"BTN","bet":"50","raise":""}],)"
         R"("river":[{"seat":"BB","bet":"50","raise":""},{"seat":"BTN","bet":"50","raise":""}]}}})";
}

const char* kHuPushfold10bb =
    R"({"schema":"gs.spot/2","game":{"variant":"nlhe","chip_unit":1,"bb":100,"sb":50,"ante":{"mode":"none"}},)"
    R"("seats":[{"id":"BB","stack":1000},{"id":"SB","stack":1000}],"start":{"street":"preflop"},)"
    R"("tree":{"kind":"rules","max_postflop_players":2,"open_limps":false,"preflop":[{"allow":["fold","allin"]}]}})";

bool is_valid_family_key(const std::string& k) {
  if (k.size() != 35 || k.compare(0, 3, "3f:") != 0) return false;
  for (size_t i = 3; i < k.size(); ++i) {
    const char c = k[i];
    if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) return false;
  }
  return true;
}

std::string solve_and_save(const std::string& engine, const std::string& spot, const std::string& engine_json,
                           const std::string& file, api::SaveMode mode, uint32_t iterations) {
  api::Status st;
  JobRef j(api::job_create(engine, st));
  CHECK(st.ok() && bool(j));
  if (!j) return {};
  api::EngineOptions o;
  o.engine_id = engine;
  o.threads = 2;
  o.engine_json = engine_json;
  CHECK(j->build(spot, o).ok());
  api::Progress p;
  for (int i = 0; i < 20000; ++i) {
    p = j->progress(0);
    if (p.state == api::JobState::kReady || p.state == api::JobState::kFailed) break;
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  CHECK(p.state == api::JobState::kReady);
  if (p.state != api::JobState::kReady) return {};
  api::Targets t;
  t.target_metric = 0;
  t.max_iterations = iterations;
  CHECK(j->go(t).ok());
  for (int i = 0; i < 60000; ++i) {
    p = j->progress(0);
    if (p.state == api::JobState::kFinished || p.state == api::JobState::kFailed) break;
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  CHECK(p.state == api::JobState::kFinished);
  if (p.state != api::JobState::kFinished) return {};
  const api::SaveResult r = j->save(file, mode);
  CHECK(r.status.ok());
  return r.solution_id;
}

}  // namespace

TEST(api_tr2_family_key_invariance) {
  const std::string flop_a = make_hu_flop_spot("QsJh2h");
  const std::string flop_b = make_hu_flop_spot("AsKd7c");

  api::Status st_a, st_b;
  const std::string fk_a = api::spot_family_key(flop_a, st_a);
  const std::string fk_b = api::spot_family_key(flop_b, st_b);
  CHECK(st_a.ok() && st_b.ok());
  CHECK(is_valid_family_key(fk_a));
  CHECK(fk_a == fk_b);

  // Their board-dependent spot_keys differ, while family_key is identical (even though Qs/As block combos).
  const api::SpotCheck chk_a = api::check_spot(flop_a);
  const api::SpotCheck chk_b = api::check_spot(flop_b);
  CHECK(chk_a.status.ok() && chk_b.status.ok());
  CHECK(chk_a.spot_key != chk_b.spot_key);

  // Unwrapping a gs.spotdoc/2 envelope yields the identical family key.
  const std::string spotdoc = R"({"schema":"gs.spotdoc/2","spot":)" + flop_a + "}";
  api::Status st_doc;
  const std::string fk_doc = api::spot_family_key(spotdoc, st_doc);
  CHECK(st_doc.ok() && fk_doc == fk_a);

  // Suit-renamed range variant across different flops (h->d, d->c, s->h, c->s) produces the identical family key.
  const std::string suited_a = make_hu_flop_spot("QsJh2h", 100, 200, "AA,AhKh,QdJd", "KK,AsKs");
  const std::string suited_b = make_hu_flop_spot("AsKd7c", 100, 200, "AA,AdKd,QcJc", "KK,AhKh");
  api::Status st_sa, st_sb;
  const std::string fk_sa = api::spot_family_key(suited_a, st_sa);
  const std::string fk_sb = api::spot_family_key(suited_b, st_sb);
  CHECK(st_sa.ok() && st_sb.ok());
  CHECK(is_valid_family_key(fk_sa));
  CHECK(fk_sa == fk_sb);

  // Changing pot, stack, range, or tree produces a different family key.
  api::Status st_pot, st_stack, st_range, st_tree;
  const std::string fk_pot = api::spot_family_key(make_hu_flop_spot("QsJh2h", 120, 200), st_pot);
  const std::string fk_stack = api::spot_family_key(make_hu_flop_spot("QsJh2h", 100, 250), st_stack);
  const std::string fk_range =
      api::spot_family_key(make_hu_flop_spot("QsJh2h", 100, 200, "AA,KK,QQ,JJ,TT,99,88,AQs,KQs"), st_range);
  const std::string fk_tree =
      api::spot_family_key(make_hu_flop_spot("QsJh2h", 100, 200, "AA,KK,QQ,JJ,TT,99,AQs,KQs",
                                             "AA,KK,QQ,JJ,AKs,AQs,AJs", "75"),
                           st_tree);
  CHECK(st_pot.ok() && st_stack.ok() && st_range.ok() && st_tree.ok());
  CHECK(fk_pot != fk_a);
  CHECK(fk_stack != fk_a);
  CHECK(fk_range != fk_a);
  CHECK(fk_tree != fk_a);

  // Invalid spot JSON fails cleanly.
  api::Status st_bad;
  const std::string fk_bad = api::spot_family_key("{ not json", st_bad);
  CHECK(!st_bad.ok() && fk_bad.empty());
}

TEST(api_tr2_store_families_and_preflop_index) {
  const fs::path root = fs::temp_directory_path() / ("gpusolver_tr2_store" + unique_suffix());
  fs::remove_all(root);
  fs::create_directories(root / "Solutions");

  const std::string flop_a = make_hu_flop_spot("QsJh2h");  // two-tone unpaired -> S_4 orbit weight 12
  const std::string flop_b = make_hu_flop_spot("AsKd7c");  // rainbow unpaired  -> S_4 orbit weight 24
  api::Status fk_st;
  const std::string expected_fk = api::spot_family_key(flop_a, fk_st);
  CHECK(fk_st.ok() && is_valid_family_key(expected_fk));

  const std::string file_a = (root / "Solutions" / "flop_qjh2h.isol").string();
  const std::string file_b = (root / "Solutions" / "flop_askd7c.isol").string();
  const std::string file_pf = (root / "Solutions" / "hu_10bb_pushfold.isol").string();

  const std::string id_a = solve_and_save("hu_postflop", flop_a, R"({"backend":"cpu"})", file_a,
                                          api::SaveMode::kStandard, 2);
  const std::string id_b = solve_and_save("hu_postflop", flop_b, R"({"backend":"cpu"})", file_b,
                                          api::SaveMode::kStandard, 2);

  const fs::path tables = fs::path(GPUSOLVER_SOURCE_DIR) / "tests" / "data" / "equity";
  const std::string pf_opts = R"({"tables_dir":")" + tables.generic_string() + R"("})";
  const std::string id_pf = solve_and_save("pushfold_exact", kHuPushfold10bb, pf_opts, file_pf,
                                           api::SaveMode::kPreflopOnly, 20);
  CHECK(!id_a.empty() && !id_b.empty() && !id_pf.empty());

  api::Status st;
  {
    StoreRef s(api::store_open(root.string(), st));
    CHECK(st.ok() && bool(s));
    if (!s) {
      fs::remove_all(root);
      return;
    }

    const api::StoreScan sc = s->scan("");
    CHECK(sc.status.ok());
    CHECK_EQ(sc.added, 3);
    CHECK_EQ(sc.failed, 0);
    CHECK(sc.issues.empty());

    // Unfiltered list_json returns all 3 solutions (2 HU flops + 1 preflop pushfold_exact), all with family_key.
    const sj::Value all = sj::parse(s->list_json(R"({"schema":"gs.store.query/1"})"));
    CHECK(all["status"]["code"].as_string() == "ok");
    CHECK_EQ(all["total"].as_int(), 3);
    bool saw_pf = false;
    for (const sj::Value& rec : all["records"].as_array()) {
      CHECK(rec.find("family_key") != nullptr);
      if (rec["solution_id"].as_string() == id_pf) {
        saw_pf = true;
        CHECK(rec["street"].as_string() == "preflop");
        CHECK(rec["engine"].as_string() == "pushfold_exact");
        CHECK(rec["board"].as_string().empty());
      } else {
        CHECK(rec["family_key"].as_string() == expected_fk);
      }
    }
    CHECK(saw_pf);

    // get_json also emits family_key.
    const sj::Value ga = sj::parse(s->get_json(id_a));
    CHECK(ga["status"]["code"].as_string() == "ok");
    CHECK(ga["records"].as_array().at(0)["family_key"].as_string() == expected_fk);

    // Structured family_key filter returns ONLY the 2 flop solutions.
    const sj::Value by_fk =
        sj::parse(s->list_json(R"({"schema":"gs.store.query/1","family_key":)" + sj::quote(expected_fk) + "}"));
    CHECK(by_fk["status"]["code"].as_string() == "ok");
    CHECK_EQ(by_fk["total"].as_int(), 2);
    for (const sj::Value& rec : by_fk["records"].as_array()) {
      const std::string sid = rec["solution_id"].as_string();
      CHECK(sid == id_a || sid == id_b);
    }

    // Text search family:<prefix> filter also returns ONLY those 2 flop solutions.
    const std::string prefix = expected_fk.substr(0, 12);
    const sj::Value by_tok =
        sj::parse(s->list_json(R"({"schema":"gs.store.query/1","text":)" + sj::quote("family:" + prefix) + "}"));
    CHECK(by_tok["status"]["code"].as_string() == "ok");
    CHECK_EQ(by_tok["total"].as_int(), 2);

    // Regression (LOW #15): mode:preflop_only search token matches the preflop_only saved solution.
    const sj::Value by_mode_pf =
        sj::parse(s->list_json(R"({"schema":"gs.store.query/1","text":"mode:preflop_only"})"));
    CHECK(by_mode_pf["status"]["code"].as_string() == "ok");
    CHECK_EQ(by_mode_pf["total"].as_int(), 1);
    if (by_mode_pf["records"].as_array().size() == 1) {
      CHECK(by_mode_pf["records"].as_array()[0]["solution_id"].as_string() == id_pf);
      CHECK(by_mode_pf["records"].as_array()[0]["save_mode"].as_string() == "preflop_only");
    }

    // Regression (LOW #15): explicit "family_key": "" filters for empty family_key (not unfiltered).
    const sj::Value by_empty_fk =
        sj::parse(s->list_json(R"({"schema":"gs.store.query/1","family_key":""})"));
    CHECK(by_empty_fk["status"]["code"].as_string() == "ok");
    CHECK_EQ(by_empty_fk["total"].as_int(), 0);

    // families_json() groups the 2 flops under 1 family (and excludes the preflop solution).
    const sj::Value fam_doc = sj::parse(s->families_json());
    CHECK(fam_doc["status"]["code"].as_string() == "ok");
    CHECK(fam_doc["schema"].as_string() == "gs.store.families/1");
    const auto& families = fam_doc["families"].as_array();
    CHECK_EQ(families.size(), size_t(1));
    if (families.size() == 1) {
      const sj::Value& f = families[0];
      CHECK(f["family_key"].as_string() == expected_fk);
      CHECK_EQ(f["flops_covered"].as_int(), 2);
      CHECK_EQ(f["flops_total"].as_int(), 1755);
      CHECK_EQ(f["natural_weight_sum"].as_int(), 36);
      CHECK_NEAR(f["natural_coverage"].as_number(), 36.0 / 22100.0, 1e-12);
      CHECK(f["name"].as_string() == "BB vs BTN \xC2\xB7 100bb (2 of 1,755 flops)");

      const auto& sols = f["solutions"].as_array();
      CHECK_EQ(sols.size(), size_t(2));
      if (sols.size() == 2) {
        // Sorted by board ascending: "AsKd7c" < "QsJh2h".
        CHECK(sols[0]["board"].as_string() == "AsKd7c");
        CHECK(sols[0]["solution_id"].as_string() == id_b);
        CHECK(sols[0]["engine"].as_string() == "hu_postflop");
        CHECK(!sols[0]["spot_key"].as_string().empty());
        CHECK(!sols[0]["path"].as_string().empty());
        CHECK(sols[0].find("exploitability_pct") != nullptr);

        CHECK(sols[1]["board"].as_string() == "QsJh2h");
        CHECK(sols[1]["solution_id"].as_string() == id_a);
        CHECK(sols[1]["engine"].as_string() == "hu_postflop");
        CHECK(!sols[1]["spot_key"].as_string().empty());
        CHECK(!sols[1]["path"].as_string().empty());
        CHECK(sols[1].find("exploitability_pct") != nullptr);
      }
    }
  }

  fs::remove_all(root);
}

TEST(api_tr2_store_search_query_options) {
  // Verify mode:preflop_only search token and optional Query::family_key ("family_key": "" vs omitted).
  store::Record rec_with_fk;
  rec_with_fk.solution_id = "sol-1";
  rec_with_fk.family_key = "3f:0123456789abcdef0123456789abcdef";
  rec_with_fk.save_mode = "preflop_only";

  store::Record rec_empty_fk;
  rec_empty_fk.solution_id = "sol-2";
  rec_empty_fk.family_key = "";
  rec_empty_fk.save_mode = "standard";

  store::Query q_omitted;
  CHECK(store::parse_query(R"({"schema":"gs.store.query/1"})", q_omitted).ok());
  CHECK(!q_omitted.family_key.has_value());
  CHECK(store::matches(q_omitted, rec_with_fk));
  CHECK(store::matches(q_omitted, rec_empty_fk));

  store::Query q_empty;
  CHECK(store::parse_query(R"({"schema":"gs.store.query/1","family_key":""})", q_empty).ok());
  CHECK(q_empty.family_key.has_value() && q_empty.family_key->empty());
  CHECK(!store::matches(q_empty, rec_with_fk));
  CHECK(store::matches(q_empty, rec_empty_fk));

  store::Query q_mode;
  CHECK(store::parse_query(R"({"schema":"gs.store.query/1","text":"mode:preflop_only"})", q_mode).ok());
  CHECK(store::matches(q_mode, rec_with_fk));
  CHECK(!store::matches(q_mode, rec_empty_fk));
}
