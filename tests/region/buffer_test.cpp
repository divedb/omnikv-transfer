#include "omnikv-transfer/region/buffer.hh"

#include <gtest/gtest.h>

#include <cstdlib>

#include "omnikv-transfer/region/region.hh"

namespace {

using namespace omnikv;

/// Raw host memory for Buffer tests, freed automatically.
struct RawMemory {
  void* data = nullptr;

  explicit RawMemory(std::size_t size) : data(std::malloc(size)) {}
  ~RawMemory() { std::free(data); }
  RawMemory(const RawMemory&) = delete;
  RawMemory& operator=(const RawMemory&) = delete;
};

TEST(BufferTest, EmptyByDefault) {
  Buffer buffer;
  EXPECT_FALSE(buffer);
  EXPECT_EQ(buffer.Size(), 0u);
}

TEST(BufferTest, ReleasesOnceOnDestruction) {
  RawMemory memory(64);
  ASSERT_NE(memory.data, nullptr);
  int released = 0;
  {
    MemoryRegion region(CpuDesc{memory.data, false, 0}, 64);
    Buffer buffer(region, [&released](const MemoryRegion&) { ++released; });
    EXPECT_TRUE(buffer);
    EXPECT_EQ(buffer.Size(), 64u);
    EXPECT_EQ(buffer.Region().CpuView()->data(), memory.data);
  }
  EXPECT_EQ(released, 1);
}

TEST(BufferTest, MoveTransfersOwnership) {
  RawMemory memory(64);
  ASSERT_NE(memory.data, nullptr);
  int released = 0;
  MemoryRegion region(CpuDesc{memory.data, false, 0}, 64);
  Buffer moved(std::move(region), [&released](const MemoryRegion&) { ++released; });
  Buffer target = std::move(moved);
  EXPECT_FALSE(moved);
  EXPECT_TRUE(target);
  EXPECT_EQ(target.Region().CpuView()->data(), memory.data);

  target.Reset();
  EXPECT_FALSE(target);
  EXPECT_EQ(released, 1);
  target.Reset();  // idempotent: no double release
  EXPECT_EQ(released, 1);
}

}  // namespace
