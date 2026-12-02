#pragma once

#include <algorithm>
#include <cstdint>

namespace MelonDSAndroid
{
enum class AudioStreamHealthState
{
    Open,
    Starting,
    Started,
    Pausing,
    Paused,
    Flushing,
    Flushed,
    Stopping,
    Stopped,
    Closing,
    Closed,
    Disconnected,
    Other,
};

enum class AudioOutputReconcileAction
{
    None,
    RequestStart,
    RequestPause,
    RecreateStream,
};

enum class AudioStreamControlOp
{
    RequestStart,
    RequestPause,
};

enum class AudioStreamControlResult
{
    Ok,
    ErrorInvalidState,
    ErrorDisconnected,
    ErrorClosed,
    OtherError,
};

enum class AudioStreamControlOutcome
{
    Done,
    RetrySoon,
    RecreateStream,
    RetireDeadStream,
    GiveUp,
};

inline constexpr int kAudioOutputInvalidStateRetryDelayMs = 5;
inline constexpr int kAudioOutputMaxInvalidStateRetries = 40;
inline constexpr int kAudioOutputMaxConsecutiveRecoveryFailures = 8;

inline constexpr bool isAudioStreamAlive(AudioStreamHealthState state) noexcept
{
    switch (state)
    {
        case AudioStreamHealthState::Open:
        case AudioStreamHealthState::Starting:
        case AudioStreamHealthState::Started:
        case AudioStreamHealthState::Pausing:
        case AudioStreamHealthState::Paused:
        case AudioStreamHealthState::Flushing:
        case AudioStreamHealthState::Flushed:
        case AudioStreamHealthState::Stopping:
        case AudioStreamHealthState::Stopped:
            return true;
        case AudioStreamHealthState::Closing:
        case AudioStreamHealthState::Closed:
        case AudioStreamHealthState::Disconnected:
        case AudioStreamHealthState::Other:
            return false;
    }
    return false;
}

inline constexpr bool shouldRecreateAudioStreamOnSettingsUpdate(
    bool hasBundle,
    bool bundleNeedsRecovery,
    AudioStreamHealthState state,
    int previousAudioLatency,
    int requestedAudioLatency,
    int previousVolume,
    int requestedVolume) noexcept
{
    if (!hasBundle || bundleNeedsRecovery || !isAudioStreamAlive(state))
        return true;

    return previousAudioLatency != requestedAudioLatency || previousVolume != requestedVolume;
}

inline constexpr AudioOutputReconcileAction decideAudioOutputReconcileAction(
    bool hasBundle,
    bool bundleReady,
    bool bundleNeedsRecovery,
    bool streamCreationInFlight,
    bool shouldRun,
    AudioStreamHealthState state) noexcept
{
    if (!hasBundle)
    {
        if (streamCreationInFlight)
            return AudioOutputReconcileAction::None;
        return shouldRun ? AudioOutputReconcileAction::RecreateStream : AudioOutputReconcileAction::None;
    }

    if (!bundleReady)
        return AudioOutputReconcileAction::None;

    if (bundleNeedsRecovery || !isAudioStreamAlive(state))
        return shouldRun ? AudioOutputReconcileAction::RecreateStream : AudioOutputReconcileAction::None;

    if (shouldRun)
    {
        if (state == AudioStreamHealthState::Starting || state == AudioStreamHealthState::Started)
            return AudioOutputReconcileAction::None;
        return AudioOutputReconcileAction::RequestStart;
    }

    if (state == AudioStreamHealthState::Starting || state == AudioStreamHealthState::Started)
        return AudioOutputReconcileAction::RequestPause;

    return AudioOutputReconcileAction::None;
}

// Classifies an Oboe requestStart/requestPause result.
// Note: Oboe 1.10 enables OBOE_FIX_FORCE_STARTING_TO_STARTED by default on AAudio, so
// getState() reports Started even while the underlying stream is still Starting. Allowing
// bounded ErrorInvalidState retries regardless of pre-call state handles both that quirk
// and transient Pausing/Paused/Stopping transitions.
inline constexpr AudioStreamControlOutcome classifyAudioStreamControlResult(
    AudioStreamControlOp op,
    AudioStreamControlResult result,
    int consecutiveInvalidStateRetries) noexcept
{
    if (result == AudioStreamControlResult::Ok)
        return AudioStreamControlOutcome::Done;

    if (result == AudioStreamControlResult::ErrorInvalidState)
    {
        if (consecutiveInvalidStateRetries < kAudioOutputMaxInvalidStateRetries)
            return AudioStreamControlOutcome::RetrySoon;

        return op == AudioStreamControlOp::RequestStart
            ? AudioStreamControlOutcome::RecreateStream
            : AudioStreamControlOutcome::GiveUp;
    }

    if (op == AudioStreamControlOp::RequestStart)
        return AudioStreamControlOutcome::RecreateStream;

    if (result == AudioStreamControlResult::ErrorDisconnected ||
        result == AudioStreamControlResult::ErrorClosed)
    {
        return AudioStreamControlOutcome::RetireDeadStream;
    }

    return AudioStreamControlOutcome::GiveUp;
}

class AudioOutputRecoveryBackoff
{
public:
    void reset() noexcept
    {
        consecutiveFailures = 0;
    }

    bool canAttempt() const noexcept
    {
        return consecutiveFailures < kAudioOutputMaxConsecutiveRecoveryFailures;
    }

    int recordFailureAndNextDelayMs() noexcept
    {
        ++consecutiveFailures;
        return delayMsForFailureCount(consecutiveFailures);
    }

    int failureCount() const noexcept
    {
        return consecutiveFailures;
    }

    static constexpr int delayMsForFailureCount(int failures) noexcept
    {
        switch (failures)
        {
            case 0:
                return 0;
            case 1:
                return 50;
            case 2:
                return 100;
            case 3:
                return 250;
            case 4:
                return 500;
            default:
                return 1000;
        }
    }

private:
    int consecutiveFailures = 0;
};
}
