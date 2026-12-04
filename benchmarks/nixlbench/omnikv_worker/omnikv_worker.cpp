/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 omnikv-transfer contributors.
 * SPDX-License-Identifier: Apache-2.0
 *
 * Part of the omnikv-transfer NIXLBench integration
 * (omnikv-transfer/benchmarks/nixlbench); licensed like the NIXLBench tree it
 * is applied to.
 */

#include "worker/omnikv/omnikv_worker.h"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <thread>
#include <utility>

#include <omp.h>

namespace {

// One descriptor as exchanged between the two ranks: the offset of the
// target's buffer inside its serve window (where the NIXL worker carries the
// remote virtual address), the length and the device id. Both ranks run on
// the same host, so the struct is exchanged as-is.
struct OmnikvRemoteDesc {
    uint64_t offset;
    uint64_t len;
    int32_t dev_id;
    int32_t reserved;
};
static_assert(sizeof(OmnikvRemoteDesc) == 24, "layout shared by both ranks");

} // namespace

xferBenchOmnikvWorker::xferBenchOmnikvWorker()
    : engine_(cpu_) {
    if (!configSupported()) {
        std::cerr << "Unsupported configuration for omnikv worker" << std::endl;
        std::cerr << "Supported configuration: " << std::endl;
        std::cerr << std::string(20, '*') << std::endl;
        std::cerr << "runtime_type = ASIO" << std::endl;
        std::cerr << "initiator_seg_type = DRAM" << std::endl;
        std::cerr << "target_seg_type = DRAM" << std::endl;
        std::cerr << "op_type = WRITE" << std::endl;
        std::cerr << "num_initiator_dev = 1" << std::endl;
        std::cerr << "num_target_dev = 1" << std::endl;
        std::cerr << "scheme = pairwise" << std::endl;
        std::cerr << "mode = SG" << std::endl;
        std::cerr << "use_hugepages = reregister_mem = prepared_xfer = use_device_api = false"
                  << std::endl;
        std::cerr << std::string(20, '*') << std::endl;
        std::exit(EXIT_FAILURE);
    }

    // Registers no path by itself; Connect() registers (Cpu -> Remote[kTcp]).
    tcp_ = std::make_unique<omnikv::TcpTransport>(engine_);
}

bool
xferBenchOmnikvWorker::configSupported() {
    // The TCP backend serves one registered window per agent over one
    // connection and only implements WRITE, so the worker is limited to a
    // pairwise DRAM run. The ASIO runtime is the one runtime that names the
    // peer address the data plane listens on / connects to.
    return (XFERBENCH_RT_ASIO == xferBenchConfig::runtime_type) &&
           (XFERBENCH_SEG_TYPE_DRAM == xferBenchConfig::initiator_seg_type) &&
           (XFERBENCH_SEG_TYPE_DRAM == xferBenchConfig::target_seg_type) &&
           (XFERBENCH_OP_WRITE == xferBenchConfig::op_type) &&
           (XFERBENCH_SCHEME_PAIRWISE == xferBenchConfig::scheme) &&
           (XFERBENCH_MODE_SG == xferBenchConfig::mode) &&
           (1 == xferBenchConfig::num_initiator_dev) && (1 == xferBenchConfig::num_target_dev) &&
           (!xferBenchConfig::use_hugepages) && (!xferBenchConfig::reregister_mem) &&
           (!xferBenchConfig::prepared_xfer) && (!xferBenchConfig::use_device_api) &&
           (!xferBenchConfig::storage_enable_direct) && (xferBenchConfig::asio_port < 65535);
}

uint16_t
xferBenchOmnikvWorker::dataPlanePort() {
    // The runtime owns --asio_port; the data plane takes the next one so that
    // parallel benchmark pairs stay apart on both sockets.
    return static_cast<uint16_t>(xferBenchConfig::asio_port + 1);
}

