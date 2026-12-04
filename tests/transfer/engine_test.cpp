#include "omnikv-transfer/transfer/engine.hh"

#include <gtest/gtest.h>

#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "omnikv-transfer/backend/cpu.hh"
#include "omnikv-transfer/backend/file.hh"
#include "omnikv-transfer/core/status.hh"
#include "omnikv-transfer/region/region.hh"
#include "test_util.hh"

namespace {

using namespace omnikv;

constexpr std::size_t kN = 64 * 1024;  // 64 KiB, 16 chunks with a 4 KiB bounce

class TransferEngineTest : public ::testing::Test {
 protected:
  void SetUp() override {
    RegisterCpuPaths(engine_);
    RegisterFilePaths(engine_);
    a_ = cpu_.Allocate(kN);
    b_ = cpu_.Allocate(kN);
    ASSERT_TRUE(a_ && b_);
    std::memset(a_.Region().CpuView()->data(), 0xAB, kN);
    std::memset(b_.Region().CpuView()->data(), 0, kN);
  }

  /// Writes a_ into a fresh scratch file and returns the handle.
  FileHandle WriteScratch() {
    FileHandle handle = FileHandle::Open(scratch_.New(), true);
    EXPECT_TRUE(handle);
    Segment segment{a_.Region(), handle.Region(0, kN)};
    EXPECT_TRUE(engine_.Submit(std::span<const Segment>(&segment, 1)).Get().Ok());
    return handle;
  }

  /// Reads [0, kN) of `handle` back into a fresh CPU buffer.
  Buffer ReadScratch(FileHandle& handle) {
    Buffer out = cpu_.Allocate(kN);
    EXPECT_TRUE(out);
    Segment segment{handle.Region(0, kN), out.Region()};
    EXPECT_TRUE(engine_.Submit(std::span<const Segment>(&segment, 1)).Get().Ok());
    return out;
  }

