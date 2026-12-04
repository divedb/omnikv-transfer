#include "omnikv-transfer/backend/cpu.hh"

#include <gtest/gtest.h>

#include <cstdint>

#include "omnikv-transfer/core/storage.hh"
#include "omnikv-transfer/region/buffer.hh"
#include "omnikv-transfer/region/region.hh"

namespace {

using namespace omnikv;

TEST(CpuRegionProviderTest, LocationAndTraits) {
  CpuRegionProvider provider;
  EXPECT_EQ(provider.Location(), (StorageLocation{StorageKind::kCpu, 0}));
  EXPECT_EQ(provider.Traits().latency, LatencyClass::kNanoseconds);
}

TEST(CpuRegionProviderTest, AllocateHonorsSizeAndAlignment) {
  CpuRegionProvider provider;
  Buffer buffer = provider.Allocate(4096, 512);
  ASSERT_TRUE(buffer);
  EXPECT_EQ(buffer.Size(), 4096u);
  const auto address = reinterpret_cast<std::uintptr_t>(buffer.Region().CpuView()->data());
  EXPECT_EQ(address % 512, 0u);
}

TEST(CpuRegionProviderTest, RejectsInvalidRequests) {
  CpuRegionProvider provider;
  EXPECT_FALSE(provider.Allocate(0));      // empty
  EXPECT_FALSE(provider.Allocate(16, 3));  // alignment is not a power of two
  EXPECT_FALSE(provider.Allocate(16, 4));  // alignment is below sizeof(void*)
}

}  // namespace
