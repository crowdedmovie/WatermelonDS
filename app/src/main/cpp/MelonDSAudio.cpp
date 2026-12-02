#include "MelonDSAudio.h"
#include "AudioOutputCapture.h"
#include "AudioOutputReconcilePolicy.h"
#include "MicInputOboeCallback.h"
#include "mic_blow.h"
#include "OboeCallback.h"
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <oboe/Oboe.h>
#include <thread>

#define MIC_BUFFER_SIZE 2048

std::weak_ptr<MelonDSAndroid::MelonInstance> activeInstance;
std::mutex activeInstanceMutex;

struct AudioOutputBundle
{
    std::shared_ptr<oboe::AudioStream> stream;
    std::shared_ptr<OboeCallback> outputCallback;
    std::uint64_t generation = 0;
    bool ready = false;
    bool needsRecovery = false;
    std::mutex operationMutex;
};

std::mutex audioOutputStateMutex;
std::shared_ptr<AudioOutputBundle> audioOutputBundle;
std::shared_ptr<MelonDSAndroid::AudioOutputCapture> audioOutputCapture =
    std::make_shared<MelonDSAndroid::AudioOutputCapture>();

std::mutex audioOutputCaptureLifecycleMutex;
std::uint64_t audioOutputGeneration = 0;
std::uint64_t audioOutputRunEpoch = 0;
std::uint64_t audioOutputIntentEpoch = 0;
bool audioOutputShuttingDown = true;
bool audioOutputConfigured = false;
bool audioOutputDesiredRunning = false;
bool audioOutputProducerStarted = false;
bool audioOutputCreationInFlight = false;
int audioOutputLatency = 1;
int audioOutputVolume = 256;
std::mutex audioSettingsUpdateMutex;

std::shared_ptr<oboe::AudioStream> micInputStream;
std::shared_ptr<MicInputOboeCallback> micInputCallback;

std::mutex micBufferMutex;
int actualMicSource = 0;
bool isMicInputEnabled = true;
bool isMicOn = false;
int micBufferReadPos = 0;

namespace MelonDSAndroid
{
    std::shared_ptr<MelonInstance> getAudioActiveInstanceSnapshot()
    {
        std::lock_guard<std::mutex> lock(activeInstanceMutex);
        return activeInstance.lock();
    }

    // AUDIO OUTPUT

    bool areRendererDebugToolsEnabled();
    void onAudioOutputStreamError(
        oboe::AudioStream* failedStream,
        std::uint64_t failedGeneration,
        oboe::Result result
    );

    enum class BundlePublishResult
    {
        Published,
        BuildFailed,
        Superseded,
    };

    BundlePublishResult createAndPublishAudioOutputBundle(
        std::uint64_t generation,
        int requestedAudioLatency,
        int requestedVolume
    );

    AudioStreamHealthState toAudioStreamHealthState(oboe::StreamState state) noexcept
    {
        switch (state) {
            case oboe::StreamState::Open:
                return AudioStreamHealthState::Open;
            case oboe::StreamState::Starting:
                return AudioStreamHealthState::Starting;
            case oboe::StreamState::Started:
                return AudioStreamHealthState::Started;
            case oboe::StreamState::Pausing:
                return AudioStreamHealthState::Pausing;
            case oboe::StreamState::Paused:
                return AudioStreamHealthState::Paused;
            case oboe::StreamState::Flushing:
                return AudioStreamHealthState::Flushing;
            case oboe::StreamState::Flushed:
                return AudioStreamHealthState::Flushed;
            case oboe::StreamState::Stopping:
                return AudioStreamHealthState::Stopping;
            case oboe::StreamState::Stopped:
                return AudioStreamHealthState::Stopped;
            case oboe::StreamState::Closing:
                return AudioStreamHealthState::Closing;
            case oboe::StreamState::Closed:
                return AudioStreamHealthState::Closed;
            case oboe::StreamState::Disconnected:
                return AudioStreamHealthState::Disconnected;
            default:
                return AudioStreamHealthState::Other;
        }
    }

    AudioStreamControlResult toAudioStreamControlResult(oboe::Result result) noexcept
    {
        switch (result) {
            case oboe::Result::OK:
                return AudioStreamControlResult::Ok;
            case oboe::Result::ErrorInvalidState:
                return AudioStreamControlResult::ErrorInvalidState;
            case oboe::Result::ErrorDisconnected:
                return AudioStreamControlResult::ErrorDisconnected;
            case oboe::Result::ErrorClosed:
                return AudioStreamControlResult::ErrorClosed;
            default:
                return AudioStreamControlResult::OtherError;
        }
    }

    std::uint64_t getBundleCallbackCount(const std::shared_ptr<AudioOutputBundle>& bundle) noexcept
    {
        return (bundle && bundle->outputCallback) ? bundle->outputCallback->getCallbackCount() : 0;
    }

    int getAudioBufferSizeInFrames(int audioLatency)
    {
        switch (audioLatency) {
            case 0:
                return 512;
            case 1:
                return 1024;
            case 2:
                return 2048;
            default:
                return 1024;
        }
    }

    void closeAudioOutputBundle(const std::shared_ptr<AudioOutputBundle>& bundle)
    {
        if (!bundle || !bundle->stream)
            return;

        std::lock_guard<std::mutex> operationLock(bundle->operationMutex);

        bundle->stream->close();
    }

