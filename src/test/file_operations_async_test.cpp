/*
 * SPDX-License-Identifier: Apache-2.0
 * Copyright (C) 2025 Raspberry Pi Ltd
 */

#include <catch2/catch_test_macros.hpp>
#include "file_operations.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <functional>
#include <string>
#include <thread>
#include <vector>

#include <unistd.h>

using rpi_imager::FileError;
using rpi_imager::FileOperations;

namespace {

std::string nextTempPath() {
    static std::atomic<int> counter{0};
    std::filesystem::path dir = std::filesystem::temp_directory_path();
    std::string name = "m5stack_imager_file_ops_test_" + std::to_string(getpid()) + "_" +
                       std::to_string(counter.fetch_add(1)) + ".img";
    return (dir / name).string();
}

std::vector<std::uint8_t> makePattern(std::size_t size, std::uint8_t seed) {
    std::vector<std::uint8_t> data(size);
    for (std::size_t i = 0; i < size; ++i) {
        data[i] = static_cast<std::uint8_t>(seed + i * 13);
    }
    return data;
}

bool createZeroFile(const std::string &path, std::size_t size) {
    std::error_code ec;
    std::filesystem::remove(path, ec);
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    if (!out) {
        return false;
    }
    std::vector<char> zeros(std::min<std::size_t>(size, 1024 * 1024), 0);
    std::size_t remaining = size;
    while (remaining > 0) {
        std::size_t chunk = std::min<std::size_t>(remaining, zeros.size());
        out.write(zeros.data(), static_cast<std::streamsize>(chunk));
        if (!out) {
            return false;
        }
        remaining -= chunk;
    }
    return out.good();
}

std::vector<std::uint8_t> readBack(const std::string &path, std::size_t offset, std::size_t size) {
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        return {};
    }
    in.seekg(static_cast<std::streamoff>(offset));
    std::vector<std::uint8_t> data(size);
    in.read(reinterpret_cast<char *>(data.data()), static_cast<std::streamsize>(size));
    data.resize(static_cast<std::size_t>(in.gcount()));
    return data;
}

struct ScratchFile {
    std::string path;

    explicit ScratchFile(std::size_t size)
        : path(nextTempPath()) {
        bool ok = createZeroFile(path, size);
        created = ok;
    }

    ~ScratchFile() {
        std::error_code ec;
        std::filesystem::remove(path, ec);
    }

    bool ok() const { return created; }

private:
    bool created = false;
};

bool matchesBytes(const std::string &path, std::size_t offset,
                  const std::vector<std::uint8_t> &expected) {
    return readBack(path, offset, expected.size()) == expected;
}

bool waitUntil(const std::function<bool()> &predicate, std::chrono::milliseconds timeout) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (!predicate() && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return predicate();
}

} // namespace

TEST_CASE("Linux async polling reaps completions only on the submitting thread", "[file_ops][async]") {
    constexpr int kDepth = 4;
    constexpr std::size_t kChunk = 64 * 1024;

    std::vector<std::vector<std::uint8_t>> buffers;
    std::atomic<int> returned{0};
    ScratchFile file(kDepth * kChunk);
    REQUIRE(file.ok());

    auto ops = FileOperations::Create();
    if (!ops->IsAsyncIOSupported()) {
        SKIP("async I/O is not available in this build");
    }
    REQUIRE(ops->OpenDevice(file.path) == FileError::kSuccess);
    REQUIRE(ops->SetAsyncQueueDepth(kDepth));

    for (int i = 0; i < kDepth; ++i) {
        buffers.push_back(makePattern(kChunk, static_cast<std::uint8_t>(0x20 + i)));
        REQUIRE(ops->AsyncWriteSequential(
                    buffers.back().data(), kChunk,
                    [&returned](FileError, std::size_t) { returned.fetch_add(1); }) ==
                FileError::kSuccess);
    }

    const int inFlight = ops->GetPendingWriteCount();
    REQUIRE(inFlight > 0);

    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    std::thread([&ops]() { ops->PollAsyncCompletions(); }).join();
    CHECK(ops->GetPendingWriteCount() == inFlight);

    const bool reaped = waitUntil(
        [&ops]() {
            ops->PollAsyncCompletions();
            return ops->GetPendingWriteCount() == 0;
        },
        std::chrono::seconds(5));
    CHECK(reaped);
    CHECK(ops->GetPendingWriteCount() == 0);
    CHECK(returned.load() == kDepth);

    REQUIRE(ops->WaitForPendingWrites() == FileError::kSuccess);
    REQUIRE(ops->Close() == FileError::kSuccess);

    for (int i = 0; i < kDepth; ++i) {
        INFO("chunk " << i);
        CHECK(matchesBytes(file.path, static_cast<std::size_t>(i) * kChunk, buffers[i]));
    }
}

