#pragma once

#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <span>
#include <utility>

#include "omnikv-transfer/backend/provider.hh"
#include "omnikv-transfer/transfer/engine.hh"

namespace omnikv {

/// \brief Host-DRAM provider: posix_memalign. Pinning (registration with a
///        transport) arrives with the RDMA backend; pinned stays false.
class CpuRegionProvider final : public RegionProvider {
 public:
  StorageLocation Location() const override { return {StorageKind::kCpu, 0}; }

  StorageTraits Traits() const override {
    StorageTraits t;
    t.latency = LatencyClass::kNanoseconds;
    return t;
  }

  Buffer Allocate(std::size_t n, std::size_t alignment = 0) override {
    if (n == 0) return Buffer();
    const std::size_t a = alignment == 0 ? alignof(std::max_align_t) : alignment;
    if (a < sizeof(void*) || (a & (a - 1)) != 0) return Buffer();  // pow2 >= ptr
    void* p = nullptr;
    if (posix_memalign(&p, a, n) != 0) return Buffer();
    MemoryRegion mr(CpuDesc{p, /*pinned=*/false, /*lkey=*/0}, n);
    return Buffer(std::move(mr), [p](const MemoryRegion&) { std::free(p); });
  }
};

/// \brief Registers the CPU direct path: (Cpu, Cpu) via memcpy.
inline void RegisterCpuPaths(TransferEngine& engine) {
  engine.RegisterPath(StorageKind::kCpu, StorageKind::kCpu,
                      [](std::span<const Segment> segments) -> Status {
                        for (const auto& s : segments) {
                          auto src = s.src.CpuView();
                          auto dst = s.dst.CpuView();
                          if (!src || !dst || src->size() != dst->size()) {
                            return Status::Error(StatusCode::kInvalid,
                                                 "cpu path requires host views of equal size");
                          }
                          std::memcpy(dst->data(), src->data(), src->size());
                        }
                        return Status();
                      });
}

}  // namespace omnikv
