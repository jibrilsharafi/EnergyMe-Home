// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2025 Jibril Sharafi

#include <atomic>
#include <sys/time.h>
#include "esp_sntp.h"
#include "esp_timer.h"

#include "customtime.h"
#include "clock_trust.h"
#include "customnet.h"
#include "duration_format.h"
#include "shadow.h"
#include "time_floor.h"
#include "unix_time.h"

#if __has_include("git_rev.h")
#include "git_rev.h"
#endif
#ifndef GIT_COMMIT_UNIX_TIME
#define GIT_COMMIT_UNIX_TIME 0ULL
#endif

namespace CustomTime {
    // Static variables to maintain state
    static std::atomic<bool> _begun{false};
    static std::atomic<bool> _clockWasValid{false}; // logs the first valid reading once; the state is the clock itself
    static std::atomic<uint32_t> _syncClaimedAt{0}; // uptime + 1 of the task doing the sync work; 0: free
    static uint64_t _lastSyncAttempt = 0;

    // Backing storage for the gateway server string passed into configTime(); must
    // outlive the call (static, not stack-local) since the SNTP client only stores
    // the pointer it is given, not a copy.
    static char _gatewayNtpServer[IP_ADDRESS_BUFFER_SIZE];

    // Time floor state (see TimeFloor), raised by the holder of the sync claim and
    // lowered by a manual set on another task. The raise is persisted later, from a task with
    // the stack for an NVS write (persistPendingFloor).
    static std::atomic<uint32_t> _floorSeconds{static_cast<uint32_t>(GIT_COMMIT_UNIX_TIME)};
    static std::atomic<uint32_t> _anchorSeconds{static_cast<uint32_t>(GIT_COMMIT_UNIX_TIME)}; // TimeFloor::ceiling
    static std::atomic<uint32_t> _pendingFloorPersist{0}; // 0: nothing to persist
    static uint64_t _lastFloorWarningMillis = 0;          // 0: never warned

    // Time answers, handed from where they arrive (the lwIP tcpip thread, the MQTT task) to
    // whichever task polls isTimeSynched(), which decides and sets the clock. Kept as unix time
    // minus uptime, so the wait in between costs no accuracy.
    struct TimeAnswer {
        bool pending;
        uint64_t unixSeconds;
        int64_t offsetMicros;
    };
    static portMUX_TYPE _answerMux = portMUX_INITIALIZER_UNLOCKED;
    static TimeAnswer _ntpAnswer = {};
    static TimeAnswer _cloudAnswer = {};
    static std::atomic<bool> _manualSetPending{false};

    // One source at a time, in this order, until ClockTrust is settled or all were asked. lwIP
    // only ever knows the one being asked: given more it moves between them by itself, and an
    // answer could not be attributed to its source.
    static constexpr ClockTrust::Source NTP_SOURCES[] = {
        ClockTrust::Source::GATEWAY, ClockTrust::Source::POOL, ClockTrust::Source::CLOUDFLARE};
    static constexpr uint8_t NTP_SOURCE_COUNT = sizeof(NTP_SOURCES) / sizeof(NTP_SOURCES[0]);

    // Touched only by the holder of the sync claim
    static ClockTrust::State _trust;
    static uint8_t _nextSourceIndex = NTP_SOURCE_COUNT; // NTP_SOURCE_COUNT: no more sources to ask
    static ClockTrust::Source _askedSource = ClockTrust::Source::NONE;
    static uint64_t _lastQueryMillis = 0;
    static uint8_t _disputeRetries = 0; // early rounds since the sources last agreed
    static uint64_t _lastRefusalWarningMillis = 0; // 0: never warned

    // What the info shadow reports, copied out so that the MQTT task never reads _trust
    struct ClockStatus {
        ClockTrust::Source source;
        ClockTrust::Verification verification;
        bool cloudSkewKnown;
        int32_t cloudSkewSeconds; // clock minus cloud time at the last check, before any correction
        ClockTrust::Source refusedSource; // NONE: no answer refused in this boot
        int32_t refusedSkewSeconds;
        uint64_t refusedAtUnix;
    };
    static portMUX_TYPE _statusMux = portMUX_INITIALIZER_UNLOCKED;
    static ClockStatus _status = {};

