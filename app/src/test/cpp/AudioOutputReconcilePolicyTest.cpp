#include "AudioOutputReconcilePolicy.h"

#include <cstdlib>
#include <iostream>

namespace
{
int failures = 0;

void expect(bool condition, const char* message)
{
    if (!condition)
    {
        std::cerr << "FAIL: " << message << "\n";
        ++failures;
    }
}

void testStreamAliveClassification()
{
    using MelonDSAndroid::AudioStreamHealthState;
    using MelonDSAndroid::isAudioStreamAlive;

    expect(isAudioStreamAlive(AudioStreamHealthState::Open), "Open should be alive");
    expect(isAudioStreamAlive(AudioStreamHealthState::Starting), "Starting should be alive");
    expect(isAudioStreamAlive(AudioStreamHealthState::Started), "Started should be alive");
    expect(isAudioStreamAlive(AudioStreamHealthState::Pausing), "Pausing should be alive");
    expect(isAudioStreamAlive(AudioStreamHealthState::Paused), "Paused should be alive");
    expect(isAudioStreamAlive(AudioStreamHealthState::Flushing), "Flushing should be alive");
    expect(isAudioStreamAlive(AudioStreamHealthState::Flushed), "Flushed should be alive");
    expect(isAudioStreamAlive(AudioStreamHealthState::Stopping), "Stopping should be alive");
    expect(isAudioStreamAlive(AudioStreamHealthState::Stopped), "Stopped should be alive");

    expect(!isAudioStreamAlive(AudioStreamHealthState::Closing), "Closing must not be alive");
    expect(!isAudioStreamAlive(AudioStreamHealthState::Closed), "Closed must not be alive");
    expect(!isAudioStreamAlive(AudioStreamHealthState::Disconnected), "Disconnected must not be alive");
    expect(!isAudioStreamAlive(AudioStreamHealthState::Other), "Other/Unknown must not be alive");
}

void testReconcileDeadAndMissingStreams()
{
    using MelonDSAndroid::AudioOutputReconcileAction;
    using MelonDSAndroid::AudioStreamHealthState;
    using MelonDSAndroid::decideAudioOutputReconcileAction;

    // Bug 4: missing stream while desired running must recreate unless creation is already in flight.
    expect(
        decideAudioOutputReconcileAction(false, false, false, false, true, AudioStreamHealthState::Other) ==
            AudioOutputReconcileAction::RecreateStream,
        "Missing stream with shouldRun=true must trigger RecreateStream");
    expect(
        decideAudioOutputReconcileAction(false, false, false, true, true, AudioStreamHealthState::Other) ==
            AudioOutputReconcileAction::None,
        "Missing stream with creation already in flight must not race");
    expect(
        decideAudioOutputReconcileAction(false, false, false, false, false, AudioStreamHealthState::Other) ==
            AudioOutputReconcileAction::None,
        "Missing stream while paused should wait until resume");

    // Bug 1A: Closing / Closed / Disconnected stream on resume must recreate instead of being ignored.
    expect(
        decideAudioOutputReconcileAction(true, true, false, false, true, AudioStreamHealthState::Disconnected) ==
            AudioOutputReconcileAction::RecreateStream,
        "Disconnected stream on resume must recreate");
    expect(
        decideAudioOutputReconcileAction(true, true, false, false, true, AudioStreamHealthState::Closed) ==
            AudioOutputReconcileAction::RecreateStream,
        "Closed stream on resume must recreate");
    expect(
        decideAudioOutputReconcileAction(true, true, false, false, true, AudioStreamHealthState::Closing) ==
            AudioOutputReconcileAction::RecreateStream,
        "Closing stream on resume must recreate");

    // Flagged recovery bundle must recreate when resuming, not while paused.
    expect(
        decideAudioOutputReconcileAction(true, true, true, false, true, AudioStreamHealthState::Paused) ==
            AudioOutputReconcileAction::RecreateStream,
        "Bundle flagged needsRecovery must recreate on resume");
    expect(
        decideAudioOutputReconcileAction(true, true, true, false, false, AudioStreamHealthState::Paused) ==
            AudioOutputReconcileAction::None,
        "Bundle flagged needsRecovery while paused should defer recreation until resume");

    // Normal healthy transitions.
    expect(
        decideAudioOutputReconcileAction(true, true, false, false, true, AudioStreamHealthState::Paused) ==
            AudioOutputReconcileAction::RequestStart,
        "Healthy Paused stream with shouldRun=true should RequestStart");
    expect(
        decideAudioOutputReconcileAction(true, true, false, false, true, AudioStreamHealthState::Started) ==
            AudioOutputReconcileAction::None,
        "Healthy Started stream with shouldRun=true needs no action");
    expect(
        decideAudioOutputReconcileAction(true, true, false, false, false, AudioStreamHealthState::Started) ==
            AudioOutputReconcileAction::RequestPause,
        "Healthy Started stream with shouldRun=false should RequestPause");
    expect(
        decideAudioOutputReconcileAction(true, false, false, false, true, AudioStreamHealthState::Open) ==
            AudioOutputReconcileAction::None,
        "Unready bundle must wait until ready");
}

void testControlResultClassification()
{
    using MelonDSAndroid::AudioStreamControlOp;
    using MelonDSAndroid::AudioStreamControlOutcome;
    using MelonDSAndroid::AudioStreamControlResult;
    using MelonDSAndroid::classifyAudioStreamControlResult;
    using MelonDSAndroid::kAudioOutputMaxInvalidStateRetries;

    expect(
        classifyAudioStreamControlResult(AudioStreamControlOp::RequestStart, AudioStreamControlResult::Ok, 0) ==
            AudioStreamControlOutcome::Done,
        "requestStart OK -> Done");

    // Bug 1B: non-OK errors on requestStart (e.g. from Paused stream) must recover instead of dropping.
    expect(
        classifyAudioStreamControlResult(AudioStreamControlOp::RequestStart, AudioStreamControlResult::ErrorDisconnected, 0) ==
            AudioStreamControlOutcome::RecreateStream,
        "requestStart ErrorDisconnected -> RecreateStream");
    expect(
        classifyAudioStreamControlResult(AudioStreamControlOp::RequestStart, AudioStreamControlResult::ErrorClosed, 0) ==
            AudioStreamControlOutcome::RecreateStream,
        "requestStart ErrorClosed -> RecreateStream");
    expect(
        classifyAudioStreamControlResult(AudioStreamControlOp::RequestStart, AudioStreamControlResult::OtherError, 0) ==
            AudioStreamControlOutcome::RecreateStream,
        "requestStart OtherError (e.g. ErrorInternal/ErrorTimeout) -> RecreateStream");

    // Transient ErrorInvalidState retries up to cap, then escalates to RecreateStream for start.
    expect(
        classifyAudioStreamControlResult(AudioStreamControlOp::RequestStart, AudioStreamControlResult::ErrorInvalidState, 0) ==
            AudioStreamControlOutcome::RetrySoon,
        "requestStart ErrorInvalidState attempt 0 -> RetrySoon");
    expect(
        classifyAudioStreamControlResult(
            AudioStreamControlOp::RequestStart,
            AudioStreamControlResult::ErrorInvalidState,
            kAudioOutputMaxInvalidStateRetries - 1) == AudioStreamControlOutcome::RetrySoon,
        "requestStart ErrorInvalidState below cap -> RetrySoon");
    expect(
        classifyAudioStreamControlResult(
            AudioStreamControlOp::RequestStart,
            AudioStreamControlResult::ErrorInvalidState,
            kAudioOutputMaxInvalidStateRetries) == AudioStreamControlOutcome::RecreateStream,
        "requestStart ErrorInvalidState at cap -> RecreateStream");

    // Bug 1C: requestPause ErrorInvalidState retries regardless of pre-call state (OBOE_FIX_FORCE_STARTING_TO_STARTED).
    expect(
        classifyAudioStreamControlResult(AudioStreamControlOp::RequestPause, AudioStreamControlResult::ErrorInvalidState, 0) ==
            AudioStreamControlOutcome::RetrySoon,
        "requestPause ErrorInvalidState -> RetrySoon");
    expect(
        classifyAudioStreamControlResult(
            AudioStreamControlOp::RequestPause,
            AudioStreamControlResult::ErrorInvalidState,
            kAudioOutputMaxInvalidStateRetries) == AudioStreamControlOutcome::GiveUp,
        "requestPause ErrorInvalidState at cap -> GiveUp");
    expect(
        classifyAudioStreamControlResult(AudioStreamControlOp::RequestPause, AudioStreamControlResult::ErrorDisconnected, 0) ==
            AudioStreamControlOutcome::RetireDeadStream,
        "requestPause ErrorDisconnected -> RetireDeadStream");
    expect(
        classifyAudioStreamControlResult(AudioStreamControlOp::RequestPause, AudioStreamControlResult::ErrorClosed, 0) ==
            AudioStreamControlOutcome::RetireDeadStream,
        "requestPause ErrorClosed -> RetireDeadStream");
}

void testSettingsUpdateHealthCheck()
{
    using MelonDSAndroid::AudioStreamHealthState;
    using MelonDSAndroid::shouldRecreateAudioStreamOnSettingsUpdate;

    // Healthy stream with unchanged latency/volume -> keep stream.
    expect(
        !shouldRecreateAudioStreamOnSettingsUpdate(true, false, AudioStreamHealthState::Paused, 0, 0, 256, 256),
        "Healthy Paused stream with unchanged settings should not recreate");

    // Bug 3: Disconnected / Closed / flagged stream with unchanged settings MUST recreate.
    expect(
        shouldRecreateAudioStreamOnSettingsUpdate(true, false, AudioStreamHealthState::Disconnected, 0, 0, 256, 256),
        "Disconnected stream on settings update must recreate even when latency/volume unchanged");
    expect(
        shouldRecreateAudioStreamOnSettingsUpdate(true, false, AudioStreamHealthState::Closed, 0, 0, 256, 256),
        "Closed stream on settings update must recreate even when latency/volume unchanged");
    expect(
        shouldRecreateAudioStreamOnSettingsUpdate(true, true, AudioStreamHealthState::Paused, 0, 0, 256, 256),
        "Stream flagged needsRecovery on settings update must recreate");

    // Missing stream or changed latency/volume -> recreate.
    expect(
        shouldRecreateAudioStreamOnSettingsUpdate(false, false, AudioStreamHealthState::Other, 0, 0, 256, 256),
        "Missing stream on settings update must recreate");
    expect(
        shouldRecreateAudioStreamOnSettingsUpdate(true, false, AudioStreamHealthState::Paused, 0, 1, 256, 256),
        "Changed latency must recreate");
    expect(
        shouldRecreateAudioStreamOnSettingsUpdate(true, false, AudioStreamHealthState::Paused, 0, 0, 256, 128),
        "Changed volume must recreate");
}

void testRecoveryBackoff()
{
    using MelonDSAndroid::AudioOutputRecoveryBackoff;
    using MelonDSAndroid::kAudioOutputMaxConsecutiveRecoveryFailures;

    AudioOutputRecoveryBackoff backoff;
    expect(backoff.canAttempt(), "Fresh backoff must allow attempts");
    expect(backoff.recordFailureAndNextDelayMs() == 50, "Failure 1 -> 50ms");
    expect(backoff.recordFailureAndNextDelayMs() == 100, "Failure 2 -> 100ms");
    expect(backoff.recordFailureAndNextDelayMs() == 250, "Failure 3 -> 250ms");
    expect(backoff.recordFailureAndNextDelayMs() == 500, "Failure 4 -> 500ms");
    expect(backoff.recordFailureAndNextDelayMs() == 1000, "Failure 5 -> 1000ms");
    while (backoff.failureCount() < kAudioOutputMaxConsecutiveRecoveryFailures)
    {
        expect(backoff.canAttempt(), "Should allow attempts below cap");
        expect(backoff.recordFailureAndNextDelayMs() == 1000, "Capped delay should stay 1000ms");
    }
    expect(!backoff.canAttempt(), "Backoff must stop attempting at failure cap");

    backoff.reset();
    expect(backoff.canAttempt() && backoff.failureCount() == 0, "Reset must restore attempts");
}
}

int main()
{
    testStreamAliveClassification();
    testReconcileDeadAndMissingStreams();
    testControlResultClassification();
    testSettingsUpdateHealthCheck();
    testRecoveryBackoff();

    if (failures != 0)
    {
        std::cerr << failures << " test(s) failed\n";
        return EXIT_FAILURE;
    }

    std::cout << "All AudioOutputReconcilePolicy tests passed\n";
    return EXIT_SUCCESS;
}
