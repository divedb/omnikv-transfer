#pragma once

#include <string>
#include <utility>

namespace omnikv {

enum class StatusCode { kOk, kInvalid, kUnsupported, kIoError };

/// \brief Minimal outcome type: a code plus human-readable detail.
class Status {
 public:
  Status() = default;

  static Status Error(StatusCode code, std::string message) {
    Status s;
    s.code_ = code;
    s.message_ = std::move(message);
    return s;
  }

  bool Ok() const { return code_ == StatusCode::kOk; }
  StatusCode Code() const { return code_; }
  const std::string& Message() const { return message_; }

  /// "IoError: pread failed" (message omitted when empty).
  std::string ToString() const;

 private:
  StatusCode code_ = StatusCode::kOk;
  std::string message_;
};

inline std::string Status::ToString() const {
  const char* name = "Unknown";
  switch (code_) {
    case StatusCode::kOk:
      name = "Ok";
      break;
    case StatusCode::kInvalid:
      name = "Invalid";
      break;
    case StatusCode::kUnsupported:
      name = "Unsupported";
      break;
    case StatusCode::kIoError:
      name = "IoError";
      break;
  }
  std::string out = name;
  if (!message_.empty()) out += ": " + message_;
  return out;
}

}  // namespace omnikv
