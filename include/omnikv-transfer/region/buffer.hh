#pragma once

#include <functional>
#include <utility>

#include "omnikv-transfer/region/region.hh"

namespace omnikv {

/// \brief Owning counterpart to MemoryRegion: the region plus a release
///        callback that returns the bytes to whoever minted them (malloc,
///        a CUDA allocator, an RDMA pool, ...). Movable, not copyable.
///        Region() hands out non-owning handles to the same bytes.
class Buffer {
 public:
  /// Receives the region being released; may use any descriptor field.
  using ReleaseFn = std::function<void(const MemoryRegion&)>;

  Buffer() = default;
  Buffer(MemoryRegion region, ReleaseFn release)
      : region_(std::move(region)), release_(std::move(release)) {}

  Buffer(const Buffer&) = delete;
  Buffer& operator=(const Buffer&) = delete;

  Buffer(Buffer&& other) noexcept { *this = std::move(other); }
  Buffer& operator=(Buffer&& other) noexcept {
    if (this != &other) {
      Reset();
      region_ = std::exchange(other.region_, MemoryRegion());
      release_ = std::exchange(other.release_, nullptr);
    }
    return *this;
  }

  ~Buffer() { Reset(); }

  /// Runs the release callback (once) and empties the buffer.
  void Reset() noexcept {
    if (release_) {
      release_(region_);
      release_ = nullptr;
    }
    region_ = MemoryRegion();
  }

  const MemoryRegion& Region() const { return region_; }
  std::size_t Size() const { return region_.Size(); }
  explicit operator bool() const { return region_.Size() != 0; }

 private:
  MemoryRegion region_;
  ReleaseFn release_;
};

}  // namespace omnikv