    static uint32_t _uptimeSeconds() {
        return static_cast<uint32_t>(esp_timer_get_time() / 1000000LL);
    }

    static int64_t _clockOffsetMicros() {
        struct timeval tv;
        gettimeofday(&tv, NULL);
        return (int64_t)tv.tv_sec * 1000000LL + (int64_t)tv.tv_usec - esp_timer_get_time();
    }

    static bool _isClockValid();
    static void _checkAndSyncTime();

    static void _persistFloor(uint32_t floorSeconds) {
        Preferences preferences;
        if (!preferences.begin(PREFERENCES_NAMESPACE_TIME, false)) {
            LOG_ERROR("Failed to open preferences namespace: %s", PREFERENCES_NAMESPACE_TIME);
            return;
        }
        if (preferences.putUInt(TIME_FLOOR_KEY, floorSeconds) == 0) {
            LOG_ERROR("Failed to persist the time floor %llu", (uint64_t)floorSeconds);
        }
        preferences.end();
    }

    static uint32_t _loadPersistedFloor() {
        Preferences preferences;
        if (!preferences.begin(PREFERENCES_NAMESPACE_TIME, true)) return 0;
        uint32_t floorSeconds = preferences.getUInt(TIME_FLOOR_KEY, 0);
        preferences.end();
        return floorSeconds;
    }

    bool begin() {
        uint32_t persistedFloor = _loadPersistedFloor();
        uint32_t bootFloor = TimeFloor::effective(GIT_COMMIT_UNIX_TIME, persistedFloor);
        _floorSeconds.store(bootFloor);
        _anchorSeconds.store(bootFloor);
        LOG_DEBUG("Time floor %llu (build %llu, persisted %llu)",
                  (uint64_t)bootFloor, (uint64_t)GIT_COMMIT_UNIX_TIME, (uint64_t)persistedFloor);

        // Initial sync attempt. Waiting here is fine: the setup task is not on the task watchdog.
        // Without a network the request stays pending, for the tasks that poll isTimeSynched().
        requestResync();
        uint64_t startMillis = millis64();
        do {
            _checkAndSyncTime();
            if (_isClockValid()) break;
            delay(TIME_SYNC_BOOT_POLL_INTERVAL);
        } while (millis64() - startMillis < TIME_SYNC_BOOT_WAIT);

        _begun.store(true);
        return isTimeSynched();
    }

    // Derived from the clock on every call. Both clock setters (_handleAnswer, setUnixTime)
    // keep it in the valid range, so once valid it stays valid. False before begin(): the
    // clock kept across a soft reset is valid too, and the tasks started before begin() would
    // otherwise trust it before NTP has even been configured.
    bool isTimeSynched() {
        if (!_begun.load()) return false;
        _checkAndSyncTime();

        bool valid = _isClockValid();
        if (valid && !_clockWasValid.exchange(true)) LOG_INFO("Time synchronized");
        return valid;
    }

    bool isNowCloseToHour(uint64_t toleranceMillis) {
        uint64_t millisFromHour = UnixTime::millisFromNearestUtcHour(getUnixTimeMilliseconds());
        char toleranceHuman[DURATION_FORMAT_BUFFER_SIZE], fromHourHuman[DURATION_FORMAT_BUFFER_SIZE];
        DurationFormat::humanizeDuration(toleranceMillis, toleranceHuman, sizeof(toleranceHuman));
        DurationFormat::humanizeDuration(millisFromHour, fromHourHuman, sizeof(fromHourHuman));
        if (millisFromHour <= toleranceMillis) {
            LOG_DEBUG("Current time is %s from the nearest UTC hour (within %s)", fromHourHuman, toleranceHuman);
            return true;
        }
        LOG_DEBUG("Current time is not close to any UTC hour (%s away)", fromHourHuman);
        return false;
    }

