// Python bindings for omnikv-transfer.
//
// Two layers:
//  1. Low-level: CpuBuffer (buffer protocol) + TransferEngine (CPU memcpy path).
//  2. NIXL-compatible agent API, mirroring nixl._api's usage model:
//     omnikv_agent / omnikv_agent_config, register_memory, get_xfer_descs,
//     get_agent_metadata / add_remote_agent, get/deserialize descs,
//     initialize_xfer("WRITE", ...), transfer / check_xfer_state /
//     release_xfer_handle. The TCP backend carries WRITEs between two
//     processes; see benchmarks/ for the pair protocol.

#include <cstdint>
#include <cstring>
#include <span>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include <pybind11/pybind11.h>
#include <pybind11/stl.h>

#include "omnikv-transfer/backend/cpu.hh"
#include "omnikv-transfer/backend/file.hh"
#include "omnikv-transfer/backend/tcp.hh"
#include "omnikv-transfer/core/status.hh"
#include "omnikv-transfer/core/storage.hh"
#include "omnikv-transfer/region/buffer.hh"
#include "omnikv-transfer/region/region.hh"
#include "omnikv-transfer/transfer/engine.hh"
#include "omnikv-transfer/transfer/future.hh"

namespace py = pybind11;

namespace {

/// Host-memory buffer exposed via the Python buffer protocol.
class PyCpuBuffer {
 public:
  explicit PyCpuBuffer(std::size_t size) : buffer_(Provider().Allocate(size)) {
    if (!buffer_) throw std::bad_alloc();
  }

  std::size_t Size() const { return buffer_.Size(); }
  const omnikv::MemoryRegion& Region() const { return buffer_.Region(); }

  void Fill(std::uint8_t value) {
    if (auto view = buffer_.Region().CpuView()) {
      std::memset(view->data(), value, view->size());
    }
  }

 private:
  static omnikv::CpuRegionProvider& Provider() {
    static omnikv::CpuRegionProvider provider;
    return provider;
  }

  omnikv::Buffer buffer_;
};

/// Low-level engine wrapper with the CPU path registered eagerly.
class PyTransferEngine {
 public:
  explicit PyTransferEngine(std::size_t bounce_size) : engine_(cpu_, bounce_size) {
    omnikv::RegisterCpuPaths(engine_);
  }

  omnikv::TransferFuture SubmitCpu(PyCpuBuffer& src, std::size_t src_offset,
                                   PyCpuBuffer& dst, std::size_t dst_offset,
                                   std::size_t size) {
    if (size == 0 || src_offset > src.Size() || size > src.Size() - src_offset ||
        dst_offset > dst.Size() || size > dst.Size() - dst_offset) {
      throw py::value_error("SubmitCpu: region out of bounds");
    }
    omnikv::Segment segment{src.Region().Slice(src_offset, size),
                            dst.Region().Slice(dst_offset, size)};
    return engine_.Submit(std::span<const omnikv::Segment>(&segment, 1));
  }

 private:
  omnikv::CpuRegionProvider cpu_;
  omnikv::TransferEngine engine_{cpu_};
};

/// Acquires the raw (data, length) of a buffer-protocol object. The memory
/// stays valid while the owning object is alive (callers keep references).
std::pair<std::byte*, std::size_t> AcquireBuffer(py::object& obj, bool writable) {
  if (!PyObject_CheckBuffer(obj.ptr())) {
    throw py::type_error("expected a buffer-protocol object (numpy array, bytearray, ...)");
  }
  Py_buffer view;
  if (PyObject_GetBuffer(obj.ptr(), &view, writable ? PyBUF_WRITABLE : PyBUF_SIMPLE) != 0) {
    throw py::value_error("could not acquire buffer (writable required?)");
  }
  std::byte* data = static_cast<std::byte*>(view.buf);
  const std::size_t length = static_cast<std::size_t>(view.len);
  PyBuffer_Release(&view);
  return {data, length};
}

/// Agent configuration (NIXL: nixl_agent_config).
struct PyAgentConfig {
  std::vector<std::string> backends{"CPU"};
};

/// Registered host memory: keeps the Python object alive.
struct PyRegisteredMemory {
  py::object obj;
  std::byte* data = nullptr;
  std::size_t size = 0;
};

/// Local descriptor list (NIXL "xfer descs"): one Python buffer + range.
struct PyDList {
  py::object obj;
  std::uint64_t offset = 0;
  std::uint64_t size = 0;
};

/// Remote descriptor list, deserialized from get_serialized_descs() bytes.
struct PyRemoteDList {
  std::vector<std::pair<std::uint64_t, std::uint64_t>> ranges;  // (offset, size)
};

/// Transfer request handle (NIXL: nixl_xfer_handle).
struct PyXferHandle {
  std::vector<omnikv::Segment> segments;
  std::vector<omnikv::TransferFuture> futures;
  std::string last_error;
  bool released = false;
};

/// NIXL-compatible agent. v0 supports single-range descriptor lists and
/// WRITE transfers over the TCP backend; READ and multi-range descs are
/// future work. Callers must keep every buffer referenced by a submission
/// alive until check_xfer_state() reports DONE/ERR.
class PyAgent {
 public:
  PyAgent(std::string name, PyAgentConfig config) : name_(std::move(name)), engine_(cpu_) {
    for (const auto& backend : config.backends) RegisterBackend(backend);
  }

