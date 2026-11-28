#ifndef TIME_POLICY_H
#define TIME_POLICY_H

#include <stdint.h>

// Wrap-safe helpers for 32-bit millis() timestamps (rollover every ~49.7 days).
// Pure, no Arduino dependency, covered by test_time_policy.

// Milliseconds elapsed since `since`, correct across a wrap of `now`.
inline uint32_t elapsedMs(uint32_t now, uint32_t since) {
    return (uint32_t)(now - since);
}

// True once `now` has reached `deadline` (deadline = start + interval, itself
// allowed to have wrapped). Valid while the deadline is less than ~24.8 days
// away in either direction. A plain `now < deadline` is wrong near the wrap:
// the deadline wraps to a tiny value and the wait is skipped.
inline bool deadlineReached(uint32_t now, uint32_t deadline) {
    return (int32_t)(now - deadline) >= 0;
}

// A mute/timer armed at `start` for `durationMs` (0 = not armed) is still
// running. Callers must also clear the arming once this turns false, or
// elapsedMs aliases after 49.7 days and the timer silently re-arms.
inline bool timerRunning(uint32_t now, uint32_t start, uint32_t durationMs) {
    return durationMs > 0 && elapsedMs(now, start) < durationMs;
}

// One-shot latch for "startup grace over" checks of the form
// `now - boot > graceMs`. Without the latch the condition turns false again for
// graceMs after the 49.7-day wrap (elapsed restarts near 0) and whatever it
// gates (DMS, soft recovery) is silently disabled. Call once per loop pass so
// it is sampled inside the first grace window; `done` is never cleared.
inline bool startupGraceDone(bool& done, uint32_t now, uint32_t bootMs, uint32_t graceMs) {
    if (!done && elapsedMs(now, bootMs) > graceMs) done = true;
    return done;
}

#endif