    // True when the nearest UTC hour (the one the hourly save is stamped with) is 00
    bool isNowHourZero() {
        return UnixTime::nearestUtcHourSeconds(getUnixTime()) % 86400ULL == 0;
    }

    uint64_t getUnixTime() {
        struct timeval tv;
        gettimeofday(&tv, NULL);
        return (uint64_t)(tv.tv_sec);
    }

    uint64_t getUnixTimeMilliseconds() {
        struct timeval tv;
        gettimeofday(&tv, NULL);
        return tv.tv_sec * 1000LL + (tv.tv_usec / 1000LL);
    }

    void getTimestamp(char* buffer, size_t bufferSize) {
        struct timeval tv;
        gettimeofday(&tv, NULL);
        
        struct tm timeinfo;
        localtime_r(&tv.tv_sec, &timeinfo);
        strftime(buffer, bufferSize, TIMESTAMP_FORMAT, &timeinfo);
    }

    void getTimestampIso(char* buffer, size_t bufferSize) {
        struct timeval tv;
        gettimeofday(&tv, NULL);
        
        struct tm utc_tm;
        gmtime_r(&tv.tv_sec, &utc_tm);
        int32_t milliseconds = tv.tv_usec / 1000;
        
        snprintf(buffer, bufferSize, TIMESTAMP_ISO_FORMAT,
                utc_tm.tm_year + 1900,
                utc_tm.tm_mon + 1,
                utc_tm.tm_mday,
                utc_tm.tm_hour,
                utc_tm.tm_min,
                utc_tm.tm_sec,
                milliseconds);
    }

    void getTimestampIsoRoundedToHour(char* buffer, size_t bufferSize) {
        time_t rounded = (time_t)UnixTime::nearestUtcHourSeconds(getUnixTime());
        struct tm utc_tm;
        gmtime_r(&rounded, &utc_tm);

        snprintf(buffer, bufferSize, TIMESTAMP_ISO_FORMAT,
                utc_tm.tm_year + 1900,
                utc_tm.tm_mon + 1,
                utc_tm.tm_mday,
                utc_tm.tm_hour,
                utc_tm.tm_min,
                utc_tm.tm_sec,
                uint32_t(0)); // No milliseconds in rounded timestamp. Cast needed to match format specifier
    }

    void getDateIsoOfNearestHour(char* buffer, size_t bufferSize, int offsetDays) {
        time_t rounded = (time_t)UnixTime::nearestUtcHourSeconds(getUnixTime()) + (time_t)offsetDays * 86400;
        struct tm utc_tm;
        gmtime_r(&rounded, &utc_tm);
        snprintf(buffer, bufferSize, DATE_ISO_FORMAT, utc_tm.tm_year + 1900, utc_tm.tm_mon + 1, utc_tm.tm_mday);
    }

    void timestampFromUnix(time_t unixSeconds, char* buffer, size_t bufferSize) {
        struct tm timeinfo;
        localtime_r(&unixSeconds, &timeinfo);
        strftime(buffer, bufferSize, TIMESTAMP_FORMAT, &timeinfo);
    }

    void timestampIsoFromUnix(time_t unixSeconds, char* buffer, size_t bufferSize) {
        struct tm utc_tm;
        gmtime_r(&unixSeconds, &utc_tm);
        int32_t milliseconds = 0; // No milliseconds in time_t
        
        snprintf(buffer, bufferSize, TIMESTAMP_ISO_FORMAT,
                utc_tm.tm_year + 1900,
                utc_tm.tm_mon + 1,
                utc_tm.tm_mday,
                utc_tm.tm_hour,
                utc_tm.tm_min,
                utc_tm.tm_sec,
                milliseconds);
    }

