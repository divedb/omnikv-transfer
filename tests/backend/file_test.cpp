#include "omnikv-transfer/backend/file.hh"

#include <gtest/gtest.h>
#include <unistd.h>

#include <cstring>

#include "omnikv-transfer/region/region.hh"
#include "test_util.hh"

namespace {

using namespace omnikv;

class FileHandleTest : public ::testing::Test {
 protected:
  omnikv::testing::ScratchFiles scratch_;
};

TEST_F(FileHandleTest, OpenCreatesWritableFile) {
  FileHandle handle = FileHandle::Open(scratch_.New(), true);
  ASSERT_TRUE(handle);
  const char payload[] = "omnikv";
  EXPECT_EQ(::pwrite(handle.Fd(), payload, sizeof payload, 0),
            static_cast<ssize_t>(sizeof payload));
}

TEST_F(FileHandleTest, OpenMissingReadOnlyFileFails) {
  FileHandle handle = FileHandle::Open("/nonexistent/omnikv-no-such-file", false);
  EXPECT_FALSE(handle);
}

TEST_F(FileHandleTest, RegionCarriesDescriptorAndOffset) {
  FileHandle handle = FileHandle::Open(scratch_.New(), true);
  ASSERT_TRUE(handle);
  MemoryRegion region = handle.Region(128, 64);
  const FileDesc* desc = region.IfDesc<FileDesc>();
  ASSERT_NE(desc, nullptr);
  EXPECT_EQ(desc->fd, handle.Fd());
  EXPECT_EQ(desc->offset, 128u);
  EXPECT_EQ(region.Size(), 64u);
  EXPECT_EQ(region.Slice(8, 16).IfDesc<FileDesc>()->offset, 136u);
}

TEST_F(FileHandleTest, RegionOffsetsAddressRealBytes) {
  FileHandle handle = FileHandle::Open(scratch_.New(), true);
  ASSERT_TRUE(handle);
  const char payload[] = "omnikv";
  const off_t offset = 4096;
  ASSERT_EQ(::pwrite(handle.Fd(), payload, sizeof payload, offset),
            static_cast<ssize_t>(sizeof payload));

  MemoryRegion region = handle.Region(offset, sizeof payload);
  char buffer[sizeof payload] = {};
  ASSERT_EQ(::pread(handle.Fd(), buffer, sizeof payload, region.IfDesc<FileDesc>()->offset),
            static_cast<ssize_t>(sizeof payload));
  EXPECT_STREQ(buffer, "omnikv");
}

TEST_F(FileHandleTest, MoveTransfersOwnership) {
  FileHandle handle = FileHandle::Open(scratch_.New(), true);
  ASSERT_TRUE(handle);
  const int fd = handle.Fd();
  FileHandle moved = std::move(handle);
  EXPECT_EQ(handle.Fd(), -1);
  EXPECT_EQ(moved.Fd(), fd);
  moved.Reset();
  EXPECT_FALSE(moved);
  EXPECT_EQ(moved.Fd(), -1);
}

}  // namespace
