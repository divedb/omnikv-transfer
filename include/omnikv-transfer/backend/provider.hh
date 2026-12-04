#pragma once

#include <cstddef>

#include "omnikv-transfer/core/storage.hh"
#include "omnikv-transfer/region/buffer.hh"

namespace omnikv {

/// \brief A backend that mints and releases owned regions on one storage.
///        Only providers create *registered* regions: pinning, transport
///        keys, and alignment are decided here -- never by callers. A
///        provider also reports the traits a scheduler needs.
class RegionProvider {
 public:
  virtual ~RegionProvider() = default;

  /// Where regions minted by this provider live.
  virtual StorageLocation Location() const = 0;

  /// Performance/behavior report for scheduling decisions.
  virtual StorageTraits Traits() const = 0;

  /// Allocates `n` bytes, honoring `alignment` when possible
  /// (0 = the storage's natural alignment). Empty Buffer on failure.
  virtual Buffer Allocate(std::size_t n, std::size_t alignment = 0) = 0;
};

}  // namespace omnikv
