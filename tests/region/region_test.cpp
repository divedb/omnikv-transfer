#include "omnikv-transfer/region/region.hh"

#include <gtest/gtest.h>

#include <type_traits>

#include "omnikv-transfer/core/storage.hh"

namespace {

using namespace omnikv;

TEST(RegionTest, CpuRegionBasics) {
  std::byte buf[64];
  MemoryRegion region(CpuDesc{buf, false, 0}, sizeof buf);
  EXPECT_EQ(region.Place(), (StorageLocation{StorageKind::kCpu, 0}));
  EXPECT_EQ(region.Size(), 64u);
  ASSERT_TRUE(region.CpuView().has_value());
  EXPECT_EQ(region.CpuView()->data(), buf);

  MemoryRegion block = region.Slice(16, 16);
  EXPECT_EQ(block.Size(), 16u);
  EXPECT_EQ(block.CpuView()->data(), buf + 16);

  EXPECT_NE(region.IfDesc<CpuDesc>(), nullptr);
  EXPECT_EQ(region.IfDesc<FileDesc>(), nullptr);
}

TEST(RegionTest, GpuRegionHasNoHostView) {
  MemoryRegion region(GpuDesc{nullptr, 1}, 1 << 20);
  EXPECT_EQ(region.Place(), (StorageLocation{StorageKind::kGpu, 1}));
  EXPECT_FALSE(region.CpuView().has_value());
}

TEST(RegionTest, FileRegionSliceAdvancesOffset) {
  MemoryRegion region(FileDesc{3, 4096, FileAccess::kUsrbio}, 512);
  FileDesc got{};
  region.Slice(128, 64).Visit([&](const auto& d) {
    if constexpr (std::is_same_v<std::decay_t<decltype(d)>, FileDesc>) got = d;
  });
  EXPECT_EQ(got.offset, 4096u + 128);
}

TEST(RegionTest, RemoteRegionBasics) {
  MemoryRegion region(RemoteDesc{0x1000, 42, 7, RemoteProtocol::kS3}, 1024);
  EXPECT_EQ(region.Place(), (StorageLocation{StorageKind::kRemote, 7}));
  EXPECT_FALSE(region.CpuView().has_value());
}

}  // namespace
