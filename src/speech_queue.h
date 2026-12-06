#ifndef CHIMPFLOW_SPEECH_QUEUE_H
#define CHIMPFLOW_SPEECH_QUEUE_H

#include "audio_format.h"

#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <vector>

namespace chimpflow {

enum class SpeechJobStatus {
    queued,
    running,
    succeeded,
    failed,
    cancelled,
};

std::string_view toString(SpeechJobStatus status);
bool isTerminal(SpeechJobStatus status);

// A backend can preserve an engine's HTTP error instead of flattening every
// transport/model failure into a misleading "engine unreachable" response.
class SpeechTaskError : public std::runtime_error {
public:
    SpeechTaskError(int httpStatus, std::string message,
                    std::string responseBody = {},
                    std::string contentType = "application/json");

    int httpStatus() const noexcept { return m_httpStatus; }
    const std::string& responseBody() const noexcept { return m_responseBody; }
    const std::string& contentType() const noexcept { return m_contentType; }

private:
    int m_httpStatus;
    std::string m_responseBody;
    std::string m_contentType;
};

struct SpeechChunkResult {
    std::vector<std::uint8_t> wav;
    std::optional<std::string> voiceFallback;
};

struct SpeechTask {
    using Synthesizer = std::function<SpeechChunkResult(std::string_view chunk,
                                                        std::size_t chunkIndex)>;

    std::string ownerId;
    std::string model;
    std::string responseFormat = "mp3";
    std::vector<std::string> chunks;
    std::size_t inputBytes = 0;
    bool reportChunkCount = true;
    Synthesizer synthesize;
};

struct SpeechJobSnapshot {
    std::string id;
    std::string ownerId;
    std::string model;
    std::string responseFormat;
    SpeechJobStatus status = SpeechJobStatus::queued;
    bool cancelRequested = false;
    bool reportChunkCount = true;
    std::size_t inputBytes = 0;
    std::size_t chunksCompleted = 0;
    std::size_t chunksTotal = 0;
    std::size_t audioBytes = 0;
    std::int64_t createdAt = 0;
    std::int64_t queueMs = 0;
    std::int64_t synthesisMs = 0;
    std::int64_t totalMs = 0;
    std::optional<std::string> voiceFallback;
    std::string error;
    int errorHttpStatus = 502;
    std::string errorContentType = "application/json";
    std::string errorResponseBody;
};

struct SpeechResult {
    SpeechJobSnapshot snapshot;
    std::shared_ptr<const std::vector<std::uint8_t>> audio;
};

enum class SpeechCancelResult {
    cancelled,
    alreadyTerminal,
    notFound,
};

class SpeechQueue {
public:
    struct Job;

    using JobPtr = std::shared_ptr<Job>;
    using Encoder = std::function<std::vector<std::uint8_t>(
        std::span<const std::uint8_t> wav)>;
    using StateListener = std::function<void(std::string_view event,
                                             const SpeechJobSnapshot& snapshot)>;

    struct Config {
        std::size_t maxActiveJobs = 32;
        std::size_t maxRetainedJobs = 32;
        std::size_t maxRetainedAudioBytes = 256 * 1024 * 1024;
        std::chrono::seconds retention{3600};
        Encoder encodeMp3;
        StateListener onStateChange;
    };

    explicit SpeechQueue(Config config);
    ~SpeechQueue();

    SpeechQueue(const SpeechQueue&) = delete;
    SpeechQueue& operator=(const SpeechQueue&) = delete;

    // Returns nullptr when the bounded active queue is full or shutting down.
    // Retained jobs are the asynchronous API's owner-bound status/result jobs.
    JobPtr submit(SpeechTask task, bool retain);
    SpeechResult wait(const JobPtr& job);
    static std::string idOf(const JobPtr& job);
    SpeechJobSnapshot inspect(const JobPtr& job) const;
    std::optional<SpeechJobSnapshot> find(std::string_view id,
                                          std::string_view ownerId);
    std::optional<SpeechResult> audio(std::string_view id,
                                      std::string_view ownerId);
    SpeechCancelResult cancel(std::string_view id, std::string_view ownerId);

    std::size_t activeJobs() const;

private:
    struct PendingEvent {
        std::string event;
        SpeechJobSnapshot snapshot;
    };

    mutable std::mutex m_mutex;
    std::condition_variable m_changed;
    Config m_config;
    bool m_stopping = false;
    std::size_t m_activeJobs = 0;
    std::deque<JobPtr> m_pending;
    std::unordered_map<std::string, JobPtr> m_retained;
    std::deque<std::string> m_terminalOrder;
    std::size_t m_retainedAudioBytes = 0;
    std::thread m_worker;

    void run();
    SpeechJobSnapshot snapshotLocked(const Job& job) const;
    PendingEvent finishLocked(const JobPtr& job, SpeechJobStatus status,
                              std::string error = {},
                              const SpeechTaskError* taskError = nullptr);
    void cleanupRetainedLocked();
    void emit(const std::optional<PendingEvent>& event);
};

}  // namespace chimpflow

#endif  // CHIMPFLOW_SPEECH_QUEUE_H
