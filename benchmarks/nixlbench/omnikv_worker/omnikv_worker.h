/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 omnikv-transfer contributors.
 * SPDX-License-Identifier: Apache-2.0
 *
 * Part of the omnikv-transfer NIXLBench integration
 * (omnikv-transfer/benchmarks/nixlbench); licensed like the NIXLBench tree it
 * is applied to.
 */

#ifndef NIXL_BENCHMARK_NIXLBENCH_SRC_WORKER_OMNIKV_OMNIKV_WORKER_H
#define NIXL_BENCHMARK_NIXLBENCH_SRC_WORKER_OMNIKV_OMNIKV_WORKER_H

#include "config.h"
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <variant>
#include <vector>

#include <nixl_types.h>

#include "utils/utils.h"
#include "worker/worker.h"

#include "omnikv-transfer/backend/cpu.hh"
#include "omnikv-transfer/backend/tcp.hh"
#include "omnikv-transfer/region/region.hh"
#include "omnikv-transfer/transfer/engine.hh"
#include "omnikv-transfer/transfer/future.hh"

/// NIXLBench worker for omnikv-transfer (TCP backend, DRAM to DRAM WRITE).
///
/// It plays the role xferBenchNixlWorker plays for NIXL, so the benchmark loop,
/// timers and reporting in main.cpp / utils.cpp are shared verbatim by both
/// engines. The mapping onto omnikv-transfer is one to one:
///
///   createXferReq  -> a Slot's segment list (built once, rebuilt per
///                     iteration only with --recreate_xfer)
///   postXferReq    -> TransferEngine::Submit()
///   getXferStatus  -> TransferFuture::Ready(), polled like NIXL polls
///   getNotifs      -> none: the target counts the payload bytes that landed
///                     in its window instead of completion notifications
///
/// The data plane is a TCP connection separate from the runtime's control
/// socket. During exchangeMetadata() the target listens on
/// --asio_address : (--asio_port + 1) and the initiator connects to it.
class xferBenchOmnikvWorker: public xferBenchWorker {
private:
    /// One request slot, the analog of a nixlXferReqH: the segment list of
    /// its latest post plus the future that completes it.
    struct Slot {
        std::vector<xferBenchIOV> local_iov;
        std::vector<xferBenchIOV> remote_iov;
        std::vector<omnikv::Segment> request;
        omnikv::TransferFuture future;
        bool in_flight = false;
        nixlTime::us_t post_ts = 0;
    };

    // Declaration order is destruction order: the transport closes the
    // connection first, then the engine drains and joins its worker thread
    // (which runs the path the transport registered), then the provider goes.
    omnikv::CpuRegionProvider cpu_;
    omnikv::TransferEngine engine_;
    std::unique_ptr<omnikv::TcpTransport> tcp_;

    void *buffer_ = nullptr;       ///< One contiguous allocation, carved per thread/device.
    size_t buffer_size_ = 0;       ///< Bytes per device buffer.
    size_t window_size_ = 0;       ///< Bytes allocated in buffer_ (the target's serve window).
    uint64_t poll_base_ = 0;       ///< Bytes served before the current phase began.
    uint64_t bytes_per_iter_ = 0;  ///< Payload of one benchmark iteration (target side).

    static bool
    configSupported();
    static uint16_t
    dataPlanePort();
    static bool
    prepareSlot(Slot &slot, xferBenchStats &thread_stats);
    void
    postSlot(Slot &slot, xferBenchStats &thread_stats);
    int
    execTransferLoop(const std::vector<xferBenchIOV> &local_iov,
                     const std::vector<xferBenchIOV> &remote_iov,
                     const int num_iter,
                     const int descriptor_depth,
                     xferBenchStats &thread_stats);
    int
    execTransfer(const std::vector<std::vector<xferBenchIOV>> &local_iovs,
                 const std::vector<std::vector<xferBenchIOV>> &remote_iovs,
                 const int num_iter,
                 const int descriptor_depth,
                 xferBenchStats &stats);

public:
    xferBenchOmnikvWorker();
    ~xferBenchOmnikvWorker() override = default;

    // Memory management
    std::vector<std::vector<xferBenchIOV>> allocateMemory(int num_threads) override;
    void deallocateMemory(std::vector<std::vector<xferBenchIOV>> &iov_lists) override;

    // Communication and synchronization
    int exchangeMetadata() override;
    std::vector<std::vector<xferBenchIOV>>
    exchangeIOV(const std::vector<std::vector<xferBenchIOV>> &local_iov_lists,
                size_t block_size) override;
    void
    poll(size_t block_size) override;
    int
    synchronizeStart() override;

    // Data operations
    std::variant<xferBenchStats, int>
    transfer(size_t block_size,
             const std::vector<std::vector<xferBenchIOV>> &local_iov_lists,
             const std::vector<std::vector<xferBenchIOV>> &remote_iov_lists) override;
};

#endif // NIXL_BENCHMARK_NIXLBENCH_SRC_WORKER_OMNIKV_OMNIKV_WORKER_H