std::vector<std::vector<xferBenchIOV>>
xferBenchOmnikvWorker::allocateMemory(int num_threads) {
    std::vector<std::vector<xferBenchIOV>> iov_lists;
    size_t i, buffer_size, num_devices = 0;

    if (isInitiator()) {
        num_devices = xferBenchConfig::num_initiator_dev;
    } else if (isTarget()) {
        num_devices = xferBenchConfig::num_target_dev;
    }
    buffer_size = xferBenchConfig::total_buffer_size / (num_devices * num_threads);
    buffer_size_ = buffer_size;

    // Same memory as the NIXL worker's DRAM path (page aligned, zeroed, filled
    // with the role's pattern only under --check_consistency), but carved from
    // one allocation: the target's serve window then covers every thread's
    // buffer and a remote descriptor is just an offset into it.
    window_size_ = buffer_size * num_devices * num_threads;
    if ((xferBenchConfig::page_size == 0) ||
        (posix_memalign(&buffer_, xferBenchConfig::page_size, window_size_) != 0) || !buffer_) {
        std::cerr << "Failed to allocate " << window_size_ << " bytes of page-aligned DRAM memory"
                  << std::endl;
        std::exit(EXIT_FAILURE);
    }
    std::memset(buffer_, 0, window_size_);
    if (xferBenchConfig::check_consistency) {
        std::memset(buffer_,
                    isInitiator() ? XFERBENCH_INITIATOR_BUFFER_ELEMENT :
                                    XFERBENCH_TARGET_BUFFER_ELEMENT,
                    window_size_);
    }

    for (int list_idx = 0; list_idx < num_threads; list_idx++) {
        std::vector<xferBenchIOV> iov_list;
        for (i = 0; i < num_devices; i++) {
            const uintptr_t addr = reinterpret_cast<uintptr_t>(buffer_) +
                ((list_idx * num_devices) + i) * buffer_size;
            iov_list.emplace_back(addr, buffer_size, static_cast<int>(i));
        }
        iov_lists.push_back(std::move(iov_list));
    }

    std::cout << "omnikv worker " << name << ": " << (num_devices * num_threads)
              << " DRAM buffer(s) of " << buffer_size << " bytes at " << buffer_ << std::endl;
    return iov_lists;
}

void
xferBenchOmnikvWorker::deallocateMemory(std::vector<std::vector<xferBenchIOV>> &iov_lists) {
    // Runs after the final barrier: nothing is in flight, so the data plane is
    // shut down before the window it serves into goes away.
    tcp_->Stop();
    iov_lists.clear();
    if (buffer_) {
        free(buffer_);
        buffer_ = nullptr;
    }
}

int
xferBenchOmnikvWorker::exchangeMetadata() {
    const std::string host = xferBenchConfig::asio_address;
    const uint16_t port = dataPlanePort();

    // NIXL learns the peer's descriptors from the metadata exchanged here and
    // wires up lazily on the first post. omnikv-transfer's TCP backend does
    // both in one step: the handshake on the data-plane connection carries the
    // agent names, and the target's window is fixed when it starts listening.
    if (isTarget()) {
        omnikv::MemoryRegion window(omnikv::CpuDesc{buffer_, false, 0}, window_size_);
        std::cout << "omnikv worker " << name << ": serving " << window_size_ << " bytes on "
                  << host << ":" << port << std::endl;
        if (tcp_->Serve(host, port, window, name).empty()) {
            std::cerr << "omnikv worker: data plane accept/handshake failed" << std::endl;
            return -1;
        }
    } else {
        std::string peer;
        for (int attempt = 0; peer.empty() && !signaled() && (attempt < 2000); attempt++) {
            peer = tcp_->Connect(host, port, name);
            if (peer.empty()) {
                // Up to 20 s: the runtime's own connect timeout is 25 s.
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            }
        }
        if (peer.empty()) {
            std::cerr << "omnikv worker: data plane connect to " << host << ":" << port
                      << " failed" << std::endl;
            return -1;
        }
    }
    std::cout << "omnikv worker " << name << ": data plane up, peer '" << tcp_->PeerName() << "'"
              << std::endl;
    return 0;
}