TEST_CASE("Async slot pool with slots equal to queue depth completes", "[file_ops][async]") {
    constexpr int kSlots = 4;
    constexpr int kChunks = 16;
    constexpr std::size_t kChunk = 64 * 1024;

    std::vector<std::vector<std::uint8_t>> buffers;
    std::atomic<int> freeSlots{kSlots};
    std::atomic<int> returned{0};
    ScratchFile file(kChunks * kChunk);
    REQUIRE(file.ok());

    auto ops = FileOperations::Create();
    if (!ops->IsAsyncIOSupported()) {
        SKIP("async I/O is not available in this build");
    }
    REQUIRE(ops->OpenDevice(file.path) == FileError::kSuccess);
    REQUIRE(ops->SetAsyncQueueDepth(kSlots));

    for (int i = 0; i < kChunks; ++i) {
        buffers.push_back(makePattern(kChunk, static_cast<std::uint8_t>(0x40 + i)));
    }

    int next = 0;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (next < kChunks && std::chrono::steady_clock::now() < deadline) {
        if (freeSlots.load() > 0) {
            freeSlots.fetch_sub(1);
            REQUIRE(ops->AsyncWriteSequential(
                        buffers[next].data(), kChunk,
                        [&freeSlots, &returned](FileError, std::size_t) {
                            returned.fetch_add(1);
                            freeSlots.fetch_add(1);
                        }) == FileError::kSuccess);
            ++next;
        } else {
            ops->PollAsyncCompletions();
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    }

    CHECK(next == kChunks);
    const bool reaped = waitUntil(
        [&ops]() {
            ops->PollAsyncCompletions();
            return ops->GetPendingWriteCount() == 0;
        },
        std::chrono::seconds(5));
    CHECK(reaped);
    CHECK(ops->GetPendingWriteCount() == 0);
    CHECK(returned.load() == kChunks);

    REQUIRE(ops->WaitForPendingWrites() == FileError::kSuccess);
    REQUIRE(ops->Close() == FileError::kSuccess);

    for (int i = 0; i < kChunks; ++i) {
        INFO("chunk " << i);
        CHECK(matchesBytes(file.path, static_cast<std::size_t>(i) * kChunk, buffers[i]));
    }
}

TEST_CASE("Async writes complete and keep data order", "[file_ops][async]") {
    constexpr int kChunks = 16;
    constexpr std::size_t kChunk = 32 * 1024;

    std::vector<std::vector<std::uint8_t>> buffers;
    std::atomic<int> returned{0};
    ScratchFile file(kChunks * kChunk);
    REQUIRE(file.ok());

    auto ops = FileOperations::Create();
    if (!ops->IsAsyncIOSupported()) {
        SKIP("async I/O is not available in this build");
    }
    REQUIRE(ops->OpenDevice(file.path) == FileError::kSuccess);
    REQUIRE(ops->SetAsyncQueueDepth(4));

    for (int i = 0; i < kChunks; ++i) {
        buffers.push_back(makePattern(kChunk, static_cast<std::uint8_t>(0x60 + i)));
        REQUIRE(ops->AsyncWriteSequential(
                    buffers.back().data(), kChunk,
                    [&returned](FileError, std::size_t) { returned.fetch_add(1); }) ==
                FileError::kSuccess);
    }

    const bool reaped = waitUntil(
        [&ops]() {
            ops->PollAsyncCompletions();
            return ops->GetPendingWriteCount() == 0;
        },
        std::chrono::seconds(5));
    CHECK(reaped);
    CHECK(returned.load() == kChunks);

    REQUIRE(ops->WaitForPendingWrites() == FileError::kSuccess);
    REQUIRE(ops->Close() == FileError::kSuccess);

    for (int i = 0; i < kChunks; ++i) {
        INFO("chunk " << i);
        CHECK(matchesBytes(file.path, static_cast<std::size_t>(i) * kChunk, buffers[i]));
    }
}

TEST_CASE("Cancel from another thread drains on the submitting thread", "[file_ops][async]") {
    constexpr int kDepth = 4;
    constexpr std::size_t kChunk = 64 * 1024;

    std::vector<std::vector<std::uint8_t>> buffers;
    std::atomic<int> returned{0};
    ScratchFile file(kDepth * kChunk);
    REQUIRE(file.ok());

    auto ops = FileOperations::Create();
    if (!ops->IsAsyncIOSupported()) {
        SKIP("async I/O is not available in this build");
    }
    REQUIRE(ops->OpenDevice(file.path) == FileError::kSuccess);
    REQUIRE(ops->SetAsyncQueueDepth(kDepth));

    for (int i = 0; i < kDepth; ++i) {
        buffers.push_back(makePattern(kChunk, static_cast<std::uint8_t>(0x80 + i)));
        REQUIRE(ops->AsyncWriteSequential(
                    buffers.back().data(), kChunk,
                    [&returned](FileError, std::size_t) { returned.fetch_add(1); }) ==
                FileError::kSuccess);
    }

    std::thread([&ops]() {
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        ops->CancelAsyncIO();
    }).join();

    const bool drained = waitUntil(
        [&ops]() {
            ops->PollAsyncCompletions();
            return ops->GetPendingWriteCount() == 0;
        },
        std::chrono::seconds(5));
    CHECK(drained);
    CHECK(returned.load() == kDepth);

    REQUIRE(ops->WaitForPendingWrites() == FileError::kSuccess);
    REQUIRE(ops->Close() == FileError::kSuccess);
}

TEST_CASE("DrainAndSwitchToSync completes while submitting thread polls", "[file_ops][async]") {
    constexpr int kDepth = 4;
    constexpr std::size_t kChunk = 64 * 1024;

    std::vector<std::vector<std::uint8_t>> buffers;
    std::atomic<int> returned{0};
    ScratchFile file(kDepth * kChunk);
    REQUIRE(file.ok());

    auto ops = FileOperations::Create();
    if (!ops->IsAsyncIOSupported()) {
        SKIP("async I/O is not available in this build");
    }
    REQUIRE(ops->OpenDevice(file.path) == FileError::kSuccess);
    REQUIRE(ops->SetAsyncQueueDepth(kDepth));

    for (int i = 0; i < kDepth; ++i) {
        buffers.push_back(makePattern(kChunk, static_cast<std::uint8_t>(0xA0 + i)));
        REQUIRE(ops->AsyncWriteSequential(
                    buffers.back().data(), kChunk,
                    [&returned](FileError, std::size_t) { returned.fetch_add(1); }) ==
                FileError::kSuccess);
    }

    bool drainOk = false;
    std::thread drainThread([&ops, &drainOk]() {
        drainOk = ops->DrainAndSwitchToSync(2);
    });

    const bool reaped = waitUntil(
        [&ops]() {
            ops->PollAsyncCompletions();
            return ops->GetPendingWriteCount() == 0;
        },
        std::chrono::seconds(5));
    drainThread.join();

    CHECK(reaped);
    CHECK(drainOk);
    CHECK(ops->GetPendingWriteCount() == 0);
    CHECK(returned.load() == kDepth);

    REQUIRE(ops->WaitForPendingWrites() == FileError::kSuccess);
    REQUIRE(ops->Close() == FileError::kSuccess);
}

TEST_CASE("Concurrent poll with wait or close keeps completion queue intact", "[file_ops][async]") {
    constexpr int kDepth = 4;
    constexpr std::size_t kChunk = 64 * 1024;
    constexpr int kRounds = 5;

    std::vector<std::vector<std::uint8_t>> buffers;
    for (int i = 0; i < kDepth; ++i) {
        buffers.push_back(makePattern(kChunk, static_cast<std::uint8_t>(0xE0 + i)));
    }
    std::atomic<int> returned{0};
    ScratchFile file(kDepth * kChunk);
    REQUIRE(file.ok());

    auto ops = FileOperations::Create();
    if (!ops->IsAsyncIOSupported()) {
        SKIP("async I/O is not available in this build");
    }

    auto runRound = [&](int variant) {
        REQUIRE(ops->OpenDevice(file.path) == FileError::kSuccess);
        REQUIRE(ops->SetAsyncQueueDepth(kDepth));
        returned.store(0);
        for (int i = 0; i < kDepth; ++i) {
            REQUIRE(ops->AsyncWriteSequential(
                        buffers[i].data(), kChunk,
                        [&returned](FileError, std::size_t) {
                            std::this_thread::sleep_for(std::chrono::microseconds(200));
                            returned.fetch_add(1);
                        }) == FileError::kSuccess);
        }

        FileError otherResult = FileError::kSuccess;
        std::thread other([&]() {
            if (variant == 2) {
                ops->CancelAsyncIO();
            }
            if (variant == 0) {
                otherResult = ops->WaitForPendingWrites();
            } else {
                otherResult = ops->Close();
            }
        });

        const bool drained = waitUntil(
            [&ops]() {
                ops->PollAsyncCompletions();
                return ops->GetPendingWriteCount() == 0;
            },
            std::chrono::seconds(5));
        other.join();

        CHECK(drained);
        CHECK(otherResult == FileError::kSuccess);
        CHECK(ops->GetPendingWriteCount() == 0);
        CHECK(returned.load() == kDepth);
        REQUIRE(ops->Close() == FileError::kSuccess);
        CHECK(matchesBytes(file.path, 0, buffers[0]));
    };

    SECTION("non-owner wait") {
        for (int round = 0; round < kRounds; ++round) {
            runRound(0);
        }
    }
    SECTION("non-owner close") {
        for (int round = 0; round < kRounds; ++round) {
            runRound(1);
        }
    }
    SECTION("cancel then close") {
        for (int round = 0; round < kRounds; ++round) {
            runRound(2);
        }
    }
}

TEST_CASE("Synchronous writes still work with queue depth one", "[file_ops]") {
    constexpr std::size_t kChunk = 64 * 1024;
    std::vector<std::uint8_t> buffer = makePattern(kChunk, 0xC0);
    ScratchFile file(kChunk);
    REQUIRE(file.ok());
    std::atomic<int> calls{0};
    std::atomic<int> errorCode{-1};
    std::atomic<std::size_t> callbackBytes{0};

    auto ops = FileOperations::Create();
    REQUIRE(ops->OpenDevice(file.path) == FileError::kSuccess);
    ops->SetAsyncQueueDepth(1);
    REQUIRE(ops->AsyncWriteSequential(
                buffer.data(), buffer.size(),
                [&calls, &errorCode, &callbackBytes](FileError error, std::size_t bytes) {
                    errorCode.store(static_cast<int>(error));
                    callbackBytes.store(bytes);
                    calls.fetch_add(1);
                }) == FileError::kSuccess);
    CHECK(calls.load() == 1);
    CHECK(errorCode.load() == static_cast<int>(FileError::kSuccess));
    CHECK(callbackBytes.load() == buffer.size());
    REQUIRE(ops->WaitForPendingWrites() == FileError::kSuccess);
    REQUIRE(ops->Close() == FileError::kSuccess);
    CHECK(matchesBytes(file.path, 0, buffer));
}

TEST_CASE("Async write after close fails cleanly", "[file_ops]") {
    std::vector<std::uint8_t> buffer(4096, 0x5A);
    std::atomic<int> calls{0};
    std::atomic<int> errorCode{-1};

    auto ops = FileOperations::Create();
    REQUIRE(ops->Close() == FileError::kSuccess);
    const FileError result = ops->AsyncWriteSequential(
        buffer.data(), buffer.size(),
        [&calls, &errorCode](FileError error, std::size_t) {
            errorCode.store(static_cast<int>(error));
            calls.fetch_add(1);
        });

    CHECK(result == FileError::kOpenError);
    CHECK(calls.load() == 1);
    CHECK(errorCode.load() == static_cast<int>(FileError::kOpenError));
    ops->PollAsyncCompletions();
    CHECK(calls.load() == 1);
}