    void getDate(char* buffer, size_t bufferSize) {
        struct timeval tv;
        gettimeofday(&tv, NULL);
        
        struct tm timeinfo;
        localtime_r(&tv.tv_sec, &timeinfo);
        strftime(buffer, bufferSize, DATE_FORMAT, &timeinfo);
    }

    void getCurrentDateIso(char* buffer, size_t bufferSize) {
        struct timeval tv;
        gettimeofday(&tv, NULL);
        
        struct tm utc_tm;
        gmtime_r(&tv.tv_sec, &utc_tm);
        
        snprintf(buffer, bufferSize, DATE_ISO_FORMAT,
                utc_tm.tm_year + 1900,
                utc_tm.tm_mon + 1,
                utc_tm.tm_mday
            );
    }

    void getDateIsoOffset(char *outBuf, size_t outBufLen, int offsetDays) {
        time_t now;
        time(&now);
        now += (time_t)offsetDays * 86400; // offset in seconds

        struct tm tm;
        gmtime_r(&now, &tm); // UTC time

        snprintf(
            outBuf, outBufLen, DATE_ISO_FORMAT, 
            tm.tm_year + 1900, 
            tm.tm_mon + 1, 
            tm.tm_mday
        );
    }

    uint64_t getMillisecondsUntilNextHour() {
        return UnixTime::millisUntilNextUtcHour(getUnixTimeMilliseconds());
    }

    bool isUnixTimeValid(uint64_t unixTime, bool isMilliseconds) {
        return UnixTime::isValid(unixTime, isMilliseconds);
    }

    bool setUnixTime(uint64_t unixSeconds) {
        if (!isUnixTimeValid(unixSeconds, false)) {
            LOG_WARNING("Invalid Unix time provided: %llu", unixSeconds);
            return false;
        }

        // Lower-only (TimeFloor::onManualSet). Clear a queued sync persist first so it cannot land
        // in NVS after this one. A persist already in flight still can, but it is capped at the
        // ceiling, so at worst it undoes a voluntary lowering of a correct floor.
        _pendingFloorPersist.store(0);
        TimeFloor::ManualOutcome outcome =
            TimeFloor::onManualSet(_floorSeconds.load(), _anchorSeconds.load(), _uptimeSeconds(), unixSeconds);
        _anchorSeconds.store(outcome.anchor);
        _floorSeconds.store(outcome.floor);
        _persistFloor(outcome.floor);

        struct timeval tv;
        tv.tv_sec = (time_t)unixSeconds;
        tv.tv_usec = 0;
        
        if (settimeofday(&tv, NULL) != 0) {
            LOG_ERROR("Failed to set system time");
            return false;
        }
        _manualSetPending.store(true);

        LOG_INFO("Time manually synchronized: %llu (time floor %llu)", unixSeconds, (uint64_t)outcome.floor);
        return true;
    }

    static void _postAnswer(TimeAnswer& slot, uint64_t unixSeconds, int64_t offsetMicros) {
        portENTER_CRITICAL(&_answerMux);
        slot = {true, unixSeconds, offsetMicros};
        portEXIT_CRITICAL(&_answerMux);
    }

    static bool _takeAnswer(TimeAnswer& slot, TimeAnswer& answer) {
        portENTER_CRITICAL(&_answerMux);
        answer = slot;
        slot.pending = false;
        portEXIT_CRITICAL(&_answerMux);
        return answer.pending;
    }

    void onCloudTime(uint64_t unixSeconds, uint32_t roundTripMillis) {
        if (!isUnixTimeValid(unixSeconds, false)) {
            LOG_DEBUG("Ignoring invalid cloud time %llu", unixSeconds);
            return;
        }
        // Sent somewhere within the round trip and truncated to the second: take the middle of both
        int64_t nowMicros = (int64_t)unixSeconds * 1000000LL + 500000LL + (int64_t)roundTripMillis * 500LL;
        _postAnswer(_cloudAnswer, unixSeconds, nowMicros - esp_timer_get_time());
    }

