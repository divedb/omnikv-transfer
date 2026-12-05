// TCP data-plane backend (standalone ASIO, synchronous).
//
// Usage model mirrors NIXL's agent flow: the target agent listens and serves
// incoming WRITEs into a registered CPU window; the initiator connects,
// exchanges agent metadata in the handshake, and submits WRITE transfers
// through the TransferEngine. Frames on the wire are:
//
//   [u64 dst_offset][u64 length][payload bytes...]
//
// The (Cpu -> Remote[kTcp]) path pushes frames from the engine worker; a
// receiver-side serve thread reads frames straight into the window. Both
// directions of the TCP stream are used (full duplex), so the sender's data
// path never blocks on the receiver's progress.

#pragma once

#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <condition_variable>
#include <utility>
#include <vector>

#include <asio.hpp>

#include "omnikv-transfer/core/status.hh"
#include "omnikv-transfer/region/region.hh"
#include "omnikv-transfer/transfer/engine.hh"

namespace omnikv {

/// \brief Frame header streamed before every segment payload.
#pragma pack(push, 1)
struct TcpFrameHeader {
  std::uint64_t offset;  ///< Destination offset within the receiver's window
  std::uint64_t length;  ///< Payload bytes that follow the header
};
#pragma pack(pop)

/// \brief One TCP connection between two agents; synchronous ASIO, blocking
///        reads/writes on the calling thread.
class TcpConnection {
 public:
  explicit TcpConnection(asio::ip::tcp::socket socket) : socket_(std::move(socket)) {
    std::error_code ec;
    socket_.set_option(asio::ip::tcp::no_delay(true), ec);  // kill Nagle for small frames
  }

  /// Length-prefixed metadata exchange; returns the peer's metadata blob,
  /// empty on failure. Small blobs only (handshake is write-then-read).
  std::string ExchangeMetadata(const std::string& self_metadata) {
    const std::uint32_t len = static_cast<std::uint32_t>(self_metadata.size());
    if (!WriteExact(&len, sizeof len).Ok()) return {};
    if (!WriteExact(self_metadata.data(), len).Ok()) return {};
    std::uint32_t peer_len = 0;
    if (!ReadExact(&peer_len, sizeof peer_len).Ok()) return {};
    std::string peer(peer_len, '\0');
    if (peer_len > 16 * 1024 * 1024) return {};  // sanity limit
    if (peer_len > 0 && !ReadExact(peer.data(), peer_len).Ok()) return {};
    return peer;
  }

  /// Reads exactly n bytes; kIoError (or clean EOF) on failure.
  Status ReadExact(void* data, std::size_t n) {
    if (n == 0) return Status();
    std::error_code ec;
    asio::read(socket_, asio::buffer(data, n), asio::transfer_exactly(n), ec);
    if (ec) return Status::Error(StatusCode::kIoError, "tcp read: " + ec.message());
    return Status();
  }

  /// Writes exactly n bytes.
  Status WriteExact(const void* data, std::size_t n) {
    if (n == 0) return Status();
    std::error_code ec;
    asio::write(socket_, asio::buffer(data, n), asio::transfer_exactly(n), ec);
    if (ec) return Status::Error(StatusCode::kIoError, "tcp write: " + ec.message());
    return Status();
  }

  /// Streams one frame: header + payload.
  Status SendFrame(const void* payload, std::size_t length, std::uint64_t dst_offset) {
    TcpFrameHeader header{dst_offset, length};
    if (Status st = WriteExact(&header, sizeof header); !st.Ok()) return st;
    return WriteExact(payload, length);
  }

  void Close() {
    std::error_code ec;
    socket_.shutdown(asio::ip::tcp::socket::shutdown_both, ec);
    socket_.close(ec);
  }

  bool IsOpen() const { return socket_.is_open(); }

 private:
  asio::ip::tcp::socket socket_;
};

/// \brief TCP backend: connection lifecycle plus the (Cpu -> Remote[kTcp])
///        WRITE path registered into a TransferEngine. On the target side,
///        Serve() accepts one connection and spawns a thread that writes
///        incoming frames into a registered CPU window.
class TcpTransport {
 public:
  /// `engine` must outlive the transport. The path is only registered for
  /// the sender (Connect); the target never submits Cpu -> Remote.
  explicit TcpTransport(TransferEngine& engine) : engine_(engine) {}

  ~TcpTransport() { Stop(); }

  TcpTransport(const TcpTransport&) = delete;
  TcpTransport& operator=(const TcpTransport&) = delete;

  /// Target side: bind+listen on (host, port), accept one connection, run
  /// the handshake, and start the serve loop into `window`. Blocks until
  /// the peer connects; returns the peer agent's name ("" on failure).
  std::string Serve(const std::string& host, std::uint16_t port, MemoryRegion window,
                    const std::string& self_name);

  /// Initiator side: connect, run the handshake, register the send path.
  /// Returns the peer agent's name ("" on failure).
  std::string Connect(const std::string& host, std::uint16_t port,
                      const std::string& self_name);

  /// Blocks until n bytes have landed in the window (or timeout seconds).
  bool WaitForBytes(std::uint64_t n, double timeout_seconds);

  std::uint64_t BytesReceived() const {
    std::lock_guard<std::mutex> lock(mu_);
    return bytes_received_;
  }