std::vector<std::vector<xferBenchIOV>>
xferBenchOmnikvWorker::exchangeIOV(const std::vector<std::vector<xferBenchIOV>> &local_iov_lists,
                                   size_t block_size) {
    (void)block_size;
    std::vector<std::vector<xferBenchIOV>> res;
    int desc_str_sz;

    // Baseline for poll(): the initiator cannot have sent anything belonging to
    // this phase yet, it is still waiting for the descriptors sent below.
    poll_base_ = tcp_->BytesReceived();

    // processBatchSizes() lays the lists out with batch_size * descriptor_depth
    // entries per thread, and the descriptor depth of every non-NIXL worker is
    // --pipeline_depth; one iteration therefore moves a descriptor_depth-th of
    // each thread's list.
    const int depth = xferBenchConfig::pipeline_depth;
    uint64_t bytes = 0;
    for (const auto &iov_list: local_iov_lists) {
        for (const auto &iov: iov_list) {
            bytes += iov.len;
        }
    }
    bytes_per_iter_ = (depth > 0) ? bytes / static_cast<uint64_t>(depth) : 0;

    const uintptr_t window_base = reinterpret_cast<uintptr_t>(buffer_);
    for (const auto &iov_list: local_iov_lists) {
        std::vector<OmnikvRemoteDesc> descs;
        descs.reserve(iov_list.size());

        if (isTarget()) {
            for (const auto &iov: iov_list) {
                const uintptr_t offset = iov.addr - window_base;
                if ((iov.addr < window_base) || (offset > window_size_) ||
                    (iov.len > window_size_ - offset)) {
                    std::cerr << "omnikv worker: transfer descriptor falls outside the served "
                                 "window"
                              << std::endl;
                    std::exit(EXIT_FAILURE);
                }
                descs.push_back({static_cast<uint64_t>(offset),
                                 static_cast<uint64_t>(iov.len),
                                 static_cast<int32_t>(iov.devId),
                                 0});
            }
            // Same rank arithmetic as the NIXL worker: the peer of rank r is
            // r - num_target_dev when r is a target.
            desc_str_sz = static_cast<int>(descs.size() * sizeof(OmnikvRemoteDesc));
            rt->sendInt(&desc_str_sz, rt->getRank() - xferBenchConfig::num_target_dev);
            rt->sendChar(reinterpret_cast<char *>(descs.data()), desc_str_sz,
                         rt->getRank() - xferBenchConfig::num_target_dev);
        } else if (isInitiator()) {
            const int srcrank = rt->getRank() + xferBenchConfig::num_initiator_dev;

            if ((rt->recvInt(&desc_str_sz, srcrank) != 0) || (desc_str_sz < 0) ||
                (desc_str_sz % sizeof(OmnikvRemoteDesc) != 0)) {
                std::cerr << "omnikv worker: failed to receive descriptor list size" << std::endl;
                std::exit(EXIT_FAILURE);
            }

            descs.resize(desc_str_sz / sizeof(OmnikvRemoteDesc));
            if (!descs.empty() &&
                (rt->recvChar(reinterpret_cast<char *>(descs.data()), desc_str_sz, srcrank) !=
                 0)) {
                std::cerr << "omnikv worker: failed to receive descriptor list" << std::endl;
                std::exit(EXIT_FAILURE);
            }

            // Remote addresses are offsets into the target's window.
            std::vector<xferBenchIOV> iovs;
            iovs.reserve(descs.size());
            for (const auto &desc: descs) {
                iovs.emplace_back(static_cast<uintptr_t>(desc.offset),
                                  static_cast<size_t>(desc.len),
                                  static_cast<int>(desc.dev_id));
            }
            res.push_back(std::move(iovs));
        }
    }

    // Ensure all processes have completed the exchange with a barrier/sync
    synchronize();
    return res;
}