    // Reads the gateway fresh every time so a DHCP renewal, static IP change, interface
    // failover (ETH<->STA on Pro), or reconnect to a different network is picked up with no
    // stale state.
    static void _askNtp(ClockTrust::Source source) {
        const char* server = NTP_SERVER_1;
        if (source == ClockTrust::Source::GATEWAY) {
            IPAddress gateway = (CustomEth::activeInterface() == InterfaceArbitration::Interface::ETHERNET)
                                    ? ETH.gatewayIP()
                                    : WiFi.gatewayIP();
            snprintf(_gatewayNtpServer, sizeof(_gatewayNtpServer), "%s", gateway.toString().c_str());
            server = _gatewayNtpServer;
        } else if (source == ClockTrust::Source::CLOUDFLARE) {
            server = NTP_SERVER_2;
        }
        configTime(0, 0, server);

        // configTime() closed the old socket, so anything still here came from the previous source
        TimeAnswer stale;
        _takeAnswer(_ntpAnswer, stale);
        _askedSource = source;
        _lastQueryMillis = millis64();
        LOG_DEBUG("Asked the time to %s (%s)", ClockTrust::sourceName(source), server);
    }

    // A flag rather than zeroing _lastSyncAttempt: that only reads as "due" once the uptime
    // itself exceeds the sync interval, so a failover in the first hour kept the old gateway
    // as the NTP server. Set from the eth task, consumed here: a single-byte store.
    static volatile bool _resyncRequested = false;

    void requestResync() {
        _resyncRequested = true;
    }

    void persistPendingFloor() {
        uint32_t pendingFloor = _pendingFloorPersist.exchange(0);
        if (pendingFloor != 0) _persistFloor(pendingFloor);
    }

    // Rate limit for the warnings a persistently wrong source would repeat at every sync
    static bool _isWarningDue(uint64_t& lastWarningMillis, uint64_t intervalMillis) {
        uint64_t now = millis64();
        if (lastWarningMillis != 0 && now - lastWarningMillis < intervalMillis) return false;
        lastWarningMillis = now;
        return true;
    }

    static void _logFloorRejection(ClockTrust::Source source, uint64_t candidate, uint32_t floorSeconds) {
        const char* name = ClockTrust::sourceName(source);
        if (!_isWarningDue(_lastFloorWarningMillis, TIME_SYNC_INTERVAL)) {
            LOG_DEBUG("Rejected time %llu from %s (time floor %llu)", candidate, name, (uint64_t)floorSeconds);
        } else if (TimeFloor::isZeroTransmitArtifact(candidate)) {
            LOG_WARNING("Rejected time %llu from %s: zero transmit timestamp (unsynchronized server). Keeping the current clock",
                        candidate, name);
        } else if (!isUnixTimeValid(candidate, false)) {
            LOG_WARNING("Rejected time %llu from %s: outside the valid range. Keeping the current clock", candidate, name);
        } else {
            LOG_WARNING("Rejected time %llu from %s: more than %d s before the time floor %llu. Keeping the current clock",
                        candidate, name, TIME_FLOOR_TOLERANCE_SECONDS, (uint64_t)floorSeconds);
        }
    }

    static bool _setClock(int64_t offsetMicros) {
        int64_t nowMicros = offsetMicros + esp_timer_get_time();
        struct timeval tv;
        tv.tv_sec = (time_t)(nowMicros / 1000000LL);
        tv.tv_usec = (suseconds_t)(nowMicros % 1000000LL);
        return settimeofday(&tv, NULL) == 0;
    }

    static void _updateStatus(ClockTrust::Verification verification) {
        portENTER_CRITICAL(&_statusMux);
        _status.source = _trust.clockSource;
        _status.verification = verification;
        portEXIT_CRITICAL(&_statusMux);
    }