  /// Name of the connected peer agent.
  std::string PeerName() const {
    std::lock_guard<std::mutex> lock(mu_);
    return peer_name_;
  }

  /// True if the serve loop ended without a protocol error.
  bool ServeClean() const {
    std::lock_guard<std::mutex> lock(mu_);
    return serve_clean_;
  }

  /// Closes the connection and joins the serve thread. Called by the
  /// destructor; safe to call explicitly.
  void Stop();

 private:
  void RegisterSendPath();
  void ServeLoop(MemoryRegion window);

  asio::io_context io_;
  TransferEngine& engine_;
  std::unique_ptr<TcpConnection> conn_;
  std::unique_ptr<std::thread> serve_thread_;

  mutable std::mutex mu_;
  std::condition_variable cv_;
  std::uint64_t bytes_received_ = 0;
  std::string peer_name_;
  bool serve_clean_ = true;
};

inline std::string TcpTransport::Serve(const std::string& host, std::uint16_t port,
                                       MemoryRegion window, const std::string& self_name) {
  std::error_code ec;
  const asio::ip::tcp::endpoint endpoint(asio::ip::make_address(host), port);
  asio::ip::tcp::acceptor acceptor(io_);
  acceptor.open(endpoint.protocol(), ec);
  if (!ec) acceptor.set_option(asio::ip::tcp::acceptor::reuse_address(true), ec);
  if (!ec) acceptor.bind(endpoint, ec);
  if (!ec) acceptor.listen(asio::socket_base::max_listen_connections, ec);
  if (ec) return {};
  asio::ip::tcp::socket socket(io_);
  acceptor.accept(socket, ec);
  if (ec) return {};
  conn_ = std::make_unique<TcpConnection>(std::move(socket));
  const std::string peer = conn_->ExchangeMetadata(self_name);
  if (peer.empty()) return {};
  {
    std::lock_guard<std::mutex> lock(mu_);
    peer_name_ = peer;
  }
  serve_thread_ = std::make_unique<std::thread>([this, window] { ServeLoop(window); });
  return peer;
}

inline std::string TcpTransport::Connect(const std::string& host, std::uint16_t port,
                                         const std::string& self_name) {
  std::error_code ec;
  asio::ip::tcp::socket socket(io_);
  socket.connect(asio::ip::tcp::endpoint(asio::ip::make_address(host), port), ec);
  if (ec) return {};
  conn_ = std::make_unique<TcpConnection>(std::move(socket));
  const std::string peer = conn_->ExchangeMetadata(self_name);
  if (peer.empty()) return {};
  {
    std::lock_guard<std::mutex> lock(mu_);
    peer_name_ = peer;
  }
  RegisterSendPath();
  return peer;
}

inline void TcpTransport::RegisterSendPath() {
  engine_.RegisterPath(
      StorageKind::kCpu, StorageKind::kRemote,
      [this](std::span<const Segment> segments) -> Status {
        for (const auto& segment : segments) {
          const RemoteDesc* dst = segment.dst.IfDesc<RemoteDesc>();
          auto src = segment.src.CpuView();
          if (!dst || !src || dst->protocol != RemoteProtocol::kTcp) {
            return Status::Error(StatusCode::kInvalid, "tcp path: bad regions");
          }
          if (dst->endpoint != 0 || !conn_) {
            return Status::Error(StatusCode::kInvalid, "tcp path: no connection");
          }
          if (Status st = conn_->SendFrame(src->data(), src->size(), dst->handle); !st.Ok()) {
            return st;
          }
        }
        return Status();
      });
}

inline void TcpTransport::ServeLoop(MemoryRegion window) {
  auto view = window.CpuView();
  if (!view) {
    std::lock_guard<std::mutex> lock(mu_);
    serve_clean_ = false;
    return;
  }
  std::byte* base = view->data();
  const std::size_t window_size = view->size();
  for (;;) {
    TcpFrameHeader header{};
    if (!conn_->ReadExact(&header, sizeof header).Ok()) return;  // EOF: peer closed
    if (header.offset > window_size || header.length > window_size - header.offset) {
      std::lock_guard<std::mutex> lock(mu_);
      serve_clean_ = false;
      return;
    }
    if (!conn_->ReadExact(base + header.offset, header.length).Ok()) {
      std::lock_guard<std::mutex> lock(mu_);
      serve_clean_ = false;
      return;
    }
    {
      std::lock_guard<std::mutex> lock(mu_);
      bytes_received_ += header.length;
    }
    cv_.notify_all();
  }
}

inline bool TcpTransport::WaitForBytes(std::uint64_t n, double timeout_seconds) {
  std::unique_lock<std::mutex> lock(mu_);
  return cv_.wait_for(lock, std::chrono::duration<double>(timeout_seconds),
                      [&] { return bytes_received_ >= n; });
}

inline void TcpTransport::Stop() {
  if (conn_) conn_->Close();
  if (serve_thread_ && serve_thread_->joinable()) serve_thread_->join();
  conn_.reset();
}

/// \brief Metadata blob exchanged in the handshake: the agent name. Opaque
///        bytes from the API's point of view (NIXL exchanges opaque blobs
///        too); kept trivially parseable for tools.
inline std::string TcpAgentNameFromMetadata(const std::string& metadata) { return metadata; }

}  // namespace omnikv
