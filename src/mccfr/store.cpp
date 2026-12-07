#include "gpusolver/mccfr/store.hpp"

#include <cstring>
#include <stdexcept>
#include <string>

namespace gs::mccfr {

StoreLayout StoreLayout::of(const PublicTree& tree) {
  StoreLayout l;
  l.slots.resize(tree.size());
  uint64_t off = 0;
  for (size_t i = 0; i < tree.size(); ++i) {
    const PublicNode& n = tree.nodes[i];
    if (n.kind != NodeKind::kDecision) continue;
    auto& s = l.slots[i];
    s.base = off;
    s.actions = n.num_children;
    s.stride = infoset_stride(n.num_children);
    s.classes = n.num_classes;
    off += uint64_t(n.num_classes) * s.stride;
    l.infosets += n.num_classes;
    l.infoset_actions += uint64_t(n.num_classes) * n.num_children;
  }
  l.bytes = off;
  return l;
}

Store::Store(const PublicTree& tree, ArenaAllocator alloc)
    : layout_(StoreLayout::of(tree)), arena_(layout_.bytes, alloc) {}

void Store::export_regrets(std::span<float> out) const {
  if (out.size() != layout_.infoset_actions) throw std::invalid_argument("Store::export_regrets: wrong size");
  float* o = out.data();
  for_each_infoset([&](const float* r, const double*, uint32_t k) {
    std::memcpy(o, r, sizeof(float) * k);
    o += k;
  });
}

void Store::export_averages(std::span<double> out) const {
  if (out.size() != layout_.infoset_actions) throw std::invalid_argument("Store::export_averages: wrong size");
  double* o = out.data();
  for_each_infoset([&](const float*, const double* s, uint32_t k) {
    std::memcpy(o, s, sizeof(double) * k);
    o += k;
  });
}

void Store::import_regrets(std::span<const float> in) {
  if (in.size() != layout_.infoset_actions) throw std::invalid_argument("Store::import_regrets: wrong size");
  const float* i = in.data();
  for_each_infoset([&](float* r, double*, uint32_t k) {
    std::memcpy(r, i, sizeof(float) * k);
    i += k;
  });
}

void Store::import_averages(std::span<const double> in) {
  if (in.size() != layout_.infoset_actions) throw std::invalid_argument("Store::import_averages: wrong size");
  const double* i = in.data();
  for_each_infoset([&](float*, double* s, uint32_t k) {
    std::memcpy(s, i, sizeof(double) * k);
    i += k;
  });
}

uint64_t Store::hash() const {
  uint64_t h = 0xcbf29ce484222325ull;
  const auto* p = reinterpret_cast<const unsigned char*>(arena_.data());
  for (uint64_t i = 0; i < layout_.bytes; ++i) {
    h ^= p[i];
    h *= 0x100000001b3ull;
  }
  return h;
}

}  // namespace gs::mccfr