  ~PyAgent() { Close(); }

  std::vector<std::string> GetPluginList() const {
    return {"CPU", "FILE", "TCP"};
  }

  int RegisterMemory(py::object obj, std::uint64_t offset, py::object size) {
    auto [data, length] = AcquireBuffer(obj, /*writable=*/true);
    const std::uint64_t n =
        size.is_none() ? length - offset : size.cast<std::uint64_t>();
    if (offset > length || n > length - offset) {
      throw py::value_error("register_memory: range out of bounds");
    }
    const int id = next_id_++;
    registered_[id] = PyRegisteredMemory{std::move(obj), data + offset, n};
    return id;
  }

  bool DeregisterMemory(int id) { return registered_.erase(id) != 0; }

  PyDList GetXferDescs(py::object obj, std::uint64_t offset, py::object size) {
    auto [data, length] = AcquireBuffer(obj, /*writable=*/false);
    const std::uint64_t n = size.is_none() ? length - offset : size.cast<std::uint64_t>();
    if (offset > length || n > length - offset) {
      throw py::value_error("get_xfer_descs: range out of bounds");
    }
    return PyDList{std::move(obj), offset, n};
  }

  py::bytes GetAgentMetadata() const { return py::bytes(name_); }

  std::string AddRemoteAgent(py::bytes metadata) {
    std::string name = metadata;
    remote_agents_.insert(name);
    return name;
  }

  bool RemoveRemoteAgent(const std::string& name) { return remote_agents_.erase(name) != 0; }

  py::bytes GetSerializedDescs(PyDList& descs) {
    return py::bytes(std::to_string(descs.offset) + "," + std::to_string(descs.size));
  }

  PyRemoteDList DeserializeDescs(py::bytes serialized) {
    const std::string blob = serialized;
    const auto comma = blob.find(',');
    if (comma == std::string::npos) throw py::value_error("deserialize_descs: bad blob");
    PyRemoteDList descs;
    descs.ranges.emplace_back(std::stoull(blob.substr(0, comma)),
                              std::stoull(blob.substr(comma + 1)));
    return descs;
  }

  /// Target side: accept one connection and serve WRITEs into the most
  /// recently registered memory. Blocks until the peer connects; releases
  /// the GIL. Returns the peer agent's name.
  std::string Listen(const std::string& host, std::uint16_t port) {
    RequireTcp("listen");
    const PyRegisteredMemory* window = LatestRegistered();
    if (window == nullptr) throw py::value_error("register_memory before listen");
    omnikv::MemoryRegion region(omnikv::CpuDesc{window->data, false, 0}, window->size);
    const std::string peer = tcp_->Serve(host, port, region, name_);
    if (peer.empty()) throw std::runtime_error("listen: accept/handshake failed");
    remote_agents_.insert(peer);
    return peer;
  }

  /// Initiator side: connect + handshake; registers the TCP send path.
  std::string Connect(const std::string& host, std::uint16_t port) {
    RequireTcp("connect");
    const std::string peer = tcp_->Connect(host, port, name_);
    if (peer.empty()) throw std::runtime_error("connect failed");
    remote_agents_.insert(peer);
    return peer;
  }

