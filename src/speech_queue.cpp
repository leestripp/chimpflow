#include "speech_queue.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <iomanip>
#include <random>
#include <sstream>
#include <utility>

namespace chimpflow {
namespace {

std::int64_t unixSeconds() {
    return std::chrono::duration_cast<std::chrono::seconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
}

template <typename Duration>
std::int64_t milliseconds(Duration duration) {
    return std::chrono::duration_cast<std::chrono::milliseconds>(duration).count();
}

std::string makeJobId() {
    static std::atomic<std::uint64_t> sequence{0};
    thread_local std::random_device random;
    std::array<std::uint32_t, 4> words{
        random(), random(), random(), random(),
    };
    const auto serial = sequence.fetch_add(1, std::memory_order_relaxed);
    std::ostringstream out;
    out << "cf_" << std::hex << std::setfill('0');
    for (const auto word : words) out << std::setw(8) << word;
    out << std::setw(16) << serial;
    return out.str();
}

}  // namespace

struct SpeechQueue::Job {
    explicit Job(SpeechTask work)
        : task(std::move(work)), id(makeJobId()), createdAt(unixSeconds()),
          createdSteady(std::chrono::steady_clock::now()),
          chunksTotal(task.chunks.size()) {}

    SpeechTask task;
    const std::string id;
    const std::int64_t createdAt;
    const std::chrono::steady_clock::time_point createdSteady;
    const std::size_t chunksTotal;
    std::chrono::steady_clock::time_point startedSteady;
    std::chrono::steady_clock::time_point finishedSteady;
    SpeechJobStatus status = SpeechJobStatus::queued;
    bool retain = false;
    bool cancelRequested = false;
    std::size_t nextChunk = 0;
    std::size_t chunksCompleted = 0;
    std::int64_t queueMs = 0;
    std::int64_t synthesisMs = 0;
    std::int64_t totalMs = 0;
    std::optional<std::string> voiceFallback;
    std::string error;
    int errorHttpStatus = 502;
    std::string errorContentType = "application/json";
    std::string errorResponseBody;
    WavJoiner joiner;
    std::shared_ptr<const std::vector<std::uint8_t>> audio;
};

SpeechTaskError::SpeechTaskError(int httpStatus, std::string message,
                                 std::string responseBody,
                                 std::string contentType)
    : std::runtime_error(std::move(message)),
      m_httpStatus(httpStatus), m_responseBody(std::move(responseBody)),
      m_contentType(std::move(contentType)) {}

std::string_view toString(const SpeechJobStatus status) {
    switch (status) {
        case SpeechJobStatus::queued: return "queued";
        case SpeechJobStatus::running: return "running";
        case SpeechJobStatus::succeeded: return "succeeded";
        case SpeechJobStatus::failed: return "failed";
        case SpeechJobStatus::cancelled: return "cancelled";
    }
    return "unknown";
}

bool isTerminal(const SpeechJobStatus status) {
    return status == SpeechJobStatus::succeeded ||
           status == SpeechJobStatus::failed ||
           status == SpeechJobStatus::cancelled;
}

SpeechQueue::SpeechQueue(Config config)
    : m_config(std::move(config)) {
    m_config.maxActiveJobs = std::max<std::size_t>(m_config.maxActiveJobs, 1);
    m_config.maxRetainedJobs = std::max<std::size_t>(m_config.maxRetainedJobs, 1);
    if (!m_config.encodeMp3) {
        throw std::invalid_argument("speech queue requires an MP3 encoder");
    }
    m_worker = std::thread([this] { run(); });
}

SpeechQueue::~SpeechQueue() {
    {
        std::lock_guard lock(m_mutex);
        m_stopping = true;
        for (auto& [id, job] : m_retained) {
            (void)id;
            if (!isTerminal(job->status)) job->cancelRequested = true;
        }
        for (const auto& job : m_pending) {
            if (isTerminal(job->status)) continue;
            job->cancelRequested = true;
            (void)finishLocked(job, SpeechJobStatus::cancelled,
                               "speech queue stopped before synthesis");
        }
        m_pending.clear();
    }
    m_changed.notify_all();
    if (m_worker.joinable()) m_worker.join();
}

SpeechQueue::JobPtr SpeechQueue::submit(SpeechTask task, const bool retain) {
    if (task.chunks.empty() || !task.synthesize ||
        (task.responseFormat != "wav" && task.responseFormat != "mp3")) {
        throw std::invalid_argument("invalid speech task");
    }
    auto job = std::make_shared<Job>(std::move(task));
    {
        std::lock_guard lock(m_mutex);
        if (m_stopping || m_activeJobs >= m_config.maxActiveJobs) return {};
        cleanupRetainedLocked();
        job->retain = retain;
        ++m_activeJobs;
        if (retain) m_retained.emplace(job->id, job);
        m_pending.push_back(job);
    }
    m_changed.notify_all();
    return job;
}

SpeechJobSnapshot SpeechQueue::snapshotLocked(const Job& job) const {
    SpeechJobSnapshot out;
    out.id = job.id;
    out.ownerId = job.task.ownerId;
    out.model = job.task.model;
    out.responseFormat = job.task.responseFormat;
    out.status = job.status;
    out.cancelRequested = job.cancelRequested;
    out.reportChunkCount = job.task.reportChunkCount;
    out.inputBytes = job.task.inputBytes;
    out.chunksCompleted = job.chunksCompleted;
    out.chunksTotal = job.chunksTotal;
    out.audioBytes = job.audio ? job.audio->size() : 0;
    out.createdAt = job.createdAt;
    out.queueMs = job.queueMs;
    out.synthesisMs = job.synthesisMs;
    out.totalMs = job.totalMs;
    out.voiceFallback = job.voiceFallback;
    out.error = job.error;
    out.errorHttpStatus = job.errorHttpStatus;
    out.errorContentType = job.errorContentType;
    out.errorResponseBody = job.errorResponseBody;
    return out;
}

SpeechQueue::PendingEvent SpeechQueue::finishLocked(
    const JobPtr& job, const SpeechJobStatus status, std::string error,
    const SpeechTaskError* taskError) {
    if (isTerminal(job->status)) return {"state", snapshotLocked(*job)};
    const auto now = std::chrono::steady_clock::now();
    job->status = status;
    job->finishedSteady = now;
    job->totalMs = milliseconds(now - job->createdSteady);
    if (job->queueMs == 0 && job->chunksCompleted == 0) {
        job->queueMs = job->totalMs;
    }
    job->error = std::move(error);
    if (taskError) {
        job->errorHttpStatus = taskError->httpStatus();
        job->errorResponseBody = taskError->responseBody();
        job->errorContentType = taskError->contentType();
    }
    if (job->audio) {
        if (job->retain) m_retainedAudioBytes += job->audio->size();
    } else if (status == SpeechJobStatus::succeeded) {
        job->status = SpeechJobStatus::failed;
        job->error = "speech job completed without audio";
        job->errorHttpStatus = 502;
    }
    // Terminal history needs metadata and (on success) audio, not the source
    // chapter or the callable's captured engine request/voice data.
    job->task.chunks.clear();
    job->task.chunks.shrink_to_fit();
    job->task.synthesize = {};
    if (m_activeJobs > 0) --m_activeJobs;
    if (job->retain) m_terminalOrder.push_back(job->id);
    const std::string event = job->status == SpeechJobStatus::succeeded
        ? "succeeded" : job->status == SpeechJobStatus::failed ? "failed" : "cancelled";
    PendingEvent pending{event, snapshotLocked(*job)};
    cleanupRetainedLocked();
    m_changed.notify_all();
    return pending;
}

void SpeechQueue::cleanupRetainedLocked() {
    const auto now = std::chrono::steady_clock::now();
    auto expired = [&](const std::string& id) {
        const auto it = m_retained.find(id);
        if (it == m_retained.end()) return true;
        const auto& job = *it->second;
        return m_config.retention.count() > 0 &&
               now - job.finishedSteady >= m_config.retention;
    };
    auto evictFront = [&] {
        if (m_terminalOrder.empty()) return;
        const auto id = m_terminalOrder.front();
        m_terminalOrder.pop_front();
        const auto it = m_retained.find(id);
        if (it == m_retained.end()) return;
        if (it->second->audio) {
            const auto bytes = it->second->audio->size();
            m_retainedAudioBytes = bytes > m_retainedAudioBytes
                ? 0 : m_retainedAudioBytes - bytes;
        }
        m_retained.erase(it);
    };
    while (!m_terminalOrder.empty() && expired(m_terminalOrder.front())) {
        evictFront();
    }
    while (m_terminalOrder.size() > m_config.maxRetainedJobs ||
           m_retainedAudioBytes > m_config.maxRetainedAudioBytes) {
        evictFront();
    }
}

void SpeechQueue::emit(const std::optional<PendingEvent>& event) {
    if (event && m_config.onStateChange) {
        m_config.onStateChange(event->event, event->snapshot);
    }
}

void SpeechQueue::run() {
    while (true) {
        JobPtr job;
        std::optional<PendingEvent> started;
        {
            std::unique_lock lock(m_mutex);
            m_changed.wait(lock, [&] { return m_stopping || !m_pending.empty(); });
            if (m_stopping && m_pending.empty()) return;
            job = m_pending.front();
            m_pending.pop_front();
            if (isTerminal(job->status)) continue;
            if (job->cancelRequested) {
                auto event = finishLocked(job, SpeechJobStatus::cancelled,
                                          "speech job was cancelled");
                lock.unlock();
                emit(event);
                continue;
            }
            if (job->status == SpeechJobStatus::queued) {
                job->status = SpeechJobStatus::running;
                job->startedSteady = std::chrono::steady_clock::now();
                job->queueMs = milliseconds(job->startedSteady - job->createdSteady);
                started = PendingEvent{"started", snapshotLocked(*job)};
            }
        }
        emit(started);

        std::optional<PendingEvent> terminal;
        try {
            const auto chunkIndex = job->nextChunk;
            auto chunk = job->task.synthesize(job->task.chunks.at(chunkIndex), chunkIndex);
            {
                std::lock_guard lock(m_mutex);
                if (job->cancelRequested || m_stopping) {
                    terminal = finishLocked(job, SpeechJobStatus::cancelled,
                                            "speech job was cancelled");
                }
            }
            if (terminal) {
                emit(terminal);
                continue;
            }

            job->joiner.append(chunk.wav);
            {
                std::lock_guard lock(m_mutex);
                if (chunk.voiceFallback) job->voiceFallback = std::move(chunk.voiceFallback);
                job->chunksCompleted = chunkIndex + 1;
                job->nextChunk = chunkIndex + 1;
                job->synthesisMs = milliseconds(std::chrono::steady_clock::now() -
                                                job->startedSteady);
                m_changed.notify_all();
            }

            if (job->nextChunk < job->task.chunks.size()) {
                {
                    std::lock_guard lock(m_mutex);
                    m_pending.push_back(job);
                }
                m_changed.notify_all();
                continue;
            }

            auto wav = job->joiner.finish();
            auto encoded = job->task.responseFormat == "mp3"
                ? std::make_shared<std::vector<std::uint8_t>>(m_config.encodeMp3(wav))
                : std::make_shared<std::vector<std::uint8_t>>(std::move(wav));
            {
                std::lock_guard lock(m_mutex);
                if (job->cancelRequested || m_stopping) {
                    terminal = finishLocked(job, SpeechJobStatus::cancelled,
                                            "speech job was cancelled");
                } else {
                    job->audio = std::move(encoded);
                    job->synthesisMs = milliseconds(std::chrono::steady_clock::now() -
                                                    job->startedSteady);
                    terminal = finishLocked(job, SpeechJobStatus::succeeded);
                }
            }
        } catch (const SpeechTaskError& e) {
            std::lock_guard lock(m_mutex);
            terminal = finishLocked(job, SpeechJobStatus::failed, e.what(), &e);
        } catch (const std::exception& e) {
            std::lock_guard lock(m_mutex);
            terminal = finishLocked(job, SpeechJobStatus::failed, e.what());
        } catch (...) {
            std::lock_guard lock(m_mutex);
            terminal = finishLocked(job, SpeechJobStatus::failed,
                                    "unknown speech synthesis failure");
        }
        emit(terminal);
    }
}

std::string SpeechQueue::idOf(const JobPtr& job) {
    if (!job) throw std::invalid_argument("cannot identify a null speech job");
    return job->id;
}

SpeechJobSnapshot SpeechQueue::inspect(const JobPtr& job) const {
    if (!job) throw std::invalid_argument("cannot inspect a null speech job");
    std::lock_guard lock(m_mutex);
    return snapshotLocked(*job);
}

SpeechResult SpeechQueue::wait(const JobPtr& job) {
    if (!job) throw std::invalid_argument("cannot wait for a null speech job");
    std::unique_lock lock(m_mutex);
    m_changed.wait(lock, [&] { return isTerminal(job->status); });
    return {snapshotLocked(*job), job->audio};
}

std::optional<SpeechJobSnapshot> SpeechQueue::find(const std::string_view id,
                                                   const std::string_view ownerId) {
    std::lock_guard lock(m_mutex);
    cleanupRetainedLocked();
    const auto it = m_retained.find(std::string(id));
    if (it == m_retained.end() || it->second->task.ownerId != ownerId) {
        return std::nullopt;
    }
    return snapshotLocked(*it->second);
}

std::optional<SpeechResult> SpeechQueue::audio(const std::string_view id,
                                               const std::string_view ownerId) {
    std::lock_guard lock(m_mutex);
    cleanupRetainedLocked();
    const auto it = m_retained.find(std::string(id));
    if (it == m_retained.end() || it->second->task.ownerId != ownerId) {
        return std::nullopt;
    }
    return SpeechResult{snapshotLocked(*it->second), it->second->audio};
}

SpeechCancelResult SpeechQueue::cancel(const std::string_view id,
                                       const std::string_view ownerId) {
    std::optional<PendingEvent> event;
    {
        std::lock_guard lock(m_mutex);
        cleanupRetainedLocked();
        const auto it = m_retained.find(std::string(id));
        if (it == m_retained.end() || it->second->task.ownerId != ownerId) {
            return SpeechCancelResult::notFound;
        }
        auto& job = it->second;
        if (isTerminal(job->status)) return SpeechCancelResult::alreadyTerminal;
        job->cancelRequested = true;
        if (job->status == SpeechJobStatus::queued) {
            event = finishLocked(job, SpeechJobStatus::cancelled,
                                 "speech job was cancelled before synthesis");
        }
    }
    m_changed.notify_all();
    emit(event);
    return SpeechCancelResult::cancelled;
}

std::size_t SpeechQueue::activeJobs() const {
    std::lock_guard lock(m_mutex);
    return m_activeJobs;
}

}  // namespace chimpflow
