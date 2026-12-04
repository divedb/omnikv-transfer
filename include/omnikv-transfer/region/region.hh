#pragma once

#include <cassert>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <type_traits>
#include <variant>

#include "omnikv-transfer/core/storage.hh"

namespace omnikv {

/// \brief How a file-backed region is accessed. Chosen by the file backend
///        (e.g. via fstatfs magic number), never by hand.
enum class FileAccess { kPosix, kUsrbio };

/// \brief Wire protocol used to reach remote storage.
enum class RemoteProtocol { kRdma, kTcp, kS3 };

/// \brief Host-memory payload of a region.
struct CpuDesc {
  void* data = nullptr;  ///< Host address
  bool pinned = false;   ///< Registered with a transport (RDMA / GPUDirect)
  uint32_t lkey = 0;     ///< Local key if pinned, else 0
};

/// \brief GPU-memory payload of a region.
struct GpuDesc {
  void* data = nullptr;  ///< Device pointer
  int device = 0;        ///< GPU ordinal
};

/// \brief File-backed payload of a region.
struct FileDesc {
  int fd = -1;                             ///< Open file descriptor (ownership stays with caller)
  uint64_t offset = 0;                     ///< Region start within the file
  FileAccess access = FileAccess::kPosix;  ///< Detected by the file backend
};

/// \brief Remote-storage payload of a region: an rkey for RDMA peers, or an
///        opaque object handle for object stores (S3) over HTTP(S).
struct RemoteDesc {
  uint64_t handle = 0;  ///< Remote address, or opaque object id
  uint32_t key = 0;     ///< rkey for RDMA; 0 otherwise
  int endpoint = 0;     ///< Peer id, or index into the endpoint table
  RemoteProtocol protocol = RemoteProtocol::kRdma;
};

/// \brief A contiguous byte range living somewhere: a cheap, non-owning
///        value type (like std::span). Regions do not know how to move
///        bytes -- pairwise transfer paths in the TransferEngine do. Slice
///        it for KV blocks: sub-regions share the parent's registration and
///        alignment.
class MemoryRegion {
 public:
  /// Empty CPU region, like an empty span.
  MemoryRegion() = default;

  MemoryRegion(CpuDesc d, std::size_t n) : desc_(d), size_(n) {}
  MemoryRegion(GpuDesc d, std::size_t n) : desc_(d), size_(n) {}
  MemoryRegion(FileDesc d, std::size_t n) : desc_(d), size_(n) {}
  MemoryRegion(RemoteDesc d, std::size_t n) : desc_(d), size_(n) {}

  /// Where the bytes live: kind + which instance.
  StorageLocation Place() const {
    return std::visit(
        [](const auto& d) -> StorageLocation {
          using D = std::decay_t<decltype(d)>;
          if constexpr (std::is_same_v<D, CpuDesc>) {
            return {StorageKind::kCpu, 0};
          } else if constexpr (std::is_same_v<D, GpuDesc>) {
            return {StorageKind::kGpu, d.device};
          } else if constexpr (std::is_same_v<D, FileDesc>) {
            return {StorageKind::kFile, 0};
          } else {
            return {StorageKind::kRemote, d.endpoint};
          }
        },
        desc_);
  }

  std::size_t Size() const { return size_; }

  /// Host-memory view of the bytes; nullopt unless the region lives on the
  /// CPU. Files and remote objects have no pointer to memcpy into.
  std::optional<std::span<std::byte>> CpuView() const {
    if (const auto* d = std::get_if<CpuDesc>(&desc_)) {
      return std::span<std::byte>(static_cast<std::byte*>(d->data), size_);
    }
    return std::nullopt;
  }

  /// Sub-region [off, off + len): same kind, payload advanced by `off`.
  MemoryRegion Slice(std::size_t off, std::size_t len) const {
    assert(off <= size_ && len <= size_ - off);
    MemoryRegion r = *this;
    std::visit(
        [&](auto& d) {
          if constexpr (requires { d.data; }) {
            d.data = static_cast<std::byte*>(d.data) + off;
          } else if constexpr (requires { d.handle; }) {
            d.handle += off;
          } else {
            d.offset += off;
          }
        },
        r.desc_);
    r.size_ = len;
    return r;
  }

  /// Descriptor accessor: nullptr unless this region holds a `D`.
  template <class D>
  const D* IfDesc() const {
    return std::get_if<D>(&desc_);
  }

  /// Dispatch on the backend descriptor; coverage is checked at compile
  /// time. `f` must accept every descriptor type, e.g. a generic lambda.
  template <class F>
  decltype(auto) Visit(F&& f) const {
    return std::visit(std::forward<F>(f), desc_);
  }

 private:
  std::variant<CpuDesc, GpuDesc, FileDesc, RemoteDesc> desc_;
  std::size_t size_ = 0;
};

}  // namespace omnikv
