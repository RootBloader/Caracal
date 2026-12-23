/**
 * @file tests/unit/test_pipes.cpp
 * @brief Tests WinPipe's overlapped reads and writes against a real named pipe.
 *
 * A read can finish in the moment between its wait timing out and the cancel
 * landing. Its bytes have left the pipe by then, so a receive that reports a
 * timeout there loses them for good. The stress test reads with a zero timeout
 * while a writer trickles in numbered messages, which puts a read in that
 * moment thousands of times, and then checks that no byte went missing.
 */

#include "src/platform/windows/ipc/pipes.h"

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <format>
#include <gtest/gtest.h>
#include <memory>
#include <random>
#include <string>
#include <thread>
#include <vector>

using namespace std::chrono_literals;
using platf::dxgi::PipeResult;
using platf::dxgi::WinPipe;

namespace {

  struct PipePair {
    std::unique_ptr<WinPipe> server;
    std::unique_ptr<WinPipe> client;
  };

  /**
   * @brief A connected byte-mode overlapped pair, like the host's control pipes.
   *
   * Built directly rather than through NamedPipeFactory, whose security
   * descriptor expects the host's SYSTEM token.
   */
  PipePair make_pipe_pair() {
    static std::atomic<int> counter {0};
    const auto name = std::format(L"\\\\.\\pipe\\caracal-test-pipes-{}-{}", GetCurrentProcessId(), counter++);
    winrt::file_handle server {CreateNamedPipeW(
      name.c_str(),
      PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED | FILE_FLAG_FIRST_PIPE_INSTANCE,
      PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS,
      1,
      65536,
      65536,
      0,
      nullptr
    )};
    winrt::file_handle client {CreateFileW(name.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, FILE_FLAG_OVERLAPPED, nullptr)};
    PipePair pair {
      std::make_unique<WinPipe>(std::move(server), true),
      std::make_unique<WinPipe>(std::move(client), false)
    };
    pair.server->wait_for_client_connection(1000);
    return pair;
  }

  std::vector<uint8_t> bytes_of(const std::string &text) {
    return {text.begin(), text.end()};
  }

  TEST(WinPipeTest, ReceiveTimesOutWhenNothingWasSent) {
    auto pipes = make_pipe_pair();
    ASSERT_TRUE(pipes.server->is_connected());
    ASSERT_TRUE(pipes.client->is_connected());

    std::array<uint8_t, 64> buffer {};
    size_t read = 99;
    EXPECT_EQ(pipes.client->receive(buffer, read, 20), PipeResult::Timeout);
    EXPECT_EQ(read, 0u);
    EXPECT_EQ(pipes.client->receive(buffer, read, 0), PipeResult::Timeout);
    EXPECT_EQ(read, 0u);
  }

  TEST(WinPipeTest, ReceiveReturnsWhatWasSentInEachDirection) {
    auto pipes = make_pipe_pair();
    std::array<uint8_t, 64> buffer {};
    size_t read = 0;

    ASSERT_TRUE(pipes.server->send(bytes_of("apply"), 1000));
    ASSERT_EQ(pipes.client->receive(buffer, read, 1000), PipeResult::Success);
    EXPECT_EQ(std::string(buffer.begin(), buffer.begin() + read), "apply");

    ASSERT_TRUE(pipes.client->send(bytes_of("result"), 1000));
    ASSERT_EQ(pipes.server->receive(buffer, read, 1000), PipeResult::Success);
    EXPECT_EQ(std::string(buffer.begin(), buffer.begin() + read), "result");
  }

  TEST(WinPipeTest, ReceiveThatFinishesAsItsWaitTimesOutKeepsItsBytes) {
    constexpr uint32_t kMessages = 50000;
    auto pipes = make_pipe_pair();
    ASSERT_TRUE(pipes.server->is_connected());

    std::atomic<bool> writer_failed {false};
    std::atomic<bool> writer_done {false};
    std::jthread writer([&] {
      std::mt19937 rng {12345};
      std::uniform_int_distribution<int> pause_us {0, 20};
      for (uint32_t i = 0; i < kMessages; ++i) {
        const std::array<uint8_t, 4> message {
          static_cast<uint8_t>(i),
          static_cast<uint8_t>(i >> 8),
          static_cast<uint8_t>(i >> 16),
          static_cast<uint8_t>(i >> 24)
        };
        if (!pipes.server->send(message, 1000)) {
          writer_failed = true;
          return;
        }
        // Spin rather than sleep: a sleep is a whole scheduler tick, and the
        // reader would then find every message already waiting instead of
        // arriving while its read is outstanding.
        const auto until = std::chrono::steady_clock::now() + std::chrono::microseconds(pause_us(rng));
        while (std::chrono::steady_clock::now() < until) {
        }
      }
      writer_done = true;
    });

    std::vector<uint8_t> received;
    received.reserve(kMessages * 4);
    std::array<uint8_t, 65536> buffer {};
    const auto deadline = std::chrono::steady_clock::now() + 20s;
    while (received.size() < kMessages * 4 && std::chrono::steady_clock::now() < deadline) {
      // Once everything is written, a quiet 200 ms means lost bytes, not late ones.
      const bool drained = writer_done.load();
      size_t read = 0;
      const auto result = pipes.client->receive(buffer, read, drained ? 200 : 0);
      if (result == PipeResult::Success) {
        received.insert(received.end(), buffer.begin(), buffer.begin() + read);
      } else if (result == PipeResult::Timeout) {
        if (drained) {
          break;
        }
      } else {
        FAIL() << "receive failed with result " << static_cast<int>(result);
      }
    }
    writer.join();
    ASSERT_FALSE(writer_failed);

    // Report the first gap, which says how much was lost and where.
    for (uint32_t i = 0; i < received.size() / 4; ++i) {
      const uint32_t value = received[i * 4] | (received[i * 4 + 1] << 8) |
                             (received[i * 4 + 2] << 16) | (static_cast<uint32_t>(received[i * 4 + 3]) << 24);
      ASSERT_EQ(value, i) << "message " << i << " is missing; " << (kMessages * 4 - received.size())
                          << " of " << (kMessages * 4) << " bytes never arrived";
    }
    EXPECT_EQ(received.size(), kMessages * 4u);
  }

}  // namespace