  CpuRegionProvider cpu_;
  TransferEngine engine_{cpu_};
  Buffer a_, b_;
  omnikv::testing::ScratchFiles scratch_;
};

TEST_F(TransferEngineTest, DirectCpuToCpuMemcpy) {
  Segment segment{a_.Region(), b_.Region()};
  EXPECT_TRUE(engine_.Submit(std::span<const Segment>(&segment, 1)).Get().Ok());
  EXPECT_EQ(std::memcmp(a_.Region().CpuView()->data(), b_.Region().CpuView()->data(), kN), 0);
}

TEST_F(TransferEngineTest, FileRoundTripThroughDirectPaths) {
  FileHandle handle = WriteScratch();
  ASSERT_TRUE(handle);
  Buffer back = ReadScratch(handle);
  ASSERT_TRUE(back);
  EXPECT_EQ(std::memcmp(a_.Region().CpuView()->data(), back.Region().CpuView()->data(), kN), 0);
}

TEST_F(TransferEngineTest, PivotFileToFileViaCpuBounce) {
  FileHandle src = WriteScratch();
  ASSERT_TRUE(src);
  FileHandle dst = FileHandle::Open(scratch_.New(), true);
  ASSERT_TRUE(dst);

  // No direct (File, File) path is registered: routes File -> Cpu -> File.
  // The 4 KiB bounce forces the chunked loop (16 chunks for 64 KiB).
  TransferEngine pivot_engine(cpu_, 4096);
  RegisterCpuPaths(pivot_engine);
  RegisterFilePaths(pivot_engine);
  Segment segment{src.Region(0, kN), dst.Region(0, kN)};
  EXPECT_TRUE(pivot_engine.Submit(std::span<const Segment>(&segment, 1)).Get().Ok());

  Buffer back = ReadScratch(dst);
  ASSERT_TRUE(back);
  EXPECT_EQ(std::memcmp(a_.Region().CpuView()->data(), back.Region().CpuView()->data(), kN), 0);
}

TEST_F(TransferEngineTest, BatchSubmit) {
  Segment batch[2] = {{a_.Region().Slice(0, 512), b_.Region().Slice(1024, 512)},
                      {a_.Region().Slice(512, 256), b_.Region().Slice(2048, 256)}};
  EXPECT_TRUE(engine_.Submit(batch).Get().Ok());
  EXPECT_EQ(std::memcmp(a_.Region().CpuView()->data(), b_.Region().CpuView()->data() + 1024, 512),
            0);
  EXPECT_EQ(
      std::memcmp(a_.Region().CpuView()->data() + 512, b_.Region().CpuView()->data() + 2048, 256),
      0);
}

TEST_F(TransferEngineTest, SubmitValidation) {
  EXPECT_EQ(engine_.Submit({}).Get().Code(), StatusCode::kInvalid);
  Segment mismatch{a_.Region().Slice(0, 128), b_.Region().Slice(0, 256)};
  EXPECT_EQ(engine_.Submit(std::span<const Segment>(&mismatch, 1)).Get().Code(),
            StatusCode::kInvalid);
  MemoryRegion remote(RemoteDesc{1, 2, 0, RemoteProtocol::kRdma}, 16);
  Segment noroute{remote, b_.Region().Slice(0, 16)};
  Status status = engine_.Submit(std::span<const Segment>(&noroute, 1)).Get();
  EXPECT_EQ(status.Code(), StatusCode::kUnsupported);
  EXPECT_NE(status.ToString().find("no route"), std::string::npos);
}

TEST_F(TransferEngineTest, ManyBatchesInFlightBeforeGet) {
  FileHandle src = WriteScratch();
  ASSERT_TRUE(src);
  FileHandle dst = FileHandle::Open(scratch_.New(), true);
  ASSERT_TRUE(dst);
  TransferEngine pivot_engine(cpu_, 4096);
  RegisterCpuPaths(pivot_engine);
  RegisterFilePaths(pivot_engine);

  std::vector<TransferFuture> futures;
  for (int i = 0; i < 16; ++i) {
    Segment segment{src.Region(i * 4096, 4096), dst.Region(i * 4096, 4096)};
    futures.push_back(pivot_engine.Submit(std::span<const Segment>(&segment, 1)));
  }
  for (auto& future : futures) EXPECT_TRUE(future.Get().Ok());
  EXPECT_TRUE(futures.back().Ready());

  Buffer back = ReadScratch(dst);
  ASSERT_TRUE(back);
  EXPECT_EQ(std::memcmp(a_.Region().CpuView()->data(), back.Region().CpuView()->data(), kN), 0);
}

TEST_F(TransferEngineTest, ConcurrentSubmitFromMultipleThreads) {
  std::vector<TransferFuture> futures;
  std::mutex futures_mu;
  std::vector<std::thread> threads;
  for (int t = 0; t < 2; ++t) {
    threads.emplace_back([&, t]() {
      for (int i = 0; i < 8; ++i) {
        Segment segment{a_.Region().Slice(0, 1024), b_.Region().Slice(t * 4096, 1024)};
        auto future = engine_.Submit(std::span<const Segment>(&segment, 1));
        std::lock_guard<std::mutex> lock(futures_mu);
        futures.push_back(std::move(future));
      }
    });
  }
  for (auto& thread : threads) thread.join();
  ASSERT_EQ(futures.size(), 16u);
  for (auto& future : futures) EXPECT_TRUE(future.Get().Ok());
  EXPECT_EQ(std::memcmp(a_.Region().CpuView()->data(), b_.Region().CpuView()->data(), 1024), 0);
}

TEST_F(TransferEngineTest, DestructorDrainsInFlightBatches) {
  const std::string path = scratch_.New();
  {
    FileHandle handle = FileHandle::Open(path, true);
    ASSERT_TRUE(handle);
    TransferEngine draining_engine(cpu_, 4096);
    RegisterCpuPaths(draining_engine);
    RegisterFilePaths(draining_engine);
    Segment segment{a_.Region(), handle.Region(0, kN)};
    TransferFuture future = draining_engine.Submit(std::span<const Segment>(&segment, 1));
    (void)future;  // deliberately not waited on
  }  // draining_engine is destroyed first, then handle closes
  FileHandle handle = FileHandle::Open(path, false);
  ASSERT_TRUE(handle);
  Buffer back = ReadScratch(handle);
  ASSERT_TRUE(back);
  EXPECT_EQ(std::memcmp(a_.Region().CpuView()->data(), back.Region().CpuView()->data(), kN), 0);
}

}  // namespace
