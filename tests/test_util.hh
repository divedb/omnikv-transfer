// Shared helpers for omnikv-transfer tests.
#pragma once

#include <unistd.h>

#include <filesystem>
#include <string>
#include <vector>

namespace omnikv::testing {

/// Creates unique scratch files in the system temp directory and unlinks
/// them all on destruction. One instance per test (or fixture).
class ScratchFiles {
 public:
  ScratchFiles() = default;
  ~ScratchFiles() {
    for (const auto& path : paths_) ::unlink(path.c_str());
  }
  ScratchFiles(const ScratchFiles&) = delete;
  ScratchFiles& operator=(const ScratchFiles&) = delete;

  /// Returns a fresh, unique scratch path (the file may not exist yet).
  std::string New() {
    static int counter = 0;
    const std::string name =
        "omnikv_gtest_" + std::to_string(::getpid()) + "_" + std::to_string(counter++) + ".bin";
    std::string path = (std::filesystem::temp_directory_path() / name).string();
    paths_.push_back(path);
    return path;
  }

 private:
  std::vector<std::string> paths_;
};

}  // namespace omnikv::testing