    // Decides on one answer and sets the clock. Returns true when no other source is needed.
    static bool _handleAnswer(ClockTrust::Source source, const TimeAnswer& answer) {
        uint32_t floorSeconds = _floorSeconds.load();
        TimeFloor::AnswerOutcome outcome =
            TimeFloor::onAnswer(floorSeconds, _anchorSeconds.load(), _uptimeSeconds(), answer.unixSeconds,
                                TIME_FLOOR_TOLERANCE_SECONDS);
        if (!outcome.accept) {
            _logFloorRejection(source, answer.unixSeconds, floorSeconds);
            return false;
        }

        bool clockValid = _isClockValid();
        int64_t clockOffset = _clockOffsetMicros();
        int64_t stepSeconds = (answer.offsetMicros - clockOffset) / 1000000LL;
        ClockTrust::Source previousSource = _trust.clockSource;

        ClockTrust::Decision decision =
            ClockTrust::onAnswer(_trust, source, answer.offsetMicros, clockValid, clockOffset, _uptimeSeconds());
        ClockTrust::Verification verification = ClockTrust::currentVerification(_trust, _uptimeSeconds());
        bool agreed = clockValid && ClockTrust::agree(answer.offsetMicros, clockOffset);
        bool refused = !decision.apply && !agreed;

        if (decision.apply) {
            if (!_setClock(answer.offsetMicros)) LOG_ERROR("Failed to set system time");
            if (outcome.floor != floorSeconds) {
                _floorSeconds.store(outcome.floor);
                _pendingFloorPersist.store(outcome.floor);
            }
        }

        if (decision.settled) _disputeRetries = 0;

        // Against what was last reported, so a verification that lapsed in between shows too
        bool report = verification != _status.verification;
        _updateStatus(verification);
        uint64_t nowUnix = getUnixTime();
        portENTER_CRITICAL(&_statusMux);
        if (source == ClockTrust::Source::CLOUD && clockValid) {
            // Also when the skew is gone, so the shadow does not keep showing a corrected one
            report |= !ClockTrust::agree(_status.cloudSkewSeconds * 1000000LL, -stepSeconds * 1000000LL);
            _status.cloudSkewKnown = true;
            _status.cloudSkewSeconds = (int32_t)-stepSeconds;
        }
        if (refused) {
            _status.refusedSource = source;
            _status.refusedSkewSeconds = (int32_t)stepSeconds;
            _status.refusedAtUnix = nowUnix;
        }
        portEXIT_CRITICAL(&_statusMux);

        const char* name = ClockTrust::sourceName(source);
        if (refused) {
            if (_isWarningDue(_lastRefusalWarningMillis, TIME_REFUSAL_WARNING_INTERVAL)) {
                LOG_WARNING("Ignored the time from %s: %+lld s from the current clock (set by %s, verified by %s)", name,
                            stepSeconds, ClockTrust::sourceName(_trust.clockSource), ClockTrust::verificationName(verification));
                report = true;
            } else {
                LOG_DEBUG("Ignored the time from %s: %+lld s from the current clock", name, stepSeconds);
            }
        } else if (clockValid && !agreed) {
            // A clock kept across a reset is expected to be off until the first answer
            if (previousSource == ClockTrust::Source::NONE) {
                LOG_INFO("Clock corrected by %+lld s after the restart (%s)", stepSeconds, name);
            } else {
                LOG_WARNING("Clock stepped by %+lld s: set by %s, was set by %s", stepSeconds, name,
                            ClockTrust::sourceName(previousSource));
                report = true;
            }
        }
        if (report) Shadow::requestReport("info");
        return decision.settled;
    }

    void statusToJson(JsonObject json) {
        portENTER_CRITICAL(&_statusMux);
        ClockStatus status = _status;
        portEXIT_CRITICAL(&_statusMux);

        json["source"] = ClockTrust::sourceName(status.source);
        json["verified_by"] = ClockTrust::verificationName(status.verification);
        if (status.cloudSkewKnown) json["cloud_skew_s"] = status.cloudSkewSeconds;
        if (status.refusedSource != ClockTrust::Source::NONE) {
            JsonObject refused = json["last_refused"].to<JsonObject>();
            refused["source"] = ClockTrust::sourceName(status.refusedSource);
            refused["skew_s"] = status.refusedSkewSeconds;
            refused["unix"] = status.refusedAtUnix;
        }
    }