// Build the segment list of a slot, the omnikv-transfer counterpart of
// createXferReq. Records the wall-clock time as prepare_duration.
bool
xferBenchOmnikvWorker::prepareSlot(Slot &slot, xferBenchStats &thread_stats) {
    const nixlTime::us_t prep_start = nixlTime::getUs();

    slot.request.clear();
    slot.request.reserve(slot.local_iov.size());
    for (size_t i = 0; i < slot.local_iov.size(); i++) {
        const xferBenchIOV &local = slot.local_iov[i];
        const xferBenchIOV &remote = slot.remote_iov[i];
        if (local.len != remote.len) {
            std::cerr << "omnikv worker: local/remote descriptor " << i << " size mismatch ("
                      << local.len << " vs " << remote.len << ")" << std::endl;
            return false;
        }
        slot.request.push_back(omnikv::Segment{
            omnikv::MemoryRegion(
                omnikv::CpuDesc{reinterpret_cast<void *>(local.addr), false, 0}, local.len),
            omnikv::MemoryRegion(
                omnikv::RemoteDesc{remote.addr, 0, 0, omnikv::RemoteProtocol::kTcp}, remote.len)});
    }

    thread_stats.prepare_duration.add(nixlTime::getUs() - prep_start);
    return true;
}

// Submit the slot's request and record post_duration. Marks the slot
// in-flight; the caller drives completion via the future.
void
xferBenchOmnikvWorker::postSlot(Slot &slot, xferBenchStats &thread_stats) {
    const nixlTime::us_t post_start = nixlTime::getUs();
    slot.future = engine_.Submit(std::span<const omnikv::Segment>(slot.request));
    slot.post_ts = nixlTime::getUs();
    thread_stats.post_duration.add(slot.post_ts - post_start);
    slot.in_flight = true;
}

// Run num_iter transfers through a sliding window of descriptor_depth
// in-flight requests, the same loop as the NIXL worker's execTransferLoop.
// Depth=1 is post, poll until complete, post again.
int
xferBenchOmnikvWorker::execTransferLoop(const std::vector<xferBenchIOV> &local_iov,
                                        const std::vector<xferBenchIOV> &remote_iov,
                                        const int num_iter,
                                        const int descriptor_depth,
                                        xferBenchStats &thread_stats) {
    const int depth = std::min(descriptor_depth, num_iter);

    if ((descriptor_depth <= 0) || (local_iov.size() % descriptor_depth != 0) ||
        (local_iov.size() != remote_iov.size())) {
        std::cerr << "Error: descriptor count (" << local_iov.size()
                  << ") does not match descriptor depth (" << descriptor_depth << ")" << std::endl;
        return -1;
    }
    // Capping concurrency must preserve each request's original descriptor group.
    const size_t entries_per_slot = local_iov.size() / descriptor_depth;
    const bool recreate = xferBenchConfig::recreate_xfer;

    std::vector<Slot> slots(depth);
    for (int s = 0; s < depth; s++) {
        auto lb = local_iov.begin() + s * entries_per_slot;
        auto rb = remote_iov.begin() + s * entries_per_slot;
        slots[s].local_iov.assign(lb, lb + entries_per_slot);
        slots[s].remote_iov.assign(rb, rb + entries_per_slot);
    }

    int issued = 0;
    int completed = 0;

    for (int s = 0; s < depth; s++) {
        if (signaled()) return -1;
        if (!prepareSlot(slots[s], thread_stats)) return -1;
        postSlot(slots[s], thread_stats);
        issued++;
    }

    while (completed < num_iter) {
        if (signaled()) return -1;
        for (int s = 0; s < depth; s++) {
            if (!slots[s].in_flight) {
                continue;
            }

            if (!slots[s].future.Ready()) {
                continue;
            }
            const omnikv::Status status = slots[s].future.Get();
            if (!status.Ok()) {
                std::cerr << "Transfer failed on slot " << s << ": " << status.ToString()
                          << std::endl;
                return -1;
            }

            completed++;
            thread_stats.transfer_duration.add(nixlTime::getUs() - slots[s].post_ts);
            slots[s].in_flight = false;

            if (issued >= num_iter) {
                continue;
            }

            if (recreate && !prepareSlot(slots[s], thread_stats)) return -1;

            postSlot(slots[s], thread_stats);
            issued++;
        }
    }

    return 0;
}

