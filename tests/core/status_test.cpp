#include "omnikv-transfer/core/status.hh"

#include <gtest/gtest.h>

namespace {

using namespace omnikv;

TEST(StatusTest, DefaultIsOk) {
  Status status;
  EXPECT_TRUE(status.Ok());
  EXPECT_EQ(status.Code(), StatusCode::kOk);
  EXPECT_TRUE(status.Message().empty());
  EXPECT_EQ(status.ToString(), "Ok");
}

TEST(StatusTest, ErrorCarriesCodeAndMessage) {
  Status status = Status::Error(StatusCode::kIoError, "pread failed");
  EXPECT_FALSE(status.Ok());
  EXPECT_EQ(status.Code(), StatusCode::kIoError);
  EXPECT_EQ(status.Message(), "pread failed");
  EXPECT_EQ(status.ToString(), "IoError: pread failed");
}

TEST(StatusTest, ErrorWithoutMessageOmitsSuffix) {
  Status status = Status::Error(StatusCode::kUnsupported, "");
  EXPECT_EQ(status.ToString(), "Unsupported");
}

}  // namespace