    std::shared_ptr<AudioOutputBundle> buildAudioOutputBundle(
        int requestedAudioLatency,
        int requestedVolume,
        std::uint64_t generation,
        const std::shared_ptr<MelonInstance>& currentInstance
    )
    {
        auto candidate = std::make_shared<AudioOutputBundle>();
        candidate->generation = generation;

        oboe::PerformanceMode performanceMode;
        switch (requestedAudioLatency) {
            case 0:
                performanceMode = oboe::PerformanceMode::LowLatency;
                break;
            case 1:
                performanceMode = oboe::PerformanceMode::None;
                break;
            case 2:
                performanceMode = oboe::PerformanceMode::PowerSaving;
                break;
            default:
                performanceMode = oboe::PerformanceMode::None;
        }

        candidate->outputCallback = std::make_shared<OboeCallback>(
            requestedVolume,
            onAudioOutputStreamError,
            generation,
            audioOutputCapture
        );

        candidate->outputCallback->activeInstance = currentInstance;

        oboe::AudioStreamBuilder streamBuilder;
        streamBuilder.setChannelCount(2);
        streamBuilder.setSampleRate(48000);
        streamBuilder.setFormat(oboe::AudioFormat::I16);
        streamBuilder.setFormatConversionAllowed(true);
        streamBuilder.setDirection(oboe::Direction::Output);
        streamBuilder.setPerformanceMode(performanceMode);
        streamBuilder.setSharingMode(oboe::SharingMode::Shared);
        streamBuilder.setUsage(oboe::Usage::Media);

        streamBuilder.setDataCallback(
            std::static_pointer_cast<oboe::AudioStreamDataCallback>(
                candidate->outputCallback
            )
        );
        streamBuilder.setErrorCallback(
            std::static_pointer_cast<oboe::AudioStreamErrorCallback>(
                candidate->outputCallback
            )
        );

        oboe::Result result = streamBuilder.openStream(candidate->stream);
        if (result != oboe::Result::OK || !candidate->stream) {
            Log(Error, "Failed to init audio stream: gen=%llu latency=%d result=%s (%d)",
                static_cast<unsigned long long>(generation),
                requestedAudioLatency,
                oboe::convertToText(result),
                static_cast<int>(result));
            return nullptr;
        }

        candidate->stream->setPerformanceHintEnabled(true);
        const int requestedBufferFrames = getAudioBufferSizeInFrames(requestedAudioLatency);
        const int framesPerBurst = candidate->stream->getFramesPerBurst();

        const int bufferFrames = framesPerBurst > requestedBufferFrames
            ? 2 * framesPerBurst
            : requestedBufferFrames;
        candidate->stream->setBufferSizeInFrames(std::min(
                candidate->stream->getBufferCapacityInFrames(),
                bufferFrames));

        if (currentInstance)
            currentInstance->configureAudioOutputTransport(
                std::max(requestedBufferFrames, 2 * framesPerBurst), requestedAudioLatency == 0);

        if (areRendererDebugToolsEnabled()) [[unlikely]]
        {

            const auto& stream = candidate->stream;
            Log(Warn,
                "AudioPerf[Stream]: gen=%llu latency=%d api=%s mmap=%d burst=%d bufferSize=%d bufferCapacity=%d sampleRate=%d deviceId=%d perf=%s sharing=%s xrunSupported=%d",
                static_cast<unsigned long long>(generation),
                requestedAudioLatency,
                oboe::convertToText(stream->getAudioApi()),
                oboe::OboeExtensions::isMMapUsed(stream.get()) ? 1 : 0,
                stream->getFramesPerBurst(),
                stream->getBufferSizeInFrames(),
                stream->getBufferCapacityInFrames(),
                stream->getSampleRate(),
                stream->getDeviceId(),
                oboe::convertToText(stream->getPerformanceMode()),
                oboe::convertToText(stream->getSharingMode()),
                stream->isXRunCountSupported() ? 1 : 0);
        }

        return candidate;
    }

    struct WorkerReconcileState
    {
        std::uint64_t lastIntentEpoch = 0;
        int consecutiveInvalidStateRetries = 0;
        AudioOutputRecoveryBackoff recoveryBackoff;
        std::chrono::steady_clock::time_point nextRecoveryAllowedAt{};
        bool loggedRecoveryExhausted = false;

        void resetRecovery() noexcept
        {
            recoveryBackoff.reset();
            nextRecoveryAllowedAt = {};
            loggedRecoveryExhausted = false;
        }
    };

    int reconcileAudioOutputRunStateOnWorker(WorkerReconcileState& workerState);

    class AudioOutputRunWorker
    {
    public:
        ~AudioOutputRunWorker()
        {
            stop();
        }

        void start()
        {
            std::lock_guard<std::mutex> lifecycleLock(lifecycleMutex);
            {
                std::lock_guard<std::mutex> lock(mutex);
                if (running)
                    return;
                stopping = false;
                running = true;
                wakeSerial = 0;
            }
            thread = std::thread(&AudioOutputRunWorker::run, this);
        }

        void notify()
        {
            {
                std::lock_guard<std::mutex> lock(mutex);
                if (!running || stopping)
                    return;
                ++wakeSerial;
            }
            condition.notify_one();
        }

        void stop()
        {
            std::lock_guard<std::mutex> lifecycleLock(lifecycleMutex);
            {
                std::lock_guard<std::mutex> lock(mutex);
                if (!running)
                    return;
                stopping = true;
                running = false;
                ++wakeSerial;
            }
            condition.notify_one();
            if (thread.joinable())
                thread.join();
        }

