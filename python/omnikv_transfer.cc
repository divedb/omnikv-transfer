// Python bindings for omnikv-transfer.
//
// v0 surface: StorageKind/StatusCode/Status, a host-memory CpuBuffer that
// implements the Python buffer protocol (memoryview/numpy compatible), and a
// TransferEngine that moves bytes CPU -> CPU asynchronously. Binding the
// file backend safely requires handles to outlive the engine (Python GC
// order is not under our control), so it is deliberately left for later.

#include <pybind11/pybind11.h>

#include <cstdint>
#include <cstring>
#include <span>
#include <stdexcept>

#include "omnikv-transfer/backend/cpu.hh"
#include "omnikv-transfer/core/status.hh"
#include "omnikv-transfer/core/storage.hh"
#include "omnikv-transfer/region/buffer.hh"
#include "omnikv-transfer/transfer/engine.hh"
#include "omnikv-transfer/transfer/future.hh"

namespace py = pybind11;

namespace {

/// Host-memory buffer, minter of regions, exposed via buffer protocol.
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

/// TransferEngine wrapper: registers the CPU paths eagerly, since a
/// Python-level engine with no paths registered would be useless. Callers
/// must keep the source and destination buffers alive until the returned
/// future completes (Get() returns).
class PyTransferEngine {
 public:
  explicit PyTransferEngine(std::size_t bounce_size) : engine_(cpu_, bounce_size) {
    omnikv::RegisterCpuPaths(engine_);
  }

  omnikv::TransferFuture SubmitCpu(PyCpuBuffer& src, std::size_t src_offset, PyCpuBuffer& dst,
                                   std::size_t dst_offset, std::size_t size) {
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
  omnikv::TransferEngine engine_;
};

}  // namespace

PYBIND11_MODULE(omnikv_transfer, m) {
  m.doc() = "omnikv-transfer: move bytes between storage kinds.";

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
        return py::buffer_info(view->data(), /*itemsize=*/1,
                               py::format_descriptor<std::uint8_t>::format(),
                               /*ndim=*/1, {static_cast<py::ssize_t>(view->size())},
                               /*strides=*/{static_cast<py::ssize_t>(1)});
      });

  py::class_<PyTransferEngine>(m, "TransferEngine")
      .def(py::init<std::size_t>(), py::arg("bounce_size") = std::size_t{1} << 20)
      .def("SubmitCpu", &PyTransferEngine::SubmitCpu, py::arg("src"), py::arg("src_offset"),
           py::arg("dst"), py::arg("dst_offset"), py::arg("size"));
}
