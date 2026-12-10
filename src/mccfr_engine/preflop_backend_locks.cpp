// MC18: the preflop backend's node locks (preflop_backend_impl.hpp; preflop_locks.hpp).
#include "mccfr_engine/preflop_backend_impl.hpp"

namespace gs::mccfr_engine {

namespace preflop_impl {

// ---- MC18: node locks
api::LockResult PreflopBackend::set_locks(const std::string& doc, bool apply) {
  api::LockResult r;
  if (kind_ != Kind::kMccfr || !engine_) {
    r.status = {Code::kUnsupported,
                kind_ == Kind::kLoaded ? "an opened solution cannot change its locks"
                                       : "node locking needs the nlhe_mccfr engine",
                ""};
    return r;
  }
  const auto resolve = [this](const std::string& path) {
    LockTarget t;
    std::string p = path;
    if (p.rfind("isolver://", 0) == 0) {
      p = canonical_path(path, t.status);
      if (!t.status.ok()) return t;
    } else if (p.rfind("r:", 0) == 0) {
      t.status = {Code::kUnsupported, "Pio node ids do not exist for preflop-rooted spots", path};
      return t;
    }
    const Walk w = walk(p, t.status);
    if (w.empty()) {
      if (t.status.ok()) t.status = {Code::kNotFound, "no such node", path};
      return t;
    }
    const size_t last = w.size() - 1;
    if (w.is_post(last)) {
      t.status = {Code::kUnsupported, "postflop (bucket) nodes of a blueprint cannot be locked", path};
      return t;
    }
    if (!is_decision(w, last)) {
      t.status = {Code::kInvalidArgument, "not a decision node", path};
      return t;
    }
    const McNode& nd = spot_.view->node(w.pre[last]);
    t.node = w.pre[last];
    t.actor = nd.actor;
    t.path = nd.path;
    for (const api::Action& a : nd.actions) t.actions.push_back(a.token);
    return t;
  };
  PreflopLockPlan plan = plan_preflop_locks(doc, resolve, spot_.view->spot().weights);
  r = std::move(plan.result);
  r.bytes = memory_;
  if (!r.status.ok() || !apply) return r;
  try {
    engine_->set_locks(plan.locks);
  } catch (const std::invalid_argument& e) {
    r.status = {Code::kInvalidArgument, e.what(), "/locks"};
    r.errors.push_back({-1, r.status});
    return r;
  } catch (const std::bad_alloc&) {
    r.status = {Code::kOutOfMemory, "set_locks: the locks were not applied", ""};
    return r;
  }
  const double scale = lock_regret_scale();
  for (const mccfr::InfosetLock& w : plan.writes) engine_->set_strategy(w.node, w.cls, w.strategy, scale);
  r.applied = true;
  locks_json_ = std::move(plan.persistent_json);
  profile_valid_ = false;  // the average strategy now holds the locks
  if (values_iteration_ > 0) value_pass();
  return r;
}

std::vector<uint8_t> PreflopBackend::locked_flags() const {
  const auto& dec = spot_.tree->decision_nodes();
  std::vector<uint8_t> f(dec.size() * size_t(K), 0);
  for (size_t d = 0; d < dec.size(); ++d)
    for (int c = 0; c < K; ++c) f[d * size_t(K) + size_t(c)] = engine_->locked(uint32_t(dec[d]), uint32_t(c));
  return f;
}

}  // namespace preflop_impl

}  // namespace gs::mccfr_engine