    private:
        void run()
        {
            std::unique_lock<std::mutex> lock(mutex);

            std::uint64_t observedWakeSerial = 0;
            int retryDelayMs = -1;
            WorkerReconcileState workerState;

            while (!stopping)
            {
                if (retryDelayMs > 0)
                {
                    condition.wait_for(
                        lock,
                        std::chrono::milliseconds(retryDelayMs),
                        [&] { return stopping || wakeSerial != observedWakeSerial; }
                    );
                }
                else if (retryDelayMs < 0)
                {
                    condition.wait(
                        lock,
                        [&] { return stopping || wakeSerial != observedWakeSerial; }
                    );
                }

                if (stopping)
                    break;

                observedWakeSerial = wakeSerial;
                lock.unlock();
                retryDelayMs = reconcileAudioOutputRunStateOnWorker(workerState);
                lock.lock();
            }
        }

        std::mutex lifecycleMutex;
        std::mutex mutex;
        std::condition_variable condition;
        std::thread thread;
        bool running = false;
        bool stopping = false;
        std::uint64_t wakeSerial = 0;
    };

    AudioOutputRunWorker& getAudioOutputRunWorker()
    {
        static AudioOutputRunWorker worker;
        return worker;
    }

    int recoverAudioOutputStreamOnWorker(
        const std::shared_ptr<AudioOutputBundle>& failedTarget,
        const char* reason,
        WorkerReconcileState& workerState
    )
    {
        if (failedTarget && getBundleCallbackCount(failedTarget) > 0)
            workerState.resetRecovery();

        if (!workerState.recoveryBackoff.canAttempt())
        {
            if (!workerState.loggedRecoveryExhausted)
            {
                workerState.loggedRecoveryExhausted = true;
                Log(Warn,
                    "AudioOutput: recovery backoff exhausted (%d failures, reason=%s) — waiting for next resume or settings update",
                    workerState.recoveryBackoff.failureCount(),
                    reason);
            }
            return -1;
        }

        const auto now = std::chrono::steady_clock::now();
        if (workerState.nextRecoveryAllowedAt != std::chrono::steady_clock::time_point{} &&
            now < workerState.nextRecoveryAllowedAt)
        {
            const auto remainingMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                workerState.nextRecoveryAllowedAt - now
            ).count();
            return static_cast<int>(remainingMs > 0 ? remainingMs : 1);
        }

        std::shared_ptr<AudioOutputBundle> retiredBundle;
        std::uint64_t replacementGeneration = 0;
        std::uint64_t oldGeneration = 0;
        int requestedAudioLatency = 1;
        int requestedVolume = 256;
        {
            std::lock_guard<std::mutex> stateLock(audioOutputStateMutex);
            if (audioOutputShuttingDown || !audioOutputConfigured)
                return -1;

            if (failedTarget != nullptr)
            {
                if (audioOutputBundle != failedTarget)
                    return 0;
            }
            else if (audioOutputBundle != nullptr || audioOutputCreationInFlight)
            {
                return audioOutputBundle != nullptr ? 0 : -1;
            }

            oldGeneration = audioOutputBundle ? audioOutputBundle->generation : 0;
            retiredBundle = std::move(audioOutputBundle);
            replacementGeneration = ++audioOutputGeneration;
            audioOutputCreationInFlight = true;
            ++audioOutputRunEpoch;
            requestedAudioLatency = audioOutputLatency;
            requestedVolume = audioOutputVolume;
        }

        const int nextDelayMs = workerState.recoveryBackoff.recordFailureAndNextDelayMs();
        workerState.nextRecoveryAllowedAt =
            std::chrono::steady_clock::now() + std::chrono::milliseconds(nextDelayMs);

        Log(Warn,
            "AudioOutput: recreating stream reason=%s oldGen=%llu newGen=%llu latency=%d volume=%d callbacks=%llu attempt=%d",
            reason,
            static_cast<unsigned long long>(oldGeneration),
            static_cast<unsigned long long>(replacementGeneration),
            requestedAudioLatency,
            requestedVolume,
            static_cast<unsigned long long>(getBundleCallbackCount(retiredBundle)),
            workerState.recoveryBackoff.failureCount());

        closeAudioOutputBundle(retiredBundle);
        const BundlePublishResult publishResult = createAndPublishAudioOutputBundle(
            replacementGeneration,
            requestedAudioLatency,
            requestedVolume
        );
        {
            std::lock_guard<std::mutex> stateLock(audioOutputStateMutex);
            if (audioOutputGeneration == replacementGeneration)
                audioOutputCreationInFlight = false;
        }

        if (publishResult == BundlePublishResult::Published ||
            publishResult == BundlePublishResult::Superseded)
        {
            return 0;
        }

