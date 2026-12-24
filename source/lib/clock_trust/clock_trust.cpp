// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2025 Jibril Sharafi

#include "clock_trust.h"

namespace ClockTrust {

const char* sourceName(Source source) {
    switch (source) {
        case Source::GATEWAY: return "gateway";
        case Source::POOL: return "pool";
        case Source::CLOUDFLARE: return "cloudflare";
        case Source::CLOUD: return "cloud";
        case Source::MANUAL: return "manual";
        default: return "none";
    }
}

const char* verificationName(Verification verification) {
    switch (verification) {
        case Verification::NTP: return "ntp";
        case Verification::CLOUD: return "cloud";
        default: return "none";
    }
}

bool agree(int64_t offsetMicrosA, int64_t offsetMicrosB) {
    int64_t difference = offsetMicrosA - offsetMicrosB;
    return difference <= AGREEMENT_TOLERANCE_MICROS && difference >= -AGREEMENT_TOLERANCE_MICROS;
}

Verification currentVerification(const State& state, uint32_t uptimeSeconds) {
    if (uptimeSeconds - state.verifiedAtSeconds > VERIFIED_LIFETIME_SECONDS) return Verification::NONE;
    return state.verification;
}

bool isDisputed(const State& state, uint32_t uptimeSeconds) {
    return state.heldSource != Source::NONE && currentVerification(state, uptimeSeconds) == Verification::NONE;
}

// Not the clock kept across a soft reset, which may come from the very source it would be
// compared with, nor a time typed in by the user
static bool _isWitness(Source source) {
    return source != Source::NONE && source != Source::MANUAL;
}

static bool _isPublicServer(Source source) {
    return source == Source::POOL || source == Source::CLOUDFLARE;
}

static void _verify(State& state, Verification verification, uint32_t uptimeSeconds) {
    state.verification = verification;
    state.verifiedAtSeconds = uptimeSeconds;
    state.heldSource = Source::NONE;
}

static void _setSource(State& state, Source source, uint32_t uptimeSeconds) {
    state.clockSource = source;
    state.clockSourceAtSeconds = uptimeSeconds;
}

static Decision _onAgreement(State& state, Source source, uint32_t uptimeSeconds) {
    if (source == Source::CLOUD) {
        // Not applied: its 1 s resolution is worse than what NTP already gave
        _verify(state, Verification::CLOUD, uptimeSeconds);
        return {false, true};
    }

    // Only a different source verifies the clock, or renews the verification: a gateway that
    // drifts slowly would otherwise drag the clock along with it forever
    Verification verification = currentVerification(state, uptimeSeconds);
    bool independent = _isWitness(state.clockSource) && state.clockSource != source;
    if (independent && verification != Verification::CLOUD) {
        verification = Verification::NTP;
        _verify(state, verification, uptimeSeconds);
    }
    _setSource(state, source, uptimeSeconds);
    if (verification == Verification::NONE) return {true, false}; // a dispute stays open
    state.heldSource = Source::NONE;
    return {true, true};
}

Decision onAnswer(State& state, Source source, int64_t answerOffsetMicros, bool clockValid,
                  int64_t clockOffsetMicros, uint32_t uptimeSeconds) {
    if (clockValid && agree(answerOffsetMicros, clockOffsetMicros)) return _onAgreement(state, source, uptimeSeconds);

    if (source == Source::CLOUD) {
        _verify(state, Verification::CLOUD, uptimeSeconds);
        _setSource(state, source, uptimeSeconds);
        return {true, true};
    }

    Verification verification = currentVerification(state, uptimeSeconds);
    bool seconded = state.heldSource != Source::NONE && state.heldSource != source &&
                    agree(answerOffsetMicros, state.heldOffsetMicros);
    bool onlyGateway = source == Source::GATEWAY && _isPublicServer(state.clockSource) &&
                       uptimeSeconds - state.clockSourceAtSeconds <= VERIFIED_LIFETIME_SECONDS;
    bool outranked = verification == Verification::CLOUD ||
                     (!seconded && (verification == Verification::NTP || onlyGateway));
    if (clockValid && outranked) {
        state.heldSource = source;
        state.heldOffsetMicros = answerOffsetMicros;
        return {false, false};
    }

    if (seconded) {
        _verify(state, Verification::NTP, uptimeSeconds);
    } else {
        state.verification = Verification::NONE;
        // The newer reading wins for now, and a third source decides between them
        state.heldSource = clockValid && _isWitness(state.clockSource) ? state.clockSource : Source::NONE;
        state.heldOffsetMicros = clockOffsetMicros;
    }
    _setSource(state, source, uptimeSeconds);
    return {true, seconded};
}

void onManualSet(State& state) {
    state = State{};
    state.clockSource = Source::MANUAL;
}

} // namespace ClockTrust
