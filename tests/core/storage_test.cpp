#include "omnikv-transfer/core/storage.hh"

#include <gtest/gtest.h>

namespace {

using namespace omnikv;

TEST(StorageKindTest, ToStringIsStable) {
  EXPECT_STREQ(ToString(StorageKind::kCpu), "Cpu");
  EXPECT_STREQ(ToString(StorageKind::kGpu), "Gpu");
  EXPECT_STREQ(ToString(StorageKind::kFile), "File");
  EXPECT_STREQ(ToString(StorageKind::kRemote), "Remote");
}

TEST(StorageLocationTest, EqualityCoversKindAndIndex) {
  EXPECT_EQ((StorageLocation{StorageKind::kGpu, 1}), (StorageLocation{StorageKind::kGpu, 1}));
  EXPECT_NE((StorageLocation{StorageKind::kGpu, 1}), (StorageLocation{StorageKind::kGpu, 2}));
  EXPECT_NE((StorageLocation{StorageKind::kGpu, 1}), (StorageLocation{StorageKind::kCpu, 1}));
}

TEST(StorageTraitsTest, Defaults) {
  StorageTraits traits;
  EXPECT_EQ(traits.latency, LatencyClass::kMicroseconds);
  EXPECT_TRUE(traits.random_write);
  EXPECT_EQ(traits.min_write_granularity, 1u);
  EXPECT_EQ(traits.alignment, 1u);
}

}  // namespace
