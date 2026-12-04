#pragma once

#include <cstddef>

namespace omnikv {

/// \brief The kind of storage a memory region lives in: host DRAM, GPU VRAM,
///        a file on disk, or a remote peer. Classifies the shape of the
///        handle and the legal operations -- not the product behind it
///        (ext4 vs 3FS vs S3 differ in StorageTraits and descriptors).
enum class StorageKind { kCpu, kGpu, kFile, kRemote };

/// \brief Stable diagnostic name for a kind ("Cpu", "Gpu", ...).
inline const char* ToString(StorageKind kind) {
  switch (kind) {
    case StorageKind::kCpu:
      return "Cpu";
    case StorageKind::kGpu:
      return "Gpu";
    case StorageKind::kFile:
      return "File";
    case StorageKind::kRemote:
      return "Remote";
  }
  return "Unknown";
}

/// \brief Identifies one concrete storage: its kind plus which instance of
///        that kind (GPU ordinal, NUMA node, remote endpoint id, ...).
struct StorageLocation {
  StorageKind kind;
  int index;

  bool operator==(const StorageLocation&) const = default;
};

/// \brief Rough latency band, ordered fastest to slowest. A scheduling hint,
///        not a contract.
enum class LatencyClass { kNanoseconds, kMicroseconds, kMilliseconds, kSeconds };

/// \brief Behavioral and performance properties of a storage, reported by
///        the backend that owns a region.
struct StorageTraits {
  LatencyClass latency = LatencyClass::kMicroseconds;  ///< Rough access latency
  bool random_write = true;                            ///< In-place partial writes (S3: false)
  std::size_t min_write_granularity = 1;               ///< S3: whole object; NVMe: block
  std::size_t alignment = 1;                           ///< Direct-path alignment requirement
};

}  // namespace omnikv
