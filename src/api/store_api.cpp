// gs::api::Store (C1 / C11, E7b) over gs::store::Library (src/store). Every entry point is noexcept and turns
// StoreError, std::bad_alloc and anything else into a Status (or a gs.store.* document with that status).
#include <atomic>
#include <memory>
#include <new>

#include "gpusolver/api/engine.hpp"
#include "gsol/json.hpp"
#include "session/job_state.hpp"
#include "store/library.hpp"

namespace gs::api {

struct Store::Impl {
  std::atomic<int32_t> rc{1};
  std::string root;
  std::unique_ptr<store::Library> lib;
};
Store::Store() : impl_(new Impl) {}
Store::~Store() { delete impl_; }

namespace {
template <class F, class E>
auto guarded(F&& f, E&& on_error) noexcept -> decltype(f()) {
  try {
    return f();
  } catch (const store::StoreError& e) {
    return on_error(Status{e.code, e.what(), e.location});
  } catch (const std::bad_alloc&) {
    return on_error(Status{Code::kOutOfMemory, "out of memory", ""});
  } catch (const std::exception& e) {
    return on_error(Status{Code::kInternal, e.what(), ""});
  } catch (...) {
    return on_error(Status{Code::kInternal, "store: unknown error", ""});
  }
}
std::string list_error(const Status& st) noexcept {
  try {
    return store::error_list_json(st);
  } catch (...) {
    return {};
  }
}
std::string families_error(const Status& st) noexcept {
  try {
    solfile::json::Value s = solfile::json::Value::object();
    s.set("code", solfile::json::Value::string(std::string(session::code_name(st.code))));
    s.set("location", solfile::json::Value::string(st.location));
    s.set("message", solfile::json::Value::string(st.message));
    solfile::json::Value v = solfile::json::Value::object();
    v.set("schema", solfile::json::Value::string("gs.store.families/1"));
    v.set("status", std::move(s));
    v.set("families", solfile::json::Value::array());
    return solfile::json::canonical(v);
  } catch (...) {
    return {};
  }
}
}  // namespace

Store* store_open(const std::string& library_root, Status& out) noexcept {
  out = {};
  try {
    auto lib = std::make_unique<store::Library>(library_root);
    Store* s = new Store();
    s->impl_->root = lib->root();
    s->impl_->lib = std::move(lib);
    return s;
  } catch (const store::StoreError& e) {
    out = {e.code, e.what(), e.location};
  } catch (const std::bad_alloc&) {
    out = {Code::kOutOfMemory, "store_open: out of memory", ""};
  } catch (const std::exception& e) {
    out = {Code::kIo, std::string("store_open: ") + e.what(), ""};
  } catch (...) {
    out = {Code::kInternal, "store_open failed", ""};
  }
  return nullptr;
}

std::string Store::list_json(const std::string& query_json) noexcept {
  return guarded([&] { return impl_->lib->list_json(query_json); }, list_error);
}
std::string Store::get_json(const std::string& solution_id) noexcept {
  return guarded([&] { return impl_->lib->get_json(solution_id); }, list_error);
}
std::string Store::tags_json() noexcept {
  return guarded([&] { return impl_->lib->tags_json(); },
                 [](const Status& st) noexcept -> std::string {
                   try {
                     return store::error_tags_json(st);
                   } catch (...) {
                     return {};
                   }
                 });
}
std::string Store::families_json() noexcept {
  return guarded([&] { return impl_->lib->families_json(); }, families_error);
}
std::string Store::library_root() const noexcept {
  try {
    return impl_->root;
  } catch (...) {
    return {};
  }
}
StoreScan Store::scan(const std::string& path) noexcept {
  return guarded([&] { return impl_->lib->scan(path); },
                 [](const Status& st) noexcept {
                   StoreScan r;
                   try {
                     r.status = st;
                   } catch (...) {
                     r.status.code = st.code;
                   }
                   return r;
                 });
}
Status Store::add_file(const std::string& path) noexcept { return scan(path).status; }
Status Store::rescan() noexcept { return scan("").status; }
Status Store::set_tags(const std::string& solution_id, const StringVec& tags) noexcept {
  return guarded([&] { return impl_->lib->set_tags(solution_id, tags); }, [](const Status& st) noexcept { return st; });
}
Status Store::remove(const std::string& solution_id, bool delete_file) noexcept {
  return guarded([&] { return impl_->lib->remove(solution_id, delete_file); },
                 [](const Status& st) noexcept { return st; });
}

}  // namespace gs::api

void gs_api_store_retain(gs::api::Store* s) noexcept {
  if (s) s->impl_->rc.fetch_add(1, std::memory_order_relaxed);
}
void gs_api_store_release(gs::api::Store* s) noexcept {
  if (s && s->impl_->rc.fetch_sub(1, std::memory_order_acq_rel) == 1) delete s;
}
