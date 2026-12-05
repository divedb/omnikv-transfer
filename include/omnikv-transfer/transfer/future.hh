#pragma once

#include <condition_variable>
#include <memory>
#include <mutex>
#include <utility>

#include "omnikv-transfer/core/status.hh"

namespace omnikv {

/// \brief Handle to a submitted batch. Submit() returns immediately and the
///        batch executes on the engine's worker thread; Get() blocks until
///        completion and reports the outcome. Futures are copyable and any
///        number of threads may wait on one.
class TransferFuture {
 public:
  /// A future that is already complete with `immediate`.
  explicit TransferFuture(Status immediate);

  TransferFuture() = default;

  /// Blocks until the batch completes, then reports its outcome.
  Status Get() const;

  /// Non-blocking completion check.
  bool Ready() const;

 private:
  friend class TransferEngine;

  struct State {
    std::mutex mu;
    std::condition_variable cv;
    bool done = false;
    Status status;

    void Set(Status s) {
      {
        std::lock_guard<std::mutex> lk(mu);
        status = std::move(s);
        done = true;
      }
      cv.notify_all();
    }
  };

  explicit TransferFuture(std::shared_ptr<State> state) : state_(std::move(state)) {}

  std::shared_ptr<State> state_;
};

inline TransferFuture::TransferFuture(Status immediate)
    : state_(std::make_shared<TransferFuture::State>()) {
  state_->status = std::move(immediate);
  state_->done = true;
}

inline Status TransferFuture::Get() const {
  if (!state_) return Status::Error(StatusCode::kInvalid, "empty future");
  std::unique_lock<std::mutex> lk(state_->mu);
  state_->cv.wait(lk, [this] { return state_->done; });
  return state_->status;
}

inline bool TransferFuture::Ready() const {
  if (!state_) return true;
  std::lock_guard<std::mutex> lk(state_->mu);
  return state_->done;
}

}  // namespace omnikv
