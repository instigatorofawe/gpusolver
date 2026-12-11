#include "cuda/omaha_backend.hpp"

#include <cuda_runtime_api.h>

#include <algorithm>
#include <bit>
#include <cstddef>
#include <cstring>
#include <stdexcept>
#include <string>
#include <vector>

#include "cuda/omaha_launch.h"

namespace gs::cuda {

namespace {

static_assert(sizeof(OmahaTerminalTask) == sizeof(GsOmahaTask));
static_assert(offsetof(OmahaTerminalTask, board) == offsetof(GsOmahaTask, board_mask));
static_assert(offsetof(OmahaTerminalTask, payoff) == offsetof(GsOmahaTask, payoff));
static_assert(offsetof(OmahaTerminalTask, rake_pay) == offsetof(GsOmahaTask, rake_pay));
static_assert(offsetof(OmahaTerminalTask, kind) == offsetof(GsOmahaTask, kind));
static_assert(offsetof(OmahaTerminalTask, river) == offsetof(GsOmahaTask, board));
static_assert(uint32_t(kOmahaFold) == GS_OMAHA_FOLD && uint32_t(kOmahaShowdown) == GS_OMAHA_SHOWDOWN);
static_assert(OmahaRiverRanks::kBlocked == GS_OMAHA_BLOCKED);

void check(cudaError_t e, const std::string& what) {
  if (e != cudaSuccess)
    throw std::runtime_error("CUDA Omaha terminals: " + what + ": " + cudaGetErrorName(e) + " (" +
                             cudaGetErrorString(e) + ")");
}

// Device allocation that only grows.
template <class T>
struct DevBuf {
  T* p = nullptr;
  size_t n = 0;
  DevBuf() = default;
  DevBuf(const DevBuf&) = delete;
  DevBuf& operator=(const DevBuf&) = delete;
  ~DevBuf() {
    if (p) cudaFree(p);
  }
  void ensure(size_t want, const char* what) {
    if (want <= n && p) return;
    if (p) cudaFree(p);
    p = nullptr;
    n = 0;
    check(cudaMalloc(reinterpret_cast<void**>(&p), std::max<size_t>(want, 1) * sizeof(T)), what);
    n = std::max<size_t>(want, 1);
  }
  void upload(const T* src, size_t count, const char* what) {
    ensure(count, what);
    if (count) check(cudaMemcpy(p, src, count * sizeof(T), cudaMemcpyHostToDevice), what);
  }
  size_t bytes() const { return p ? n * sizeof(T) : 0; }
};

// Pinned host allocation that only grows (contents are lost when it grows).
template <class T>
struct PinBuf {
  T* p = nullptr;
  size_t n = 0;
  PinBuf() = default;
  PinBuf(const PinBuf&) = delete;
  PinBuf& operator=(const PinBuf&) = delete;
  ~PinBuf() {
    if (p) cudaFreeHost(p);
  }
  T* ensure(size_t want, const char* what) {
    if (want <= n && p) return p;
    if (p) cudaFreeHost(p);
    p = nullptr;
    n = 0;
    check(cudaMallocHost(reinterpret_cast<void**>(&p), std::max<size_t>(want, 1) * sizeof(T)), what);
    n = std::max<size_t>(want, 1);
    return p;
  }
  size_t bytes() const { return p ? n * sizeof(T) : 0; }
};

}  // namespace

class OmahaTerminals final : public OmahaTerminalBackend {
 public:
  OmahaTerminals(const OmahaTerminalSetup& s, OmahaCudaOptions o);
  ~OmahaTerminals() override {
    if (stream_) {
      cudaStreamSynchronize(stream_);
      cudaStreamDestroy(stream_);
    }
  }
  const char* name() const override { return "cuda"; }
  float* host_rows(int which, size_t floats) override {
    return rows_[size_t(which & 1)].ensure(floats, "allocating pinned rows");
  }
  void evaluate(int trav, const float* reach, size_t reach_floats, float* out, size_t out_floats,
                std::span<const OmahaTerminalTask> tasks) override;
  size_t host_bytes() const override { return rows_[0].bytes() + rows_[1].bytes() + tasks_h_.bytes(); }
  size_t device_bytes() const override {
    size_t b = 0;
    for (int p = 0; p < 2; ++p)
      b += ids_[p].bytes() + masks_[p].bytes() + same_[p].bytes() + groups_[p].bytes() + order_[p].bytes() +
           begin_[p].bytes();
    return b + num_groups_.bytes() + tasks_d_.bytes() + reach_d_.bytes() + out_d_.bytes() + scratch_.bytes() +
           counter_.bytes();
  }
  const OmahaCudaShape& shape() const { return shape_; }