int
xferBenchOmnikvWorker::execTransfer(const std::vector<std::vector<xferBenchIOV>> &local_iovs,
                                    const std::vector<std::vector<xferBenchIOV>> &remote_iovs,
                                    const int num_iter,
                                    const int descriptor_depth,
                                    xferBenchStats &stats) {
    int ret = 0;
    stats.clear();

    xferBenchTimer total_timer;
#pragma omp parallel num_threads(xferBenchConfig::num_threads)
    {
        xferBenchStats thread_stats;
        thread_stats.reserve(num_iter);
        const int tid = omp_get_thread_num();

        const int result =
            execTransferLoop(local_iovs[tid], remote_iovs[tid], num_iter, descriptor_depth,
                             thread_stats);

#pragma omp critical
        {
            if (result != 0) {
                ret = result;
            }
            stats.add(thread_stats);
        }
    }

    const nixlTime::us_t total_duration = total_timer.lap();
    stats.total_duration.add(total_duration);
    return ret;
}

std::variant<xferBenchStats, int>
xferBenchOmnikvWorker::transfer(size_t block_size,
                                const std::vector<std::vector<xferBenchIOV>> &local_iov_lists,
                                const std::vector<std::vector<xferBenchIOV>> &remote_iov_lists) {
    const auto plan = xferBenchConfig::iterationPlan(block_size);
    const int num_iter = plan.num_iter;
    const int skip = plan.warmup_iter;
    // processBatchSizes() lays the descriptor lists out with this depth for
    // every non-NIXL worker.
    const int descriptor_depth = xferBenchConfig::pipeline_depth;
    xferBenchStats stats;

    if (!rt->checkKeepAlive()) { // also refreshes the lease internally.
        std::cerr << "nixlbench: keepalive failed before transfer — aborting" << std::endl;
        return std::variant<xferBenchStats, int>(-1);
    }

    if (skip > 0) {
        if (execTransfer(local_iov_lists, remote_iov_lists, skip, descriptor_depth, stats) < 0) {
            return std::variant<xferBenchStats, int>(-1);
        }
    }

    // Synchronize to ensure all processes have completed the warmup (iter and polling)
    synchronize();

    if (execTransfer(local_iov_lists, remote_iov_lists, num_iter, descriptor_depth, stats) < 0) {
        return std::variant<xferBenchStats, int>(-1);
    }

    synchronize();
    return std::variant<xferBenchStats, int>(stats);
}

void
xferBenchOmnikvWorker::poll(size_t block_size) {
    const auto plan = xferBenchConfig::iterationPlan(block_size);
    const uint64_t workers = xferBenchConfig::workerNum();
    const uint64_t warmup_iter = static_cast<uint64_t>(plan.warmup_iter) * workers;
    const uint64_t total_iter = (static_cast<uint64_t>(plan.warmup_iter) + plan.num_iter) * workers;

    // The NIXL target waits for one completion notification per iteration.
    // omnikv-transfer has no notifications, so the target waits for the payload
    // itself: every iteration lands bytes_per_iter_ bytes in the window.
    const uint64_t warmup_bytes = poll_base_ + (warmup_iter * bytes_per_iter_);
    const uint64_t total_bytes = poll_base_ + (total_iter * bytes_per_iter_);

    /* Ensure warmup is done*/
    while (!signaled() && !tcp_->WaitForBytes(warmup_bytes, 1.0)) {
    }
    synchronize();

    /* Polling for actual iterations*/
    while (!signaled() && !tcp_->WaitForBytes(total_bytes, 1.0)) {
    }
    synchronize();
}

int
xferBenchOmnikvWorker::synchronizeStart() {
    if (IS_PAIRWISE_AND_SG()) {
        std::cout << "Waiting for all processes to start... (expecting " << rt->getSize()
                  << " total: " << xferBenchConfig::num_initiator_dev << " initiators and "
                  << xferBenchConfig::num_target_dev << " targets)" << std::endl;
    } else {
        std::cout << "Waiting for all processes to start... (expecting " << rt->getSize()
                  << " total)" << std::endl;
    }

    if (rt) {
        int ret = rt->barrier("start_barrier");
        if (ret != 0) {
            std::cerr << "Failed to synchronize at start barrier" << std::endl;
            return -1;
        }
        std::cout << "All processes are ready to proceed" << std::endl;
        return 0;
    }
    return -1;
}
