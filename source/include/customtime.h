// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2025 Jibril Sharafi

#pragma once

#include <AdvancedLogger.h>
#include <Arduino.h>
#include <ArduinoJson.h>
#include <Preferences.h>

#include "constants.h"
#include "utils.h"
#include "unix_time.h"

// Public servers, asked after the default gateway: when it does not answer, or for a second
// opinion on what it answered (see ClockTrust) -
// NTP_SERVER_1 is a DNS-dependent public pool, NTP_SERVER_2 a raw IP so it still works if DNS fails.
#define NTP_SERVER_1 "pool.ntp.org"
#define NTP_SERVER_2 "162.159.200.1" // Cloudflare NTP server IP

#define TIME_SYNC_INTERVAL (60 * 60 * 1000)
#define TIME_SYNC_RETRY_IF_NOT_SYNCHED (60 * 1000)
#define TIME_SYNC_MAX_DISPUTE_RETRIES 5 // Early rounds while two sources disagree, then back to the regular interval
#define TIME_SYNC_CLAIM_TIMEOUT_SECONDS 60
#define TIME_SYNC_BOOT_WAIT (5 * 1000)
#define TIME_SYNC_BOOT_POLL_INTERVAL 50
#define NTP_ANSWER_TIMEOUT (10 * 1000) // lwIP waits up to 5 s (random) before it even sends the request
#define TIME_REFUSAL_WARNING_INTERVAL (24 * 60 * 60 * 1000) // A gateway that is always wrong is refused every hour

// PREFERENCES_NAMESPACE_TIME: the persisted time floor (see TimeFloor)
#define TIME_FLOOR_KEY "floor_s"

#define TIMESTAMP_FORMAT "%Y-%m-%d %H:%M:%S"
#define TIMESTAMP_ISO_FORMAT "%04d-%02d-%02dT%02d:%02d:%02d.%03ldZ" // ISO 8601 format with milliseconds
#define DATE_FORMAT "%Y-%m-%d"
#define DATE_ISO_FORMAT "%04d-%02d-%02d"

namespace CustomTime {
    bool begin();
    // No need to stop anything here since once it executes at the beginning, there is no other use for this

    // This function is called frequently from other functions, ensuring that we check and sync time if needed
    bool isTimeSynched();
    bool isNowCloseToHour(uint64_t toleranceMillis = 60000);
    bool isNowHourZero();

    uint64_t getUnixTime();
    uint64_t getUnixTimeMilliseconds();
    void getTimestampIso(char* buffer, size_t bufferSize);
    void getTimestampIsoRoundedToHour(char* buffer, size_t bufferSize);
    void getCurrentDateIso(char* buffer, size_t bufferSize);
    void getDateIsoOffset(char *outBuf, size_t outBufLen, int offsetDays);
    // UTC date of the nearest hour (+ offsetDays): the date an hourly save belongs to
    void getDateIsoOfNearestHour(char* buffer, size_t bufferSize, int offsetDays = 0);

    uint64_t getMillisecondsUntilNextHour();

    void timestampIsoFromUnix(time_t unix, char* buffer, size_t bufferSize);

    bool isUnixTimeValid(uint64_t unixTime, bool isMilliseconds = true);

    // Manual time sync for devices without internet connectivity. Only lowers the time floor
    // (TimeFloor::onManualSet); the build floor still applies after a reboot.
    bool setUnixTime(uint64_t unixSeconds);

    // The cloud's clock, from a response that took roundTripMillis since its request. It outranks
    // NTP (see ClockTrust). Safe from any task: applied at the next isTimeSynched().
    void onCloudTime(uint64_t unixSeconds, uint32_t roundTripMillis);

    // Where the clock comes from and what was last refused, for the info shadow
    void statusToJson(JsonObject json);

    // Forces the next sync check to run immediately. Called on interface failover:
    // the gateway-derived NTP server belongs to the old interface until then.
    void requestResync();

    // Writes a floor raised by an answer to NVS. Not done in isTimeSynched(), whose callers include
    // tasks with no stack budgeted for an NVS write: call it only from a task that already
    // writes Preferences at least as deep (the energy save task, so the persisted floor trails
    // by up to its interval, which only makes it more conservative).
    void persistPendingFloor();
}