  PyXferHandle InitializeXfer(const std::string& mode, PyDList& src, PyRemoteDList& dst,
                              const std::string& remote_agent) {
    if (mode != "WRITE") throw py::value_error("only WRITE transfers are supported");
    RequireTcp("initialize_xfer");
    if (remote_agents_.count(remote_agent) == 0) {
      throw py::value_error("unknown remote agent: " + remote_agent);
    }
    if (tcp_->PeerName() != remote_agent) {
      throw std::runtime_error("remote agent is not the connected peer");
    }
    if (dst.ranges.size() != 1) {
      throw py::value_error("v0 supports single-range remote descriptor lists");
    }
    const auto [dst_offset, dst_size] = dst.ranges.front();
    if (src.size != dst_size) throw py::value_error("descriptor size mismatch");
    auto [data, length] = AcquireBuffer(src.obj, /*writable=*/false);
    if (src.offset > length || src.size > length - src.offset) {
      throw py::value_error("stale descriptor: source buffer is too small");
    }
    PyXferHandle handle;
    handle.segments.push_back(omnikv::Segment{
        omnikv::MemoryRegion(omnikv::CpuDesc{data + src.offset, false, 0}, src.size),
        omnikv::MemoryRegion(
            omnikv::RemoteDesc{dst_offset, /*key=*/0, /*endpoint=*/0,
                               omnikv::RemoteProtocol::kTcp},
            dst_size)});
    return handle;
  }

  std::string Transfer(PyXferHandle& handle) {
    if (handle.released) throw std::runtime_error("transfer: handle already released");
    handle.futures.clear();
    handle.futures.push_back(engine_.Submit(
        std::span<const omnikv::Segment>(handle.segments.data(), handle.segments.size())));
    return StateOf(handle);
  }

  std::string CheckXferState(PyXferHandle& handle) {
    if (handle.released) throw std::runtime_error("check_xfer_state: handle released");
    return StateOf(handle);
  }

  std::string XferError(PyXferHandle& handle) const { return handle.last_error; }

  void ReleaseXferHandle(PyXferHandle& handle) {
    handle.released = true;
    handle.segments.clear();
    handle.futures.clear();
  }

  /// Blocks until n payload bytes have landed in the served window
  /// (target side); releases the GIL while waiting.
  bool WaitForBytes(std::uint64_t n, double timeout_seconds) {
    RequireTcp("wait_for_bytes");
    return tcp_->WaitForBytes(n, timeout_seconds);
  }

  std::uint64_t BytesReceived() const { return tcp_ ? tcp_->BytesReceived() : 0; }
  bool ServeClean() const { return tcp_ ? tcp_->ServeClean() : true; }
  std::string PeerName() const { return tcp_ ? tcp_->PeerName() : std::string(); }

  void Close() {
    if (tcp_) tcp_->Stop();
  }

 private:
  void RequireTcp(const char* what) {
    if (!tcp_) throw std::runtime_error(std::string(what) + ": agent not configured with the TCP backend");
  }

  void RegisterBackend(const std::string& backend) {
    if (backend == "CPU") {
      omnikv::RegisterCpuPaths(engine_);
    } else if (backend == "FILE") {
      omnikv::RegisterFilePaths(engine_);
    } else if (backend == "TCP") {
      if (!tcp_) tcp_ = std::make_unique<omnikv::TcpTransport>(engine_);
    } else {
      throw py::value_error("unknown backend: " + backend);
    }
  }

  const PyRegisteredMemory* LatestRegistered() const {
    const PyRegisteredMemory* latest = nullptr;
    for (const auto& [id, memory] : registered_) {
      (void)id;
      latest = &memory;  // unordered_map iteration; single-entry in practice
    }
    return latest;
  }

  static std::string StateOf(PyXferHandle& handle) {
    if (handle.futures.empty()) {
      handle.last_error = "transfer was never submitted";
      return "ERR";
    }
    const auto& future = handle.futures.front();
    if (!future.Ready()) return "PROC";
    omnikv::Status status = future.Get();
    if (status.Ok()) return "DONE";
    handle.last_error = status.ToString();
    return "ERR";
  }

  std::string name_;
  omnikv::CpuRegionProvider cpu_;
  omnikv::TransferEngine engine_{cpu_};
  std::unique_ptr<omnikv::TcpTransport> tcp_;
  std::unordered_map<int, PyRegisteredMemory> registered_;
  int next_id_ = 1;
  std::unordered_set<std::string> remote_agents_;
};

}  // namespace

