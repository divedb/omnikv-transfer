#pragma once

#include <algorithm>
#include <condition_variable>
#include <cstddef>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "omnikv-transfer/backend/provider.hh"
#include "omnikv-transfer/core/status.hh"
#include "omnikv-transfer/region/region.hh"
#include "omnikv-transfer/transfer/future.hh"

namespace omnikv {

/// \brief One block copy: bytes from src to dst; sizes must match.
struct Segment {
  MemoryRegion src;
  MemoryRegion dst;
};

/// \brief Routes batches of Segments between storages. Movement is
///        registered pairwise paths, not region methods: each backend calls
///        RegisterPath() for the hops it implements (typically to/from the
///        CPU pivot). Submit() uses a direct path when one exists, else two
///        hops through a bounce buffer allocated from the CPU provider.
///
///        Concurrency model (v0): a single worker thread executes batches in
///        submission order. Submit() and RegisterPath() are thread-safe;
///        in-flight batches keep the paths they were routed with. Callers
///        must keep every region referenced by a submission alive until its
///        future completes. The destructor drains all in-flight batches
///        before joining the worker, so buffers and file handles must
///        outlive the engine.
class TransferEngine {
 public:
  using PathFn = std::function<Status(std::span<const Segment>)>;

  /// `cpu` mints the bounce buffer and must outlive the engine.
  TransferEngine(RegionProvider& cpu, std::size_t bounce_size = 1 << 20)
      : cpu_(cpu), bounce_size_(bounce_size) {}

  /// Drains every submitted batch, then joins the worker thread.
  ~TransferEngine();

  /// Registers (or replaces) the direct path for a kind pair.
  void RegisterPath(StorageKind from, StorageKind to, PathFn fn);

  /// Enqueues the batch for the worker thread and returns immediately.
  /// Validation and routing happen synchronously, so an invalid or
  /// unroutable submission returns an already-failed future. All segments
  /// must share one (src kind, dst kind) pair with matching sizes.
  TransferFuture Submit(std::span<const Segment> segments);

  std::size_t BounceSize() const { return bounce_size_; }

 private:
  struct Route {
    PathFn direct;               ///< set: single-hop path
    PathFn pivot_in, pivot_out;  ///< set: two hops through the CPU bounce
  };
  struct Task {
    std::vector<Segment> segments;
    Route route;
    std::shared_ptr<TransferFuture::State> state;
  };

  Route Resolve(StorageKind from, StorageKind to);
  Status Execute(const Task& task);
  Status Pivot(const PathFn& in, const PathFn& out, std::span<const Segment> segments);
  void EnsureWorkerLocked();
  void WorkerLoop();

  RegionProvider& cpu_;
  std::size_t bounce_size_;

  std::mutex paths_mu_;  // guards paths_
  std::map<std::pair<StorageKind, StorageKind>, PathFn> paths_;

  std::mutex queue_mu_;  // guards queue_ and stopping_
  std::condition_variable queue_cv_;
  std::deque<Task> queue_;
  bool stopping_ = false;
  std::thread worker_;

  Buffer bounce_;  // worker-confined: only the worker thread touches it
};

inline TransferEngine::~TransferEngine() {
  {
    std::lock_guard<std::mutex> lk(queue_mu_);
    stopping_ = true;
  }
  queue_cv_.notify_all();
  if (worker_.joinable()) worker_.join();
}

inline void TransferEngine::RegisterPath(StorageKind from, StorageKind to, PathFn fn) {
  std::lock_guard<std::mutex> lk(paths_mu_);
  paths_[{from, to}] = std::move(fn);
}

inline TransferEngine::Route TransferEngine::Resolve(StorageKind from, StorageKind to) {
  std::lock_guard<std::mutex> lk(paths_mu_);
  Route r;
  if (auto it = paths_.find({from, to}); it != paths_.end()) {
    r.direct = it->second;
    return r;
  }
  if (from != StorageKind::kCpu && to != StorageKind::kCpu) {
    auto in = paths_.find({from, StorageKind::kCpu});
    auto out = paths_.find({StorageKind::kCpu, to});
    if (in != paths_.end() && out != paths_.end()) {
      r.pivot_in = in->second;
      r.pivot_out = out->second;
    }
  }
  return r;
}

inline TransferFuture TransferEngine::Submit(std::span<const Segment> segments) {
  if (segments.empty()) {
    return TransferFuture(Status::Error(StatusCode::kInvalid, "empty batch"));
  }
  StorageKind from = segments[0].src.Place().kind;
  StorageKind to = segments[0].dst.Place().kind;
  for (const auto& s : segments) {
    if (s.src.Place().kind != from || s.dst.Place().kind != to) {
      return TransferFuture(Status::Error(StatusCode::kInvalid, "batch mixes storage kinds"));
    }
    if (s.src.Size() == 0) {
      return TransferFuture(Status::Error(StatusCode::kInvalid, "empty segment"));
    }
    if (s.src.Size() != s.dst.Size()) {
      return TransferFuture(Status::Error(StatusCode::kInvalid, "segment size mismatch"));
    }
  }
  Route route = Resolve(from, to);
  if (!route.direct && !route.pivot_in) {
    return TransferFuture(
        Status::Error(StatusCode::kUnsupported,
                      std::string("no route from ") + ToString(from) + " to " + ToString(to)));
  }
  auto state = std::make_shared<TransferFuture::State>();
  Task task;
  task.segments.assign(segments.begin(), segments.end());
  task.route = std::move(route);
  task.state = state;
  {
    std::lock_guard<std::mutex> lk(queue_mu_);
    EnsureWorkerLocked();
    queue_.push_back(std::move(task));
  }
  queue_cv_.notify_one();
  return TransferFuture(std::move(state));
}

inline void TransferEngine::EnsureWorkerLocked() {
  if (!worker_.joinable()) worker_ = std::thread([this] { WorkerLoop(); });
}

inline void TransferEngine::WorkerLoop() {
  for (;;) {
    Task task;
    {
      std::unique_lock<std::mutex> lk(queue_mu_);
      queue_cv_.wait(lk, [this] { return stopping_ || !queue_.empty(); });
      if (queue_.empty()) return;  // stopping and drained
      task = std::move(queue_.front());
      queue_.pop_front();
    }
    task.state->Set(Execute(task));
  }
}

inline Status TransferEngine::Execute(const Task& task) {
  if (task.route.direct) return task.route.direct(task.segments);
  return Pivot(task.route.pivot_in, task.route.pivot_out, task.segments);
}

/// src -> bounce -> dst, in bounce-sized chunks. Runs on the worker thread.
inline Status TransferEngine::Pivot(const PathFn& in, const PathFn& out,
                                    std::span<const Segment> segments) {
  if (!bounce_) {
    bounce_ = cpu_.Allocate(bounce_size_, 4096);
    if (!bounce_) {
      return Status::Error(StatusCode::kIoError, "bounce buffer allocation failed");
    }
  }
  for (const auto& s : segments) {
    for (std::size_t off = 0; off < s.src.Size(); off += bounce_size_) {
      const std::size_t chunk = std::min(bounce_size_, s.src.Size() - off);
      const Segment hop_in{s.src.Slice(off, chunk), bounce_.Region().Slice(0, chunk)};
      if (Status st = in(std::span<const Segment>(&hop_in, 1)); !st.Ok()) return st;
      const Segment hop_out{bounce_.Region().Slice(0, chunk), s.dst.Slice(off, chunk)};
      if (Status st = out(std::span<const Segment>(&hop_out, 1)); !st.Ok()) return st;
    }
  }
  return Status();
}

}  // namespace omnikv
