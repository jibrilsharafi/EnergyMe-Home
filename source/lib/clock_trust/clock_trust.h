// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2025 Jibril Sharafi

#pragma once

#include <cstdint>

// Pure rules for which time source may step the clock. The time floor (TimeFloor) only
// stops answers from the past, so a single wrong answer in the future used to step the
// clock until the next hourly sync: the device then stamped an hour of data ~34 minutes
// ahead and the cloud dropped it (issue #305).
//
// The rule is that a verified clock is stepped only by something that outranks it:
//   1. the cloud's own time, received over the authenticated MQTT session;
//   2. two different NTP sources that agree with each other;
//   3. a single NTP source, only while nothing better has verified the clock. Even then the
//      gateway alone does not displace a public server: a router with a wrong clock is
//      asked first at every sync and would win each time.
// Verification lapses VERIFIED_LIFETIME_SECONDS after the last independent agreement, so a
// clock that drifted, or was verified wrongly, can always be corrected.
//
// Times are offsets, unix time minus uptime in microseconds: two readings taken at
// different moments of the same boot compare directly.
//
// src/customtime.cpp owns the state and the clock; the rules live only here so they are
// host-tested (test/test_clock_trust).
namespace ClockTrust {

enum class Source : uint8_t {
    NONE, // clock never set in this boot (it may still be valid, kept across a soft reset)
    GATEWAY,
    POOL,
    CLOUDFLARE,
    CLOUD,
    MANUAL
};

enum class Verification : uint8_t { NONE, NTP, CLOUD };

// How far apart two readings may be and still agree. Covers a slow NTP round trip, which
// lwIP does not compensate, and the 1 s resolution of the cloud time.
constexpr int64_t AGREEMENT_TOLERANCE_MICROS = 10LL * 1000000LL;

constexpr uint32_t VERIFIED_LIFETIME_SECONDS = 24UL * 60UL * 60UL;

struct State {
    Source clockSource = Source::NONE;
    uint32_t clockSourceAtSeconds = 0; // uptime of the last answer of clockSource
    Verification verification = Verification::NONE;
    uint32_t verifiedAtSeconds = 0; // uptime of the last independent agreement

    // The reading that lost against the clock: a second source agreeing with it wins
    Source heldSource = Source::NONE; // NONE: nothing held
    int64_t heldOffsetMicros = 0;
};

struct Decision {
    bool apply;   // set the clock to the answer
    bool settled; // no need to ask another source now
};

const char* sourceName(Source source);
const char* verificationName(Verification verification);

bool agree(int64_t offsetMicrosA, int64_t offsetMicrosB);

// The verification still in force at this uptime
Verification currentVerification(const State& state, uint32_t uptimeSeconds);

// Two unverified sources disagree and no third one has decided between them: worth asking
// again soon instead of at the next regular sync
bool isDisputed(const State& state, uint32_t uptimeSeconds);

// An answer from a source, compared with the running clock (clockOffsetMicros, ignored
// when clockValid is false). The caller has already checked it against the time floor.
Decision onAnswer(State& state, Source source, int64_t answerOffsetMicros, bool clockValid,
                  int64_t clockOffsetMicros, uint32_t uptimeSeconds);

// The user set the clock by hand: nothing has verified it
void onManualSet(State& state);

} // namespace ClockTrust
