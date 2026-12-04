#pragma once

#include <fcntl.h>
#include <unistd.h>

#include <cstddef>
#include <span>
#include <string>
#include <utility>

#include "omnikv-transfer/region/region.hh"
#include "omnikv-transfer/transfer/engine.hh"

namespace omnikv {

/// \brief RAII file descriptor. File regions reference the fd, but the
///        handle owns closing it: keep the handle alive as long as regions
///        into the file are in flight.
class FileHandle {
 public:
  FileHandle() = default;

  /// Opens `path` (created when `writable`); check `operator bool`.
  static FileHandle Open(const std::string& path, bool writable) {
    FileHandle h;
    h.fd_ = ::open(path.c_str(), writable ? (O_RDWR | O_CREAT) : O_RDONLY, 0644);
    return h;
  }

  FileHandle(const FileHandle&) = delete;
  FileHandle& operator=(const FileHandle&) = delete;
  FileHandle(FileHandle&& other) noexcept { *this = std::move(other); }
  FileHandle& operator=(FileHandle&& other) noexcept {
    if (this != &other) {
      Reset();
      fd_ = std::exchange(other.fd_, -1);
    }
    return *this;
  }
  ~FileHandle() { Reset(); }

  void Reset() noexcept {
    if (fd_ >= 0) ::close(fd_);
    fd_ = -1;
  }

  int Fd() const { return fd_; }
  explicit operator bool() const { return fd_ >= 0; }

  /// Region [off, off + n) inside this file.
  MemoryRegion Region(std::size_t off, std::size_t n) const {
    return MemoryRegion(FileDesc{fd_, off, FileAccess::kPosix}, n);
  }

 private:
  int fd_ = -1;
};

/// \brief Registers POSIX file paths: (File, Cpu) via pread and (Cpu, File)
///        via pwrite. (File, File) routes through the CPU pivot; a direct
///        copy_file_range path is a future optimization.
inline void RegisterFilePaths(TransferEngine& engine) {
  engine.RegisterPath(
      StorageKind::kFile, StorageKind::kCpu, [](std::span<const Segment> segments) -> Status {
        for (const auto& s : segments) {
          const FileDesc* f = s.src.IfDesc<FileDesc>();
          auto dst = s.dst.CpuView();
          if (!f || !dst || dst->size() != s.src.Size()) {
            return Status::Error(StatusCode::kInvalid, "file->cpu path: bad regions");
          }
          std::size_t done = 0;
          while (done < s.src.Size()) {
            ssize_t n = ::pread(f->fd, dst->data() + done, s.src.Size() - done,
                                static_cast<off_t>(f->offset + done));
            if (n <= 0) {
              return Status::Error(StatusCode::kIoError, "pread failed (or short read)");
            }
            done += static_cast<std::size_t>(n);
          }
        }
        return Status();
      });

  engine.RegisterPath(
      StorageKind::kCpu, StorageKind::kFile, [](std::span<const Segment> segments) -> Status {
        for (const auto& s : segments) {
          const FileDesc* f = s.dst.IfDesc<FileDesc>();
          auto src = s.src.CpuView();
          if (!f || !src || src->size() != s.dst.Size()) {
            return Status::Error(StatusCode::kInvalid, "cpu->file path: bad regions");
          }
          std::size_t done = 0;
          while (done < s.dst.Size()) {
            ssize_t n = ::pwrite(f->fd, src->data() + done, s.dst.Size() - done,
                                 static_cast<off_t>(f->offset + done));
            if (n <= 0) {
              return Status::Error(StatusCode::kIoError, "pwrite failed (or short write)");
            }
            done += static_cast<std::size_t>(n);
          }
        }
        return Status();
      });
}

}  // namespace omnikv