    static bool _isClockValid() {
        time_t now;
        time(&now);
        return isUnixTimeValid((uint64_t)now, false);
    }

    // Never waits: this runs on caller tasks, including async_tcp, which is on the 5 s task
    // watchdog. _askNtp() only kicks SNTP; the answer lands asynchronously (sntp_sync_time)
    // and is handled on a later call.
    static void _checkAndSyncTime() {
        // One task at a time: the round and the trust state belong to the holder. A busy caller
        // just returns; the holder does the work. Nothing below waits, so a claim this old was
        // left by a task deleted while holding it.
        uint32_t holder = _syncClaimedAt.load();
        uint32_t claim = _uptimeSeconds() + 1; // read after the holder's, so it is never the older one
        if (holder != 0 && claim - holder < TIME_SYNC_CLAIM_TIMEOUT_SECONDS) return;
        if (!_syncClaimedAt.compare_exchange_strong(holder, claim)) return;

        if (_manualSetPending.exchange(false)) {
            ClockTrust::onManualSet(_trust);
            _updateStatus(ClockTrust::Verification::NONE);
            Shadow::requestReport("info");
        }

        uint64_t currentTime = millis64();
        bool askNext = currentTime - _lastQueryMillis >= (uint64_t)NTP_ANSWER_TIMEOUT;

        TimeAnswer answer;
        if (_takeAnswer(_cloudAnswer, answer)) _handleAnswer(ClockTrust::Source::CLOUD, answer);
        if (_takeAnswer(_ntpAnswer, answer)) {
            if (_handleAnswer(_askedSource, answer)) _nextSourceIndex = NTP_SOURCE_COUNT;
            else askNext = true;
        }

        // Either enough time has passed since last sync, or it failed or left the sources in
        // disagreement and we retry earlier
        bool isTimeToSync = (currentTime - _lastSyncAttempt >= (uint64_t)TIME_SYNC_INTERVAL);
        bool isDisputed = _disputeRetries < TIME_SYNC_MAX_DISPUTE_RETRIES && ClockTrust::isDisputed(_trust, _uptimeSeconds());
        bool needToRetry = (!_isClockValid() || isDisputed) && (currentTime - _lastSyncAttempt >= (uint64_t)TIME_SYNC_RETRY_IF_NOT_SYNCHED);
        bool startRound = isTimeToSync || needToRetry || _resyncRequested;
        if (!startRound && !(askNext && _nextSourceIndex < NTP_SOURCE_COUNT)) {
            _syncClaimedAt.store(0);
            return;
        }

        // Link only, no internet probe: it blocked every caller for up to 3 s when the uplink was
        // down, and a gateway-only LAN can still answer NTP.
        if (CustomNet::isFullyConnected(false)) {
            if (startRound) {
                _resyncRequested = false;
                _lastSyncAttempt = currentTime;
                _nextSourceIndex = 0;
                if (isDisputed) _disputeRetries++;
            }
            _askNtp(NTP_SOURCES[_nextSourceIndex++]);
        }
        _syncClaimedAt.store(0);
    }
};

// Replaces the weak default in ESP-IDF components/lwip/apps/sntp/sntp.c (esp_sntp.h documents
// the override), which steps the clock to whatever a server answers. Runs on the lwIP tcpip
// thread (4 KB stack, core lock held): it only hands the answer over.
extern "C" void sntp_sync_time(struct timeval *tv) {
    int64_t unixMicros = (int64_t)tv->tv_sec * 1000000LL + (int64_t)tv->tv_usec;
    CustomTime::_postAnswer(CustomTime::_ntpAnswer, (uint64_t)tv->tv_sec, unixMicros - esp_timer_get_time());
}
