#include <chrono>
#include <cstring>
#include <thread>

#include <gtest/gtest.h>

#include "omnikv-transfer/backend/cpu.hh"
#include "omnikv-transfer/backend/tcp.hh"

namespace {

using namespace omnikv;

constexpr std::uint16_t kPort = 45699;  // single-machine test; retry-friendly

TEST(TcpTransportTest, PushesBytesIntoTheRemoteWindow) {
  CpuRegionProvider cpu;

  // Target side: engine (unused paths) + transport serving a window.
  TransferEngine target_engine(cpu);
  TcpTransport target(target_engine);
  Buffer window = cpu.Allocate(8192);
  ASSERT_TRUE(window);
  std::memset(window.Region().CpuView()->data(), 0, 8192);

  // Initiator side: engine with the CPU path + TCP send path.
  TransferEngine init_engine(cpu);
  RegisterCpuPaths(init_engine);
  TcpTransport initiator(init_engine);
  Buffer src = cpu.Allocate(4096);
  ASSERT_TRUE(src);
  std::memset(src.Region().CpuView()->data(), 0xA5, 4096);

  std::thread server([&] { target.Serve("127.0.0.1", kPort, window.Region(), "target"); });

  std::string peer;
  for (int i = 0; i < 200 && peer.empty(); ++i) {
    peer = initiator.Connect("127.0.0.1", kPort, "initiator");
    if (peer.empty()) std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  ASSERT_EQ(peer, "target");
  server.join();
  EXPECT_EQ(target.PeerName(), "initiator");

  // WRITE 4096 bytes to window offset 4096 via the (Cpu -> Remote[kTcp]) path.
  MemoryRegion dst(RemoteDesc{4096, /*key=*/0, /*endpoint=*/0, RemoteProtocol::kTcp}, 4096);
  Segment segment{src.Region(), dst};
  TransferFuture future = init_engine.Submit(std::span<const Segment>(&segment, 1));
  ASSERT_TRUE(future.Get().Ok());

  ASSERT_TRUE(target.WaitForBytes(4096, 10.0));
  EXPECT_EQ(target.BytesReceived(), 4096u);
  EXPECT_EQ(std::memcmp(src.Region().CpuView()->data(),
                        window.Region().CpuView()->data() + 4096, 4096),
            0);
  EXPECT_TRUE(target.ServeClean());

  initiator.Stop();
  target.Stop();
}

}  // namespace