        Log(Warn,
            "AudioOutput: stream recreation failed reason=%s gen=%llu failures=%d nextRetryMs=%d",
            reason,
            static_cast<unsigned long long>(replacementGeneration),
            workerState.recoveryBackoff.failureCount(),
            workerState.recoveryBackoff.canAttempt() ? nextDelayMs : -1);
        return workerState.recoveryBackoff.canAttempt() ? nextDelayMs : -1;
    }

    void retireDeadAudioOutputBundle(
        const std::shared_ptr<AudioOutputBundle>& deadTarget,
        const char* reason
    )
    {
        std::shared_ptr<AudioOutputBundle> retiredBundle;
        std::uint64_t oldGeneration = 0;
        {
            std::lock_guard<std::mutex> stateLock(audioOutputStateMutex);
            if (!deadTarget || audioOutputBundle != deadTarget)
                return;
            oldGeneration = deadTarget->generation;
            retiredBundle = std::move(audioOutputBundle);
            ++audioOutputGeneration;
            ++audioOutputRunEpoch;
        }

        Log(Warn,
            "AudioOutput: retiring dead stream reason=%s gen=%llu callbacks=%llu",
            reason,
            static_cast<unsigned long long>(oldGeneration),
            static_cast<unsigned long long>(getBundleCallbackCount(retiredBundle)));
        closeAudioOutputBundle(retiredBundle);
    }

    int reconcileAudioOutputRunStateOnWorker(WorkerReconcileState& workerState)
    {
        std::shared_ptr<AudioOutputBundle> target;
        bool shouldRun = false;
        bool creationInFlight = false;
        std::uint64_t runEpoch = 0;
        {
            std::lock_guard<std::mutex> stateLock(audioOutputStateMutex);
            if (audioOutputIntentEpoch != workerState.lastIntentEpoch)
            {
                workerState.lastIntentEpoch = audioOutputIntentEpoch;
                workerState.consecutiveInvalidStateRetries = 0;
                workerState.resetRecovery();
            }

            if (audioOutputShuttingDown ||
                !audioOutputConfigured ||
                !audioOutputProducerStarted)
            {
                return -1;
            }

            target = audioOutputBundle;
            shouldRun = audioOutputDesiredRunning;
            creationInFlight = audioOutputCreationInFlight;
            runEpoch = audioOutputRunEpoch;
        }

        if (!target)
        {
            const AudioOutputReconcileAction action = decideAudioOutputReconcileAction(
                false,
                false,
                false,
                creationInFlight,
                shouldRun,
                AudioStreamHealthState::Other
            );
            if (action == AudioOutputReconcileAction::RecreateStream)
                return recoverAudioOutputStreamOnWorker(nullptr, "missing_stream", workerState);
            return -1;
        }

        oboe::StreamState oboeState = oboe::StreamState::Unknown;
        oboe::Result result = oboe::Result::OK;
        AudioOutputReconcileAction action = AudioOutputReconcileAction::None;
        bool needsRecovery = false;
        std::uint64_t targetGeneration = target->generation;
        {
            std::lock_guard<std::mutex> operationLock(target->operationMutex);

            std::lock_guard<std::mutex> stateLock(audioOutputStateMutex);
            if (audioOutputShuttingDown ||
                !audioOutputConfigured ||
                !audioOutputProducerStarted)
            {
                return -1;
            }
            if (audioOutputBundle != target)
                return 0;
            if (!target->ready)
                return -1;

            shouldRun = audioOutputDesiredRunning;
            runEpoch = audioOutputRunEpoch;
            needsRecovery = target->needsRecovery;
            oboeState = target->stream->getState();
            const AudioStreamHealthState healthState = toAudioStreamHealthState(oboeState);
            action = decideAudioOutputReconcileAction(
                true,
                true,
                needsRecovery,
                audioOutputCreationInFlight,
                shouldRun,
                healthState
            );

            if (action == AudioOutputReconcileAction::RequestStart)
            {
                result = target->stream->requestStart();
            }
            else if (action == AudioOutputReconcileAction::RequestPause)
            {
                result = target->stream->requestPause();
            }
        }

        if (action == AudioOutputReconcileAction::None)
        {
            if (shouldRun &&
                (oboeState == oboe::StreamState::Starting || oboeState == oboe::StreamState::Started))
            {
                workerState.consecutiveInvalidStateRetries = 0;
                if (getBundleCallbackCount(target) > 0)
                {
                    workerState.resetRecovery();
                }
            }
            std::lock_guard<std::mutex> stateLock(audioOutputStateMutex);
            if (audioOutputBundle != target || runEpoch != audioOutputRunEpoch)
                return 0;
            return -1;
        }

        if (action == AudioOutputReconcileAction::RecreateStream)
        {
            workerState.consecutiveInvalidStateRetries = 0;
            Log(Warn,
                "AudioOutput: stream unhealthy on reconcile gen=%llu state=%s needsRecovery=%d callbacks=%llu",
                static_cast<unsigned long long>(targetGeneration),
                oboe::convertToText(oboeState),
                needsRecovery ? 1 : 0,
                static_cast<unsigned long long>(getBundleCallbackCount(target)));
            return recoverAudioOutputStreamOnWorker(
                target,
                needsRecovery ? "flagged_recovery" : "unhealthy_state",
                workerState
            );
        }

        const AudioStreamControlOp op = action == AudioOutputReconcileAction::RequestStart
            ? AudioStreamControlOp::RequestStart
            : AudioStreamControlOp::RequestPause;
        const AudioStreamControlOutcome outcome = classifyAudioStreamControlResult(
            op,
            toAudioStreamControlResult(result),
            workerState.consecutiveInvalidStateRetries
        );

        switch (outcome)
        {
            case AudioStreamControlOutcome::Done:
            {
                workerState.consecutiveInvalidStateRetries = 0;
                if (op == AudioStreamControlOp::RequestStart && getBundleCallbackCount(target) > 0)
                {
                    workerState.resetRecovery();
                }
                std::lock_guard<std::mutex> stateLock(audioOutputStateMutex);
                if (audioOutputBundle != target || runEpoch != audioOutputRunEpoch)
                    return 0;
                return -1;
            }
            case AudioStreamControlOutcome::RetrySoon:
            {
                ++workerState.consecutiveInvalidStateRetries;
                if (workerState.consecutiveInvalidStateRetries == 1)
                {
                    Log(Warn,
                        "AudioOutput: %s returned ErrorInvalidState on gen=%llu state=%s — retrying",
                        op == AudioStreamControlOp::RequestStart ? "requestStart" : "requestPause",
                        static_cast<unsigned long long>(targetGeneration),
                        oboe::convertToText(oboeState));
                }
                return kAudioOutputInvalidStateRetryDelayMs;
            }
            case AudioStreamControlOutcome::RecreateStream:
            {
                workerState.consecutiveInvalidStateRetries = 0;
                Log(Warn,
                    "AudioOutput: requestStart failed gen=%llu state=%s result=%s (%d) callbacks=%llu — recovering",
                    static_cast<unsigned long long>(targetGeneration),
                    oboe::convertToText(oboeState),
                    oboe::convertToText(result),
                    static_cast<int>(result),
                    static_cast<unsigned long long>(getBundleCallbackCount(target)));
                return recoverAudioOutputStreamOnWorker(target, "request_start_failed", workerState);
            }
            case AudioStreamControlOutcome::RetireDeadStream:
            {
                workerState.consecutiveInvalidStateRetries = 0;
                retireDeadAudioOutputBundle(target, "request_pause_dead_stream");
                return -1;
            }
            case AudioStreamControlOutcome::GiveUp:
            {
                workerState.consecutiveInvalidStateRetries = 0;
                Log(Warn,
                    "AudioOutput: %s failed gen=%llu state=%s result=%s (%d) callbacks=%llu",
                    op == AudioStreamControlOp::RequestStart ? "requestStart" : "requestPause",
                    static_cast<unsigned long long>(targetGeneration),
                    oboe::convertToText(oboeState),
                    oboe::convertToText(result),
                    static_cast<int>(result),
                    static_cast<unsigned long long>(getBundleCallbackCount(target)));
                return -1;
            }
        }
        return -1;
    }

    bool reconcileAudioOutputRunStateOnce()
    {
        std::shared_ptr<AudioOutputBundle> target;
        bool shouldRun = false;
        bool creationInFlight = false;
        std::uint64_t runEpoch = 0;
        {
            std::lock_guard<std::mutex> stateLock(audioOutputStateMutex);
            if (audioOutputShuttingDown ||
                !audioOutputConfigured ||
                !audioOutputProducerStarted)
            {
                return false;
            }
            target = audioOutputBundle;
            shouldRun = audioOutputDesiredRunning;
            creationInFlight = audioOutputCreationInFlight;
            runEpoch = audioOutputRunEpoch;
        }

        if (!target)
        {
            if (shouldRun && !creationInFlight)
            {
                getAudioOutputRunWorker().notify();
                return true;
            }
            return false;
        }

        bool needsWorker = false;
        {
            std::lock_guard<std::mutex> operationLock(target->operationMutex);

            std::lock_guard<std::mutex> stateLock(audioOutputStateMutex);
            if (audioOutputBundle != target ||
                !target->ready ||
                audioOutputShuttingDown ||
                !audioOutputConfigured ||
                !audioOutputProducerStarted)
            {
                return false;
            }
            shouldRun = audioOutputDesiredRunning;
            runEpoch = audioOutputRunEpoch;

            const oboe::StreamState oboeState = target->stream->getState();
            const AudioOutputReconcileAction action = decideAudioOutputReconcileAction(
                true,
                true,
                target->needsRecovery,
                audioOutputCreationInFlight,
                shouldRun,
                toAudioStreamHealthState(oboeState)
            );

            if (action == AudioOutputReconcileAction::RecreateStream)
            {
                needsWorker = true;
            }
            else if (action == AudioOutputReconcileAction::RequestStart)
            {
                const oboe::Result result = target->stream->requestStart();
                if (result != oboe::Result::OK)
                {
                    Log(Warn,
                        "AudioOutput: fast-path requestStart failed gen=%llu state=%s result=%s (%d) callbacks=%llu",
                        static_cast<unsigned long long>(target->generation),
                        oboe::convertToText(oboeState),
                        oboe::convertToText(result),
                        static_cast<int>(result),
                        static_cast<unsigned long long>(getBundleCallbackCount(target)));
                    if (classifyAudioStreamControlResult(
                            AudioStreamControlOp::RequestStart,
                            toAudioStreamControlResult(result),
                            0) == AudioStreamControlOutcome::RecreateStream)
                    {
                        target->needsRecovery = true;
                    }
                    needsWorker = true;
                }
            }
            else if (action == AudioOutputReconcileAction::RequestPause)
            {
                const oboe::Result result = target->stream->requestPause();
                if (result != oboe::Result::OK)
                {
                    needsWorker = true;
                }
            }
        }

        if (!needsWorker)
        {
            std::lock_guard<std::mutex> stateLock(audioOutputStateMutex);
            if (audioOutputBundle != target || runEpoch != audioOutputRunEpoch)
                needsWorker = true;
        }

        if (needsWorker)
            getAudioOutputRunWorker().notify();

        return needsWorker;
    }

    BundlePublishResult createAndPublishAudioOutputBundle(
        std::uint64_t generation,
        int requestedAudioLatency,
        int requestedVolume
    )
    {
        auto currentInstance = getAudioActiveInstanceSnapshot();
        auto candidate = buildAudioOutputBundle(
            requestedAudioLatency,
            requestedVolume,
            generation,
            currentInstance
        );
        if (!candidate)
            return BundlePublishResult::BuildFailed;

        bool accepted = false;
        {
            std::lock_guard<std::mutex> stateLock(audioOutputStateMutex);
            if (!audioOutputShuttingDown &&
                audioOutputConfigured &&
                audioOutputGeneration == generation &&
                !audioOutputBundle)
            {
                audioOutputBundle = candidate;
                accepted = true;
            }
        }
        if (!accepted)
        {
            closeAudioOutputBundle(candidate);
            return BundlePublishResult::Superseded;
        }

        {

            std::lock_guard<std::mutex> operationLock(candidate->operationMutex);
            {
                std::lock_guard<std::mutex> stateLock(audioOutputStateMutex);
                if (audioOutputBundle != candidate ||
                    audioOutputShuttingDown ||
                    !audioOutputConfigured ||
                    audioOutputGeneration != generation)
                {
                    return BundlePublishResult::Superseded;
                }
            }

            if (currentInstance)
                currentInstance->resetAudioOutputAdaptivo();

            {
                std::lock_guard<std::mutex> stateLock(audioOutputStateMutex);
                if (audioOutputBundle != candidate ||
                    audioOutputShuttingDown ||
                    !audioOutputConfigured ||
                    audioOutputGeneration != generation)
                {
                    return BundlePublishResult::Superseded;
                }
                candidate->ready = true;
                audioOutputCreationInFlight = false;
            }
        }

        getAudioOutputRunWorker().notify();
        return BundlePublishResult::Published;
    }

    void setupAudioOutputStream(int requestedAudioLatency, int requestedVolume)
    {
        std::shared_ptr<AudioOutputBundle> previousBundle;
        std::uint64_t generation;
        {
            std::lock_guard<std::mutex> stateLock(audioOutputStateMutex);
            if (audioOutputShuttingDown)
                return;

            audioOutputConfigured = true;
            audioOutputCreationInFlight = true;
            audioOutputLatency = requestedAudioLatency;
            audioOutputVolume = requestedVolume;
            generation = ++audioOutputGeneration;
            ++audioOutputRunEpoch;
            ++audioOutputIntentEpoch;
            previousBundle = std::move(audioOutputBundle);
        }

        getAudioOutputRunWorker().notify();
        closeAudioOutputBundle(previousBundle);
        const BundlePublishResult publishResult = createAndPublishAudioOutputBundle(
            generation,
            requestedAudioLatency,
            requestedVolume
        );
        {
            std::lock_guard<std::mutex> stateLock(audioOutputStateMutex);
            if (audioOutputGeneration == generation)
                audioOutputCreationInFlight = false;
        }
        if (publishResult == BundlePublishResult::BuildFailed)
            getAudioOutputRunWorker().notify();
    }

    void disableAudioOutputStream()
    {
        std::shared_ptr<AudioOutputBundle> previousBundle;
        {
            std::lock_guard<std::mutex> stateLock(audioOutputStateMutex);
            audioOutputConfigured = false;
            audioOutputCreationInFlight = false;
            ++audioOutputGeneration;
            ++audioOutputRunEpoch;
            ++audioOutputIntentEpoch;
            previousBundle = std::move(audioOutputBundle);
        }

        getAudioOutputRunWorker().notify();
        closeAudioOutputBundle(previousBundle);
    }

    void onAudioOutputStreamError(
        oboe::AudioStream* failedStream,
        std::uint64_t failedGeneration,
        oboe::Result result
    )
    {
        std::shared_ptr<AudioOutputBundle> failedBundle;
        std::uint64_t callbacks = 0;
        {
            std::lock_guard<std::mutex> stateLock(audioOutputStateMutex);
            if (audioOutputShuttingDown ||
                !audioOutputConfigured ||
                !audioOutputBundle ||
                audioOutputBundle->stream.get() != failedStream ||
                audioOutputBundle->generation != failedGeneration)
            {
                return;
            }

            callbacks = getBundleCallbackCount(audioOutputBundle);
            failedBundle = std::move(audioOutputBundle);
            ++audioOutputGeneration;
            ++audioOutputRunEpoch;
            if (callbacks > 0)
            {
                // The stream had been running normally before this error, so allow immediate recovery.
                ++audioOutputIntentEpoch;
            }
        }

        Log(Warn,
            "AudioOutput: onErrorAfterClose gen=%llu result=%s (%d) callbacks=%llu — retired stream",
            static_cast<unsigned long long>(failedGeneration),
            oboe::convertToText(result),
            static_cast<int>(result),
            static_cast<unsigned long long>(callbacks));

        getAudioOutputRunWorker().notify();
    }

    void beginAudioOutputLifecycle()
    {
        std::shared_ptr<AudioOutputBundle> previousBundle;
        {
            std::lock_guard<std::mutex> stateLock(audioOutputStateMutex);
            audioOutputShuttingDown = false;
            audioOutputConfigured = false;
            audioOutputDesiredRunning = false;
            audioOutputProducerStarted = false;
            audioOutputCreationInFlight = false;
            ++audioOutputRunEpoch;
            ++audioOutputIntentEpoch;
            ++audioOutputGeneration;
            previousBundle = std::move(audioOutputBundle);
        }

        closeAudioOutputBundle(previousBundle);
        getAudioOutputRunWorker().start();
    }

    void shutdownAudioOutput()
    {
        std::shared_ptr<AudioOutputBundle> previousBundle;
        {
            std::lock_guard<std::mutex> stateLock(audioOutputStateMutex);
            audioOutputShuttingDown = true;
            audioOutputConfigured = false;
            audioOutputDesiredRunning = false;
            audioOutputProducerStarted = false;
            audioOutputCreationInFlight = false;
            ++audioOutputRunEpoch;
            ++audioOutputIntentEpoch;
            ++audioOutputGeneration;
            previousBundle = std::move(audioOutputBundle);
        }

        getAudioOutputRunWorker().stop();
        closeAudioOutputBundle(previousBundle);
    }

    // MICROPHONE

    void setupMicInputStream(int gain)
    {
        micInputCallback = std::make_shared<MicInputOboeCallback>(MIC_BUFFER_SIZE, micBufferMutex, gain);
        oboe::AudioStreamBuilder micStreamBuilder;
        micStreamBuilder.setChannelCount(1);
        micStreamBuilder.setFramesPerCallback(1024);
        micStreamBuilder.setSampleRate(48000);
        micStreamBuilder.setFormat(oboe::AudioFormat::I16);
        micStreamBuilder.setFormatConversionAllowed(true);
        micStreamBuilder.setDirection(oboe::Direction::Input);
        micStreamBuilder.setInputPreset(oboe::InputPreset::VoiceRecognition);
        micStreamBuilder.setPerformanceMode(oboe::PerformanceMode::None);
        micStreamBuilder.setSharingMode(oboe::SharingMode::Exclusive);
        micStreamBuilder.setUsage(oboe::Usage::Game);
        micStreamBuilder.setDataCallback(micInputCallback);

        oboe::Result micResult = micStreamBuilder.openStream(micInputStream);
        if (micResult != oboe::Result::OK)
        {
            actualMicSource = 1;
            Log(Error, "Failed to init mic audio stream");
            micInputCallback = nullptr;
        }
    }

    void cleanupMicInputStream()
    {
        if (micInputStream)
        {
            micInputStream->requestStop();
            micInputStream->close();

            micInputStream = nullptr;

            std::lock_guard<std::mutex> lock(micBufferMutex);
            micInputCallback = nullptr;
        }
    }

    void startMicStreamIfAllowed()
    {
        if (actualMicSource == 2 && micInputStream && isMicInputEnabled && isMicOn)
            micInputStream->requestStart();
    }

    void userEnableMic()
    {
        isMicInputEnabled = true;
        startMicStreamIfAllowed();
    }

    void userDisableMic()
    {
        isMicInputEnabled = false;
        if (micInputStream)
            micInputStream->requestStop();
    }

    void enableMic()
    {
        isMicOn = true;
        startMicStreamIfAllowed();
    }

    void disableMic()
    {
        isMicOn = false;
        if (micInputStream)
            micInputStream->requestStop();
    }

    int readMic(s16* data, int maxlength)
    {
        int micSource = actualMicSource;
        if (!isMicInputEnabled)
        {
            micSource = 0;
        }

        if (micSource == 0)
        {
            memset(data, 0, maxlength * sizeof(s16));
            return maxlength;
        }

        int micBufferLength;
        s16* micBuffer;

        if (micSource == 2)
        {
            micBufferMutex.lock();
            if (!micInputCallback)
            {
                micBufferMutex.unlock();
                memset(data, 0, maxlength * sizeof(s16));
                return maxlength;
            }
            micBufferLength = MIC_BUFFER_SIZE / sizeof(s16);
            micBuffer = micInputCallback->buffer;
        }
        else
        {
            micBufferLength = sizeof(mic_blow) / sizeof(s16);
            micBuffer = (s16*) &mic_blow[0];
        }

        int readlength = 0;
        while (readlength < maxlength)
        {
            int thislen = maxlength - readlength;
            if ((micBufferReadPos + thislen) > micBufferLength)
                thislen = micBufferLength - micBufferReadPos;

            if (micSource == 2)
            {
                if (thislen > micInputCallback->bufferCount)
                    thislen = micInputCallback->bufferCount;

                micInputCallback->bufferCount -= thislen;
            }

            if (!thislen)
                break;

            memcpy(data, &micBuffer[micBufferReadPos], thislen * sizeof(s16));
            data += thislen;
            micBufferReadPos += thislen;
            if (micBufferReadPos >= micBufferLength)
                micBufferReadPos -= micBufferLength;

            readlength += thislen;
        }

        if (micSource == 2)
            micBufferMutex.unlock();

        return readlength;
    }

    // GENERAL

    void setupAudio(AudioSettings audioSettings)
    {
        std::lock_guard<std::mutex> settingsLock(audioSettingsUpdateMutex);
        isMicOn = false;
        actualMicSource = audioSettings.micSource;
        beginAudioOutputLifecycle();
        {

            std::lock_guard<std::mutex> stateLock(audioOutputStateMutex);
            audioOutputLatency = audioSettings.audioLatency;
            audioOutputVolume = audioSettings.volume;
        }

        if (audioSettings.soundEnabled)
            setupAudioOutputStream(audioSettings.audioLatency, audioSettings.volume);

        if (audioSettings.micSource == 2)
            setupMicInputStream(audioSettings.micGain);
    }

    void updateAudioSettings(AudioSettings audioSettings)
    {
        std::lock_guard<std::mutex> settingsLock(audioSettingsUpdateMutex);
        std::shared_ptr<AudioOutputBundle> currentBundle;
        bool bundleNeedsRecovery = false;
        int previousAudioLatency;
        int previousVolume;
        {
            std::lock_guard<std::mutex> stateLock(audioOutputStateMutex);
            currentBundle = audioOutputBundle;
            bundleNeedsRecovery = currentBundle != nullptr && currentBundle->needsRecovery;
            previousAudioLatency = audioOutputLatency;
            previousVolume = audioOutputVolume;
        }

        const oboe::StreamState currentOboeState = (currentBundle && currentBundle->stream)
            ? currentBundle->stream->getState()
            : oboe::StreamState::Unknown;
        const AudioStreamHealthState currentHealthState = (currentBundle && currentBundle->stream)
            ? toAudioStreamHealthState(currentOboeState)
            : AudioStreamHealthState::Other;

        if (audioSettings.soundEnabled && audioSettings.volume > 0) {
            const bool shouldRecreate = shouldRecreateAudioStreamOnSettingsUpdate(
                currentBundle != nullptr,
                bundleNeedsRecovery,
                currentHealthState,
                previousAudioLatency,
                audioSettings.audioLatency,
                previousVolume,
                audioSettings.volume
            );
            if (shouldRecreate) {
                if (currentBundle && (bundleNeedsRecovery || !isAudioStreamAlive(currentHealthState))) {
                    Log(Warn,
                        "AudioOutput: recreating unhealthy stream on settings update gen=%llu state=%s needsRecovery=%d callbacks=%llu",
                        static_cast<unsigned long long>(currentBundle->generation),
                        oboe::convertToText(currentOboeState),
                        bundleNeedsRecovery ? 1 : 0,
                        static_cast<unsigned long long>(getBundleCallbackCount(currentBundle)));
                }
                setupAudioOutputStream(audioSettings.audioLatency, audioSettings.volume);
            } else {
                {
                    std::lock_guard<std::mutex> stateLock(audioOutputStateMutex);
                    if (!audioOutputShuttingDown) {
                        audioOutputConfigured = true;
                        ++audioOutputRunEpoch;
                        ++audioOutputIntentEpoch;
                    }
                }
                getAudioOutputRunWorker().notify();
            }
        } else {

            disableAudioOutputStream();
        }

        int oldMicSource = actualMicSource;
        actualMicSource = audioSettings.micSource;

        if (oldMicSource == 2 && audioSettings.micSource != 2) {
            // No longer using device mic. Destroy stream
            cleanupMicInputStream();
        } else if (oldMicSource != 2 && audioSettings.micSource == 2) {
            // Now using device mic. Setup stream
            setupMicInputStream(audioSettings.micGain);
        } else if (micInputCallback) {
            micInputCallback->setGain(audioSettings.micGain);
        }

        {
            std::lock_guard<std::mutex> stateLock(audioOutputStateMutex);
            audioOutputLatency = audioSettings.audioLatency;
            audioOutputVolume = audioSettings.volume;
        }

    }

    void setAudioActiveInstance(std::shared_ptr<MelonInstance> instance)
    {
        if (instance)
            instance->setAudioOutputObservationSink(audioOutputCapture);
        std::lock_guard<std::mutex> lock(activeInstanceMutex);
        activeInstance = instance;
    }

    void cleanupAudio()
    {
        {
            std::lock_guard<std::mutex> captureLifecycleLock(
                audioOutputCaptureLifecycleMutex);
            shutdownAudioOutput();

            audioOutputCapture->finishForSessionEnd();
        }
        cleanupMicInputStream();
    }

    void setAudioOutputRunIntent(bool running)
    {
        {
            std::lock_guard<std::mutex> stateLock(audioOutputStateMutex);
            if (!audioOutputShuttingDown)
            {
                audioOutputDesiredRunning = running;
                ++audioOutputRunEpoch;
                ++audioOutputIntentEpoch;
            }
        }
        getAudioOutputRunWorker().notify();
    }

    void markAudioOutputProducerStarted()
    {
        {
            std::lock_guard<std::mutex> stateLock(audioOutputStateMutex);
            if (!audioOutputShuttingDown)
            {

                audioOutputProducerStarted = true;
                ++audioOutputRunEpoch;
                ++audioOutputIntentEpoch;
            }
        }
        getAudioOutputRunWorker().notify();
    }

    std::string startAudioOutputPcmCapture(std::uint32_t durationMs)
    {
        std::lock_guard<std::mutex> captureLifecycleLock(
            audioOutputCaptureLifecycleMutex);
        std::uint64_t minimumStreamGeneration;
        {
            std::lock_guard<std::mutex> stateLock(audioOutputStateMutex);
            minimumStreamGeneration = audioOutputGeneration;
        }
        return audioOutputCapture->start(durationMs, minimumStreamGeneration);
    }

    std::string dumpAudioOutputPcmCapture(const std::string& finalDirectory)
    {
        return audioOutputCapture->dumpToDirectory(finalDirectory);
    }

    void startAudio()
    {
        setAudioOutputRunIntent(true);

        startMicStreamIfAllowed();
    }

    void pauseAudio()
    {
        setAudioOutputRunIntent(false);

        if (micInputStream)
            micInputStream->requestStop();
    }
}
