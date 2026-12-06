#include "speech_queue.h"
#include "test_util.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstring>
#include <future>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

using namespace std::chrono_literals;

namespace {

std::vector<std::uint8_t> makeWav() {
    constexpr std::uint32_t rate = 24000;
    constexpr std::uint16_t channels = 1;
    constexpr std::uint32_t samples = 24;
    constexpr std::uint32_t dataBytes = samples * 2;
    std::vector<std::uint8_t> wav(44 + dataBytes, 0);
    std::memcpy(wav.data(), "RIFF", 4);
    std::memcpy(wav.data() + 8, "WAVEfmt ", 8);
    std::memcpy(wav.data() + 36, "data", 4);
    const std::uint32_t riffBytes = static_cast<std::uint32_t>(wav.size() - 8);
    const std::uint32_t formatBytes = 16;
    const std::uint16_t pcm = 1;
    const std::uint32_t byteRate = rate * 2;
    const std::uint16_t blockAlign = 2;
    const std::uint16_t bits = 16;
    std::memcpy(wav.data() + 4, &riffBytes, 4);
    std::memcpy(wav.data() + 16, &formatBytes, 4);
    std::memcpy(wav.data() + 20, &pcm, 2);
    std::memcpy(wav.data() + 22, &channels, 2);
    std::memcpy(wav.data() + 24, &rate, 4);
    std::memcpy(wav.data() + 28, &byteRate, 4);
    std::memcpy(wav.data() + 32, &blockAlign, 2);
    std::memcpy(wav.data() + 34, &bits, 2);
    std::memcpy(wav.data() + 40, &dataBytes, 4);
    return wav;
}

chimpflow::SpeechQueue::Config config() {
    chimpflow::SpeechQueue::Config cfg;
    cfg.maxActiveJobs = 64;
    cfg.maxRetainedJobs = 32;
    cfg.encodeMp3 = [](std::span<const std::uint8_t> wav) {
        return std::vector<std::uint8_t>{static_cast<std::uint8_t>(wav.size() & 0xff), 2, 3};
    };
    return cfg;
}

chimpflow::SpeechTask task(std::string owner, std::size_t chunks = 1,
                           std::string format = "wav") {
    chimpflow::SpeechTask out;
    out.ownerId = std::move(owner);
    out.model = "test-model";
    out.responseFormat = std::move(format);
    out.chunks.assign(chunks, "test chunk");
    out.inputBytes = chunks * 11;
    out.synthesize = [](std::string_view, std::size_t) {
        return chimpflow::SpeechChunkResult{makeWav(), std::nullopt};
    };
    return out;
}

void testRoundRobinAndResults() {
    auto cfg = config();
    chimpflow::SpeechQueue queue(cfg);
    std::mutex orderMutex;
    std::vector<std::string> order;
    std::promise<void> firstEntered;
    auto firstFuture = firstEntered.get_future();
    std::promise<void> releaseFirst;
    auto releaseFuture = releaseFirst.get_future().share();

    auto record = [&](const std::string& name) {
        return [&, name](std::string_view, std::size_t) {
            {
                std::lock_guard lock(orderMutex);
                order.push_back(name);
            }
            if (name == "long" && order.size() == 1) {
                firstEntered.set_value();
                releaseFuture.wait();
            }
            return chimpflow::SpeechChunkResult{makeWav(), std::nullopt};
        };
    };
    auto longTask = task("owner-a", 3);
    longTask.synthesize = record("long");
    auto shortTask = task("owner-b", 1);
    shortTask.synthesize = record("short");
    auto longJob = queue.submit(std::move(longTask), false);
    CHECK(longJob != nullptr);
    CHECK(firstFuture.wait_for(2s) == std::future_status::ready);
    auto shortJob = queue.submit(std::move(shortTask), false);
    CHECK(shortJob != nullptr);
    releaseFirst.set_value();

    const auto longResult = queue.wait(longJob);
    const auto shortResult = queue.wait(shortJob);
    CHECK(longResult.snapshot.status == chimpflow::SpeechJobStatus::succeeded);
    CHECK(shortResult.snapshot.status == chimpflow::SpeechJobStatus::succeeded);
    CHECK(longResult.snapshot.chunksCompleted == 3);
    CHECK(longResult.audio && longResult.audio->size() == 44 + 3 * 48);
    CHECK(shortResult.audio && shortResult.audio->size() == 44 + 48);
    CHECK(longResult.snapshot.id != shortResult.snapshot.id);
    {
        std::lock_guard lock(orderMutex);
        CHECK(order.size() == 4);
        if (order.size() == 4) {
            CHECK(order[0] == "long");
            CHECK(order[1] == "short");
            CHECK(order[2] == "long");
            CHECK(order[3] == "long");
        }
    }
    CHECK(queue.activeJobs() == 0);
}

void testConcurrentProducersStaySerialAtBackend() {
    auto cfg = config();
    chimpflow::SpeechQueue queue(cfg);
    std::atomic<int> inBackend{0};
    std::atomic<int> maxInBackend{0};
    std::atomic<int> calls{0};
    constexpr int producers = 8;
    constexpr int jobsPerProducer = 4;
    std::vector<std::thread> threads;
    std::atomic<int> failures{0};

    for (int p = 0; p < producers; ++p) {
        threads.emplace_back([&, p] {
            for (int j = 0; j < jobsPerProducer; ++j) {
                auto work = task("owner-" + std::to_string(p), 2);
                work.synthesize = [&](std::string_view, std::size_t) {
                    const int active = inBackend.fetch_add(1) + 1;
                    maxInBackend.store(std::max(maxInBackend.load(), active));
                    std::this_thread::sleep_for(100us);
                    calls.fetch_add(1);
                    inBackend.fetch_sub(1);
                    return chimpflow::SpeechChunkResult{makeWav(), std::nullopt};
                };
                auto job = queue.submit(std::move(work), false);
                if (!job || queue.wait(job).snapshot.status !=
                                chimpflow::SpeechJobStatus::succeeded) {
                    failures.fetch_add(1);
                }
            }
        });
    }
    for (auto& thread : threads) thread.join();
    CHECK(failures.load() == 0);
    CHECK(calls.load() == producers * jobsPerProducer * 2);
    CHECK(maxInBackend.load() == 1);
    CHECK(queue.activeJobs() == 0);
}

void testBackpressure() {
    auto cfg = config();
    cfg.maxActiveJobs = 1;
    chimpflow::SpeechQueue queue(cfg);
    std::promise<void> entered;
    auto enteredFuture = entered.get_future();
    std::promise<void> release;
    auto releaseFuture = release.get_future().share();
    auto work = task("owner", 1);
    work.synthesize = [&](std::string_view, std::size_t) {
        entered.set_value();
        releaseFuture.wait();
        return chimpflow::SpeechChunkResult{makeWav(), std::nullopt};
    };
    auto first = queue.submit(std::move(work), false);
    CHECK(first != nullptr);
    CHECK(enteredFuture.wait_for(2s) == std::future_status::ready);
    CHECK(queue.submit(task("other"), false) == nullptr);
    CHECK(queue.activeJobs() == 1);
    release.set_value();
    CHECK(queue.wait(first).snapshot.status == chimpflow::SpeechJobStatus::succeeded);
    auto second = queue.submit(task("other"), false);
    CHECK(second != nullptr);
    CHECK(queue.wait(second).snapshot.status == chimpflow::SpeechJobStatus::succeeded);
}

void testCancellation() {
    auto cfg = config();
    chimpflow::SpeechQueue queue(cfg);
    std::promise<void> entered;
    auto enteredFuture = entered.get_future();
    std::promise<void> release;
    auto releaseFuture = release.get_future().share();
    std::atomic<int> cancelledJobCalls{0};

    auto blocking = task("owner", 1);
    blocking.synthesize = [&](std::string_view, std::size_t) {
        entered.set_value();
        releaseFuture.wait();
        return chimpflow::SpeechChunkResult{makeWav(), std::nullopt};
    };
    auto first = queue.submit(std::move(blocking), false);
    CHECK(enteredFuture.wait_for(2s) == std::future_status::ready);

    auto queued = task("owner", 1);
    queued.synthesize = [&](std::string_view, std::size_t) {
        cancelledJobCalls.fetch_add(1);
        return chimpflow::SpeechChunkResult{makeWav(), std::nullopt};
    };
    auto queuedJob = queue.submit(std::move(queued), true);
    CHECK(queuedJob != nullptr);
    const auto queuedId = chimpflow::SpeechQueue::idOf(queuedJob);
    CHECK(queue.cancel(queuedId, "wrong-owner") == chimpflow::SpeechCancelResult::notFound);
    CHECK(queue.cancel(queuedId, "owner") == chimpflow::SpeechCancelResult::cancelled);
    CHECK(queue.wait(queuedJob).snapshot.status == chimpflow::SpeechJobStatus::cancelled);
    CHECK(queue.cancel(queuedId, "owner") == chimpflow::SpeechCancelResult::alreadyTerminal);
    release.set_value();
    CHECK(queue.wait(first).snapshot.status == chimpflow::SpeechJobStatus::succeeded);
    CHECK(cancelledJobCalls.load() == 0);

    std::promise<void> runningEntered;
    auto runningFuture = runningEntered.get_future();
    std::promise<void> releaseRunning;
    auto runningRelease = releaseRunning.get_future().share();
    auto running = task("owner", 2);
    running.synthesize = [&](std::string_view, std::size_t) {
        runningEntered.set_value();
        runningRelease.wait();
        return chimpflow::SpeechChunkResult{makeWav(), std::nullopt};
    };
    auto runningJob = queue.submit(std::move(running), true);
    const auto runningId = chimpflow::SpeechQueue::idOf(runningJob);
    CHECK(runningFuture.wait_for(2s) == std::future_status::ready);
    CHECK(queue.cancel(runningId, "owner") == chimpflow::SpeechCancelResult::cancelled);
    releaseRunning.set_value();
    const auto cancelled = queue.wait(runningJob);
    CHECK(cancelled.snapshot.status == chimpflow::SpeechJobStatus::cancelled);
    CHECK(cancelled.snapshot.chunksCompleted == 0);
}

void testErrorsOwnershipRetentionAndMp3() {
    auto cfg = config();
    cfg.maxRetainedJobs = 1;
    chimpflow::SpeechQueue queue(cfg);

    auto failure = task("owner", 1);
    failure.synthesize = [](std::string_view, std::size_t) -> chimpflow::SpeechChunkResult {
        throw chimpflow::SpeechTaskError(503, "model busy", "{\"error\":\"busy\"}");
    };
    auto failedJob = queue.submit(std::move(failure), false);
    const auto failed = queue.wait(failedJob);
    CHECK(failed.snapshot.status == chimpflow::SpeechJobStatus::failed);
    CHECK(failed.snapshot.errorHttpStatus == 503);
    CHECK(failed.snapshot.error == "model busy");
    CHECK(failed.snapshot.errorResponseBody == "{\"error\":\"busy\"}");
    CHECK(!failed.audio);

    auto first = queue.submit(task("owner", 1, "mp3"), true);
    const auto firstId = chimpflow::SpeechQueue::idOf(first);
    const auto firstResult = queue.wait(first);
    CHECK(firstResult.snapshot.status == chimpflow::SpeechJobStatus::succeeded);
    CHECK(firstResult.audio && firstResult.audio->size() == 3);
    CHECK(queue.find(firstId, "other") == std::nullopt);
    CHECK(queue.audio(firstId, "other") == std::nullopt);
    CHECK(queue.audio(firstId, "owner").has_value());

    auto second = queue.submit(task("owner"), true);
    const auto secondId = chimpflow::SpeechQueue::idOf(second);
    CHECK(queue.wait(second).snapshot.status == chimpflow::SpeechJobStatus::succeeded);
    CHECK(queue.find(firstId, "owner") == std::nullopt);
    CHECK(queue.find(secondId, "owner").has_value());
}

void testMalformedWavFailsJob() {
    auto cfg = config();
    chimpflow::SpeechQueue queue(cfg);
    auto work = task("owner");
    work.synthesize = [](std::string_view, std::size_t) {
        return chimpflow::SpeechChunkResult{std::vector<std::uint8_t>(16, 0), std::nullopt};
    };
    auto job = queue.submit(std::move(work), false);
    const auto result = queue.wait(job);
    CHECK(result.snapshot.status == chimpflow::SpeechJobStatus::failed);
    CHECK(result.snapshot.errorHttpStatus == 502);
    CHECK(!result.audio);
}


void testRetentionExpiryAudioBudgetAndGenericFailure() {
    auto cfg = config();
    cfg.retention = 1s;
    chimpflow::SpeechQueue queue(cfg);
    auto expiring = queue.submit(task("owner"), true);
    const auto expiringId = chimpflow::SpeechQueue::idOf(expiring);
    CHECK(queue.wait(expiring).snapshot.status == chimpflow::SpeechJobStatus::succeeded);
    std::this_thread::sleep_for(1100ms);
    CHECK(queue.find(expiringId, "owner") == std::nullopt);

    cfg.retention = 1h;
    cfg.maxRetainedAudioBytes = 1;
    chimpflow::SpeechQueue audioBoundedQueue(cfg);
    auto evicted = audioBoundedQueue.submit(task("owner"), true);
    const auto evictedId = chimpflow::SpeechQueue::idOf(evicted);
    CHECK(audioBoundedQueue.wait(evicted).snapshot.status == chimpflow::SpeechJobStatus::succeeded);
    CHECK(audioBoundedQueue.find(evictedId, "owner") == std::nullopt);

    auto failure = task("owner");
    failure.synthesize = [](std::string_view, std::size_t) -> chimpflow::SpeechChunkResult {
        throw std::runtime_error("synthetic backend exception");
    };
    auto failed = audioBoundedQueue.submit(std::move(failure), false);
    const auto result = audioBoundedQueue.wait(failed);
    CHECK(result.snapshot.status == chimpflow::SpeechJobStatus::failed);
    CHECK(result.snapshot.errorHttpStatus == 502);
    CHECK(result.snapshot.error == "synthetic backend exception");
    CHECK(!result.audio);
}

void testTerminalJobReleasesSynthesisCapture() {
    auto cfg = config();
    chimpflow::SpeechQueue queue(cfg);
    auto probe = std::make_shared<int>(42);
    std::weak_ptr<int> weakProbe = probe;
    auto work = task("owner", 3);
    work.synthesize = [probe](std::string_view, std::size_t) {
        return chimpflow::SpeechChunkResult{makeWav(), std::nullopt};
    };
    probe.reset();
    auto job = queue.submit(std::move(work), true);
    const auto result = queue.wait(job);
    CHECK(result.snapshot.status == chimpflow::SpeechJobStatus::succeeded);
    CHECK(result.snapshot.chunksTotal == 3);
    CHECK(weakProbe.expired());
    CHECK(queue.find(chimpflow::SpeechQueue::idOf(job), "owner")->chunksTotal == 3);
}

void testShutdownWakesWaiters() {
    auto cfg = config();
    auto queue = std::make_unique<chimpflow::SpeechQueue>(cfg);
    std::promise<void> entered;
    auto enteredFuture = entered.get_future();
    std::promise<void> release;
    auto releaseFuture = release.get_future().share();
    auto running = task("owner");
    running.synthesize = [&](std::string_view, std::size_t) {
        entered.set_value();
        releaseFuture.wait();
        return chimpflow::SpeechChunkResult{makeWav(), std::nullopt};
    };
    auto runningJob = queue->submit(std::move(running), false);
    CHECK(enteredFuture.wait_for(2s) == std::future_status::ready);
    auto queuedJob = queue->submit(task("owner"), false);
    CHECK(queuedJob != nullptr);

    auto runningWait = std::async(std::launch::async, [&] {
        return queue->wait(runningJob).snapshot.status;
    });
    auto queuedWait = std::async(std::launch::async, [&] {
        return queue->wait(queuedJob).snapshot.status;
    });
    auto stopping = std::async(std::launch::async, [&] { queue.reset(); });
    CHECK(stopping.wait_for(20ms) == std::future_status::timeout);
    release.set_value();
    CHECK(stopping.wait_for(2s) == std::future_status::ready);
    CHECK(runningWait.get() == chimpflow::SpeechJobStatus::cancelled);
    CHECK(queuedWait.get() == chimpflow::SpeechJobStatus::cancelled);
}

}  // namespace

int main() {
    testRoundRobinAndResults();
    testConcurrentProducersStaySerialAtBackend();
    testBackpressure();
    testCancellation();
    testErrorsOwnershipRetentionAndMp3();
    testMalformedWavFailsJob();
    testRetentionExpiryAudioBudgetAndGenericFailure();
    testTerminalJobReleasesSynthesisCapture();
    testShutdownWakesWaiters();
    return test::summary("speech queue");
}