 private:
  OmahaCudaOptions o_;
  OmahaCudaShape shape_;
  int k_ = 0;
  uint32_t n_[2] = {0, 0};
  cudaStream_t stream_ = nullptr;
  DevBuf<uint32_t> ids_[2];
  DevBuf<uint64_t> masks_[2];
  DevBuf<int32_t> same_[2];
  DevBuf<uint8_t> groups_[2];
  DevBuf<uint32_t> order_[2], begin_[2];
  DevBuf<uint16_t> num_groups_;
  DevBuf<GsOmahaTask> tasks_d_;
  DevBuf<float> reach_d_, out_d_;
  DevBuf<int64_t> scratch_;
  DevBuf<uint32_t> counter_;
  PinBuf<float> rows_[2];
  PinBuf<GsOmahaTask> tasks_h_;
};

OmahaTerminals::OmahaTerminals(const OmahaTerminalSetup& s, OmahaCudaOptions o) : o_(o) {
  if (!s.hands[0] || !s.hands[1] || !s.subsets) throw std::invalid_argument("CUDA Omaha terminals: incomplete setup");
  int count = 0;
  if (cudaGetDeviceCount(&count) != cudaSuccess || o.device < 0 || o.device >= count)
    throw std::runtime_error("CUDA Omaha terminals: no CUDA device " + std::to_string(o.device));
  check(cudaSetDevice(o.device), "selecting the device");
  int smem_optin = 0, sms = 0;
  check(cudaDeviceGetAttribute(&smem_optin, cudaDevAttrMaxSharedMemoryPerBlockOptin, o.device), "device attributes");
  check(cudaDeviceGetAttribute(&sms, cudaDevAttrMultiProcessorCount, o.device), "device attributes");
  k_ = s.subsets->k();
  const uint32_t bins = s.subsets->num_bins();
  // Device bin numbering: by subset size (then SubsetIndex's id), so the small subsets, which hold the most
  // hands per bin, are the first bins and go to shared memory.
  std::vector<uint32_t> dev_id(bins);
  uint32_t small = 1;  // bins of at most two cards, with the zero bin
  {
    std::vector<uint32_t> by(bins);
    for (uint32_t b = 0; b < bins; ++b) by[b] = b;
    auto size_of = [&](uint32_t b) { return b == 0 ? 0 : std::popcount(s.subsets->bin_mask(b)); };
    std::stable_sort(by.begin(), by.end(), [&](uint32_t x, uint32_t y) { return size_of(x) < size_of(y); });
    for (uint32_t r = 0; r < bins; ++r) dev_id[by[r]] = r;
    for (uint32_t b = 1; b < bins; ++b) small += size_of(b) <= 2;
  }
  size_t static_smem = 0;
  check(omaha_static_smem_bytes(k_, &static_smem), "kernel attributes");
  const uint32_t cap = uint32_t((size_t(smem_optin) - static_smem - 64) / 8);
  const uint32_t shared = o.shared_bins ? std::min(o.shared_bins, bins) : std::min(small, cap);
  if (shared > cap) throw std::invalid_argument("CUDA Omaha terminals: shared_bins above the shared memory limit");
  int per_sm = 0;
  check(omaha_blocks_per_sm(k_, o.threads, shared, &per_sm), "occupancy");
  if (per_sm < 1) throw std::runtime_error("CUDA Omaha terminals: the kernel does not fit on a multiprocessor");
  shape_.threads = o.threads;
  shape_.blocks = o.blocks > 0 ? o.blocks : per_sm * sms;
  shape_.shared_bins = shared;
  shape_.num_bins = bins;

  const int M = s.subsets->per_hand();
  const OmahaRiverRanks* rk = s.ranks;
  for (int p = 0; p < 2; ++p) {
    const HandSet& h = *s.hands[p];
    const size_t n = size_t(h.size());
    n_[p] = uint32_t(n);
    std::vector<uint32_t> ids(n * size_t(M));
    const uint32_t* src = s.subsets->ids(p, 0);
    for (size_t x = 0; x < ids.size(); ++x) ids[x] = dev_id[src[x]];
    ids_[p].upload(ids.data(), ids.size(), "uploading subset ids");
    masks_[p].upload(h.masks.data(), n, "uploading masks");
    std::vector<int32_t> same(n);
    for (size_t i = 0; i < n; ++i) same[i] = s.subsets->same_hand(p, int(i));
    same_[p].upload(same.data(), n, "uploading identical-hand maps");
    if (!rk) continue;
    const size_t nb = size_t(rk->num_boards());
    groups_[p].upload(rk->groups(p, 0), nb * n, "uploading rank groups");
    // Hands by group ascending per board (stable: index order within a group), live hands only.
    std::vector<uint32_t> order(nb * n, 0), begin(nb * GS_OMAHA_GROUP_STRIDE, 0);
    for (size_t b = 0; b < nb; ++b) {
      const uint8_t* g = rk->groups(p, int(b));
      uint32_t* bg = begin.data() + b * GS_OMAHA_GROUP_STRIDE;
      std::vector<uint32_t> cnt(GS_OMAHA_GROUP_STRIDE, 0);
      for (size_t i = 0; i < n; ++i)
        if (g[i] != GS_OMAHA_BLOCKED) ++cnt[g[i]];
      uint32_t acc = 0;
      for (int x = 0; x < GS_OMAHA_GROUP_STRIDE; ++x) {
        bg[x] = acc;
        acc += cnt[size_t(x)];
      }
      std::vector<uint32_t> pos(bg, bg + GS_OMAHA_GROUP_STRIDE);
      uint32_t* ord = order.data() + b * n;
      for (size_t i = 0; i < n; ++i)
        if (g[i] != GS_OMAHA_BLOCKED) ord[pos[g[i]]++] = uint32_t(i);
    }
    order_[p].upload(order.data(), order.size(), "uploading group orders");
    begin_[p].upload(begin.data(), begin.size(), "uploading group starts");
  }
  if (rk) {
    std::vector<uint16_t> ng(size_t(rk->num_boards()));
    for (int b = 0; b < rk->num_boards(); ++b) ng[size_t(b)] = uint16_t(rk->num_groups(b));
    num_groups_.upload(ng.data(), ng.size(), "uploading group counts");
  }
  scratch_.ensure(size_t(shape_.blocks) * omaha_scratch_per_block(n_[0], n_[1], bins, shared), "allocating scratch");
  counter_.ensure(1, "allocating the item counter");
  // Last: the destructor does not run when the constructor throws, and the buffers above free themselves.
  check(cudaStreamCreateWithFlags(&stream_, cudaStreamNonBlocking), "creating a stream");
}

void OmahaTerminals::evaluate(int trav, const float* reach, size_t reach_floats, float* out, size_t out_floats,
                              std::span<const OmahaTerminalTask> tasks) {
  if (tasks.empty()) return;
  check(cudaSetDevice(o_.device), "selecting the device");
  GsOmahaTask* th = tasks_h_.ensure(tasks.size(), "allocating pinned tasks");
  std::memcpy(th, tasks.data(), tasks.size() * sizeof(GsOmahaTask));
  tasks_d_.ensure(tasks.size(), "allocating tasks");
  reach_d_.ensure(reach_floats, "allocating reach rows");
  out_d_.ensure(out_floats, "allocating output rows");
  check(cudaMemcpyAsync(tasks_d_.p, th, tasks.size() * sizeof(GsOmahaTask), cudaMemcpyHostToDevice, stream_),
        "copying tasks");
  check(cudaMemcpyAsync(reach_d_.p, reach, reach_floats * sizeof(float), cudaMemcpyHostToDevice, stream_),
        "copying reach rows");
  GsOmahaParams prm{};
  prm.k = uint32_t(k_);
  prm.num_bins = shape_.num_bins;
  prm.shared_bins = shape_.shared_bins;
  prm.n_tasks = uint32_t(tasks.size());
  prm.split = o_.split > 0 ? uint32_t(o_.split)
                           : uint32_t(std::clamp<size_t>(size_t(shape_.blocks) / tasks.size(), 1, 4));
  prm.trav = uint32_t(trav);
  GsOmahaArgs a{};
  for (int p = 0; p < 2; ++p) {
    GsOmahaSide& sd = a.side[p];
    sd.ids = ids_[p].p;
    sd.masks = masks_[p].p;
    sd.same = same_[p].p;
    sd.groups = groups_[p].p;
    sd.order = order_[p].p;
    sd.group_begin = begin_[p].p;
    sd.n = n_[p];
  }
  a.num_groups = num_groups_.p;
  a.tasks = tasks_d_.p;
  a.reach = reach_d_.p;
  a.out = out_d_.p;
  a.scratch = scratch_.p;
  a.counter = counter_.p;
  const int blocks = int(std::min<size_t>(size_t(shape_.blocks), tasks.size() * prm.split));
  check(launch_omaha_terminals(shape_.threads, blocks, prm, a, stream_), "launching the kernel");
  check(cudaMemcpyAsync(out, out_d_.p, out_floats * sizeof(float), cudaMemcpyDeviceToHost, stream_),
        "copying output rows");
  check(cudaStreamSynchronize(stream_), "running the kernel");
}

std::unique_ptr<OmahaTerminalBackend> make_omaha_terminals(const OmahaTerminalSetup& setup, OmahaCudaOptions o) {
  return std::make_unique<OmahaTerminals>(setup, o);
}

OmahaCudaShape omaha_terminals_shape(const OmahaTerminalBackend& b) {
  const auto* t = dynamic_cast<const OmahaTerminals*>(&b);
  return t ? t->shape() : OmahaCudaShape{};
}

OmahaTerminalFactory omaha_terminal_factory(OmahaCudaOptions o, std::string* why) {
  int count = 0;
  const cudaError_t e = cudaGetDeviceCount(&count);
  if (e != cudaSuccess || count <= o.device || o.device < 0) {
    if (why)
      *why = e != cudaSuccess ? std::string("no CUDA device (") + cudaGetErrorName(e) + ")"
                              : "no CUDA device " + std::to_string(o.device);
    return {};
  }
  return [o](const OmahaTerminalSetup& s) { return make_omaha_terminals(s, o); };
}

}  // namespace gs::cuda