PYBIND11_MODULE(omnikv_transfer, m) {
  m.doc() = "omnikv-transfer: move bytes between storage kinds (NIXL-compatible API).";

  py::enum_<omnikv::StorageKind>(m, "StorageKind")
      .value("Cpu", omnikv::StorageKind::kCpu)
      .value("Gpu", omnikv::StorageKind::kGpu)
      .value("File", omnikv::StorageKind::kFile)
      .value("Remote", omnikv::StorageKind::kRemote);

  py::enum_<omnikv::StatusCode>(m, "StatusCode")
      .value("Ok", omnikv::StatusCode::kOk)
      .value("Invalid", omnikv::StatusCode::kInvalid)
      .value("Unsupported", omnikv::StatusCode::kUnsupported)
      .value("IoError", omnikv::StatusCode::kIoError);

  py::class_<omnikv::Status>(m, "Status")
      .def("Ok", &omnikv::Status::Ok)
      .def("Code", &omnikv::Status::Code)
      .def("Message", &omnikv::Status::Message)
      .def("ToString", &omnikv::Status::ToString);

  py::class_<omnikv::TransferFuture>(m, "TransferFuture")
      .def("Get", &omnikv::TransferFuture::Get, py::call_guard<py::gil_scoped_release>())
      .def("Ready", &omnikv::TransferFuture::Ready);

  py::class_<PyCpuBuffer>(m, "CpuBuffer", py::buffer_protocol())
      .def(py::init<std::size_t>(), py::arg("size"))
      .def("Size", &PyCpuBuffer::Size)
      .def("Fill", &PyCpuBuffer::Fill)
      .def_buffer([](PyCpuBuffer& buffer) {
        auto view = buffer.Region().CpuView();
        return py::buffer_info(
            view->data(), /*itemsize=*/1, py::format_descriptor<std::uint8_t>::format(),
            /*ndim=*/1, {static_cast<py::ssize_t>(view->size())},
            /*strides=*/{static_cast<py::ssize_t>(1)});
      });

  py::class_<PyTransferEngine>(m, "TransferEngine")
      .def(py::init<std::size_t>(), py::arg("bounce_size") = std::size_t{1} << 20)
      .def("SubmitCpu", &PyTransferEngine::SubmitCpu, py::arg("src"), py::arg("src_offset"),
           py::arg("dst"), py::arg("dst_offset"), py::arg("size"));

  // --- NIXL-compatible layer (nixl._api usage model) ---
  py::class_<PyAgentConfig>(m, "omnikv_agent_config")
      .def(py::init<std::vector<std::string>>(), py::arg("backends") = std::vector<std::string>{"CPU"})
      .def_readwrite("backends", &PyAgentConfig::backends);

  py::class_<PyDList>(m, "desc_list");
  py::class_<PyRemoteDList>(m, "remote_desc_list");
  py::class_<PyXferHandle>(m, "xfer_handle");

  py::class_<PyAgent>(m, "omnikv_agent")
      .def(py::init<std::string, PyAgentConfig>(), py::arg("name"), py::arg("config"))
      .def("get_plugin_list", &PyAgent::GetPluginList)
      .def("register_memory", &PyAgent::RegisterMemory, py::arg("obj"), py::arg("offset") = 0,
           py::arg("size") = py::none())
      .def("deregister_memory", &PyAgent::DeregisterMemory, py::arg("handle"))
      .def("get_xfer_descs", &PyAgent::GetXferDescs, py::arg("obj"), py::arg("offset") = 0,
           py::arg("size") = py::none())
      .def("get_agent_metadata", &PyAgent::GetAgentMetadata)
      .def("add_remote_agent", &PyAgent::AddRemoteAgent, py::arg("metadata"))
      .def("remove_remote_agent", &PyAgent::RemoveRemoteAgent, py::arg("agent"))
      .def("get_serialized_descs", &PyAgent::GetSerializedDescs, py::arg("descs"))
      .def("deserialize_descs", &PyAgent::DeserializeDescs, py::arg("serialized_descs"))
      .def("listen", &PyAgent::Listen, py::arg("host"), py::arg("port"),
           py::call_guard<py::gil_scoped_release>())
      .def("connect", &PyAgent::Connect, py::arg("host"), py::arg("port"),
           py::call_guard<py::gil_scoped_release>())
      .def("initialize_xfer", &PyAgent::InitializeXfer, py::arg("mode"), py::arg("src_descs"),
           py::arg("dst_descs"), py::arg("remote_agent"))
      .def("transfer", &PyAgent::Transfer, py::arg("handle"))
      .def("check_xfer_state", &PyAgent::CheckXferState, py::arg("handle"))
      .def("xfer_error", &PyAgent::XferError, py::arg("handle"))
      .def("release_xfer_handle", &PyAgent::ReleaseXferHandle, py::arg("handle"))
      .def("wait_for_bytes", &PyAgent::WaitForBytes, py::arg("n"), py::arg("timeout"),
           py::call_guard<py::gil_scoped_release>())
      .def("bytes_received", &PyAgent::BytesReceived)
      .def("serve_clean", &PyAgent::ServeClean)
      .def("peer_name", &PyAgent::PeerName)
      .def("close", &PyAgent::Close);
}
