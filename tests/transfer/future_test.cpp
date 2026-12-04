#include "omnikv-transfer/transfer/future.hh"

#include <gtest/gtest.h>

#include "omnikv-transfer/core/status.hh"

namespace {

using namespace omnikv;

TEST(TransferFutureTest, EmptyFutureIsCompleteAndInvalid) {
  TransferFuture future;
  EXPECT_TRUE(future.Ready());
  EXPECT_EQ(future.Get().Code(), StatusCode::kInvalid);
}

TEST(TransferFutureTest, ImmediateFutureReportsItsStatus) {
  TransferFuture future(Status::Error(StatusCode::kIoError, "boom"));
  EXPECT_TRUE(future.Ready());
  Status status = future.Get();
  EXPECT_FALSE(status.Ok());
  EXPECT_EQ(status.Code(), StatusCode::kIoError);
  EXPECT_EQ(status.Message(), "boom");
}

TEST(TransferFutureTest, ImmediateOkFuture) {
  TransferFuture future{Status()};
  EXPECT_TRUE(future.Ready());
  EXPECT_TRUE(future.Get().Ok());
}

TEST(TransferFutureTest, CopiesShareOutcome) {
  TransferFuture original(Status::Error(StatusCode::kUnsupported, "no route"));
  TransferFuture copy = original;  // futures are copyable
  EXPECT_EQ(copy.Get().Code(), StatusCode::kUnsupported);
  EXPECT_EQ(original.Get().Code(), StatusCode::kUnsupported);
}

}  // namespace
