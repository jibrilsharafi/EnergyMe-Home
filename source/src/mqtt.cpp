// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2025 Jibril Sharafi

#include "mqtt.h"
#include "setupcheck.h"
#include "issueregistry.h"
#include "bootrecovery.h"
#include "crashmonitor.h"
#include "shadow.h"
#include "rollback_logic.h"
#include "shadow_logic.h"

static_assert(SHA256_HEX_BUFFER_SIZE == RollbackLogic::SHA256_HEX_LEN + 1,
              "sha256 hex buffers are sized by constants.h but indexed by rollback_logic's length");
#include "taskprofiler.h"
#include "duration_format.h"
#include "log_condenser.h"
#include "mqtt_grid_schedule.h"
#include "mqtt_energy_publish_gate.h"
#include "crash_archive_policy.h"
#include "backoff_schedule.h"
#include "app_image_descriptor.h"
#include "ota_keys.h"
#include "ota_signature.h"
#include "sha256_hex.h"
#include "gateway.h"
#include "tunnel.h"
#include "collector.h"
#include "mbedtls/base64.h"
#include "mbedtls/sha256.h"
#include "mbedtls/pk.h"
#include "mbedtls/md.h"
#include <algorithm>

namespace Mqtt
{
    static TaskHeartbeat _mqttHeartbeat;

    // Static variables
    // ================
    // ================
    
    // MQTT client objects
    static espMqttClientInternals::ClientSecureSync _net;
    static ReliableMqtt _clientMqtt(_net); // The MQTT task's; the OTA tasks only publish their job status
    static PublishMqtt _publishMqtt;

    // FreeRTOS queues
    static QueueHandle_t _logQueue = nullptr;
    static QueueHandle_t _meterQueue = nullptr;
    static QueueHandle_t _gridQueue = nullptr;
    static QueueHandle_t _alarmQueue = nullptr;

    // Static queue structures and storage for PSRAM
    static StaticQueue_t _logQueueStruct;
    static StaticQueue_t _meterQueueStruct;
    static StaticQueue_t _gridQueueStruct;
    static StaticQueue_t _alarmQueueStruct;
    static uint8_t* _logQueueStorage = nullptr;
    static uint8_t* _meterQueueStorage = nullptr;
    static uint8_t* _gridQueueStorage = nullptr;
    static uint8_t* _alarmQueueStorage = nullptr;

    // Held cloud log lines. Touched only by pushLog(), so only by the AdvancedLogger task: no lock.
    static LogCondenser::State _logCondenser;
    static LogEntry* _heldLogs = nullptr; // PSRAM, last held line of each slot
    static volatile bool _releaseHeldLogs = false; // Set by the restart task

    // Connection attempt tracking
    static uint32_t _mqttConnectionAttempt = 0;
    static uint64_t _nextMqttConnectionAttemptMillis = 0;
    static volatile bool _cloudAnswered = false; // An answer with the jobs arrived since the last supervise()

    // Set from other tasks on interface failover; consumed by _handleConnectedState.
    static volatile bool _reconnectRequested = false;

    void requestReconnect() {
        _reconnectRequested = true;
    }

#ifdef ENV_DEV
    static volatile uint32_t _simulatedOutageUntilSeconds = 0; // Uptime seconds; 32-bit so the cross-task read cannot tear

    void simulateCloudOutage(uint32_t seconds) {
        _simulatedOutageUntilSeconds = seconds == 0 ? 0 : (uint32_t)(millis64() / 1000) + seconds;
        if (seconds > 0) _reconnectRequested = true;
        LOG_WARNING("Simulated cloud outage %s (%lu s)", seconds > 0 ? "started" : "ended", (unsigned long)seconds);
    }

    static bool _isSimulatedOutage() {
        uint32_t until = _simulatedOutageUntilSeconds;
        return until != 0 && (uint32_t)(millis64() / 1000) < until;
    }
#endif

    // Connection state fact for the issue registry, updated once per task loop
    // (the registry tick must not call _clientMqtt.online(): it would wait for a whole connect in progress)
    static volatile bool _lastConnectedState = false;

    // Last publish timestamps
    static uint64_t _lastMillisMeterPublished = 0;
    static uint64_t _lastMillisSystemDynamicPublished = 0;
    static uint64_t _lastMillisStatisticsPublished = 0;
    static uint64_t _lastMillisCrashPublished = 0;

    // Next grid publish deadline (unix seconds, wall-clock aligned); 0 = not yet scheduled
    static uint64_t _nextGridPublishUnixSecond = 0;
    // Next energy publish deadline (unix seconds, wall-clock aligned); 0 = not yet scheduled
    static uint64_t _nextEnergyPublishUnixSecond = 0;
    static uint64_t _nextJobsRequestMillis = 0; // 0: due now
    // Boundary of the last energy snapshot handed to the MQTT client, and so of the one in flight
    static uint64_t _lastLiveEnergyBoundaryUnixSecond = 0;

    // Offline energy capture runs in every connection state on its own boundary
    // target. While connected, a boundary is held here for one minute and only
    // written to flash if the live snapshot for it never got out.
    static uint64_t _nextOfflineCaptureUnixSecond = 0;
    static OfflineEnergyRecord::ChannelReading _heldCapture[MAX_CHANNEL_COUNT];
    static size_t _heldCaptureCount = 0;
    static uint32_t _heldCaptureBoundary = 0;
    static uint32_t _heldCaptureGeneration = 0; // Buffer generation at snapshot: a clear in between discards it
    static uint64_t _lastOfflineReplayMillis = 0;

    // Publishes sent at QoS 1, one at a time: the next waits for the broker to confirm the last.
    // Logs, alarms and the shadow, command, job and tunnel messages go out at once at QoS 0.
    enum class Reliable : uint8_t { Meter, Grid, Energy, EnergyReplay, SystemDynamic, Statistics, Crash, Collector };
    static Reliable _lastReliable = Reliable::Meter; // The one in flight, or whose outcome is still to be taken
    static char _crashInFlight[CRASH_ARCHIVE_NAME_BUFFER_SIZE];
    static uint32_t _crashPublishFailures = 0;
    static uint32_t _replayFailures = 0; // In a row
    static uint64_t _reliableRetryAtMs = 0; // After a publish that found no memory

    // Configuration
    static bool _cloudServicesEnabled = DEFAULT_CLOUD_SERVICES_ENABLED;
    static bool _sendPowerDataEnabled = DEFAULT_SEND_POWER_DATA_ENABLED;
    static bool _sendGridDataEnabled = DEFAULT_SEND_GRID_DATA_ENABLED;
    static uint32_t _meterPublishThresholdBytes = MQTT_METER_PUBLISH_THRESHOLD_BYTES_DEFAULT;
    static uint32_t _meterPublishMaxIntervalMs = MQTT_METER_PUBLISH_MAX_INTERVAL_MS_DEFAULT;
    static uint8_t _mqttLogLevelInt = DEFAULT_MQTT_LOG_LEVEL_INT;
    static LogLevel _mqttMinLogLevel = LogLevel::INFO;

    // Certificates storage (loaded from factory NVS) - allocated in PSRAM
    static char *_awsIotCoreCert = nullptr;
    static char *_awsIotCorePrivateKey = nullptr;
    static bool _certificatesLoaded = false;
    
    // Topic buffers
    static char _mqttTopicMeter[MQTT_TOPIC_BUFFER_SIZE];
    static char _mqttTopicGrid[MQTT_TOPIC_BUFFER_SIZE];
    static char _mqttTopicEnergy[MQTT_TOPIC_BUFFER_SIZE];
    static char _mqttTopicSystemDynamic[MQTT_TOPIC_BUFFER_SIZE];
    static char _mqttTopicStatistics[MQTT_TOPIC_BUFFER_SIZE];
    static char _mqttTopicCrash[MQTT_TOPIC_BUFFER_SIZE];
    static char _mqttTopicLog[MQTT_TOPIC_BUFFER_SIZE];
    static char _mqttTopicAlarm[MQTT_TOPIC_BUFFER_SIZE];

    // Task variables
    static SelfEndingTask _task; // Holds the MQTT client while blocked in a connect or in a write
    static uint64_t _lastDataDeadlineMs = 0; // Set by stop() before a restart; 0 when the task stops for good (cloud switched off)

    // AWS IoT Jobs OTA task (global to ensure they work and do not get dereferenced)
    static char *_otaCurrentUrl = nullptr;  // URL_BUFFER_SIZE - allocated in PSRAM
    static char _otaCurrentJobId[OTA_JOB_ID_BUFFER_SIZE];
    static TaskHandle_t _otaTaskHandle = nullptr;
    static TaskHandle_t _otaValidationTaskHandle = nullptr;
    static bool _otaRebootPending = false;
    static bool _otaValidationPending = false; // _otaCurrentJobId waits for its final status, even without its task
    static bool _updateBoot = false;
    // For the next boot: survives a restart, and needs no memory to be set
    static constexpr uint32_t UPDATE_BOOT_REQUEST_MAGIC = 0x0DA7EB01u;
    static constexpr uint32_t UPDATE_BOOT_AFTER_CRASH_MAGIC = 0x0DA7EB02u; // Only if this boot ends in a crash
    RTC_NOINIT_ATTR static uint32_t _updateBootRequest;
    struct OtaStarts {
        uint8_t count = 0; // 0 without a job under way
        char jobId[OTA_JOB_ID_BUFFER_SIZE] = "";
    };
    static OtaStarts _otaStarts; // Kept across reboots
    static bool _otaStartsSaved = false; // Without a saved count there would be no end to the restarts
    static bool _otaStartCountedAtBoot = false;
    static volatile uint32_t _otaDeadlineSec = 0; // Uptime. 0 with no update under way

    // One download attempt: the counters the HTTP event handler fills in as it
    // goes, and the outcome stamped on once the call returns. Shared rather than
    // passed because the event handler is a C callback with no context of its own.
    struct OtaAttempt {
        esp_err_t error;
        int httpStatus;
        size_t bytesReceived;
        size_t contentLength;
        uint64_t lastDataMs;
        size_t lastProgressBytes; // log throttling only, not reported
        uint32_t freeHeap;
        uint32_t minFreeHeap;
        uint32_t maxAlloc;
    };
    static OtaAttempt _otaAttempt = {};

    // Decoded DER ECDSA signature for the OTA job currently being downloaded,
    // written by _handleSingleJobExecution AFTER the "is a job already in flight"
    // guards (mirrors _otaCurrentUrl/_otaCurrentJobId - writing shared OTA state
    // before those guards would let a second, concurrent job execution overwrite a
    // buffer _verifyOtaSignature() is still reading on the OTA task). Consumed by
    // _verifyOtaSignature() before the boot partition is switched.
    static uint8_t _otaCurrentSignature[OtaSignature::MAX_DER_SIGNATURE_LEN];
    static size_t _otaCurrentSignatureLen = 0;

    // 4 KB scratch buffer for streaming the downloaded OTA partition through
    // SHA-256 in _verifyOtaSignature(), allocated once from PSRAM in begin() -
    // mirrors _otaCurrentUrl below, rather than eating ~1/3 of the OTA task's
    // stack budget (OTA_TASK_STACK_SIZE) on every verification.
    static uint8_t *_otaHashChunkBuffer = nullptr;

    // Reason published for a "FAILED" OTA status; reset to the generic default at
    // the start of every _performOtaUpdate() call, overwritten at specific
    // failure points (e.g. "signature_invalid") so _endFailedOtaStart() can publish a reason
    // distinct from a plain download failure.
    static char _otaFailureReason[NAME_BUFFER_SIZE] = "";

    // False once an attempt fails AFTER the download completed (signature or
    // activation): those failures are deterministic for the same artifact, so
    // retrying re-downloads ~4 MB to fail identically. The same goes for a new URL
    // that the server refuses. The job is then reported as failed without a new start.
    static bool _otaFailureRetryable = true;

    // Set by _verifyOtaSignature() alongside _otaFailureReason: true only for
    // causes that are a property of the downloaded artifact/signature itself
    // (fails identically on retry) or of the fixed embedded key (never
    // recoverable). Local/transient causes (heap, flash read) leave this false
    // so a one-off glitch does not get treated as deterministic by the caller.
    static bool _otaVerifyFailureDeterministic = false;

    // Thread safety
    static SemaphoreHandle_t _configMutex = nullptr;

    // Private function declarations
    // =============================
    // =============================

    // Queue initialization
    static bool _initializeLogQueue();
    static bool _initializeMeterQueue();
    static bool _initializeGridQueue();
    static bool _initializeAlarmQueue();

    // Held log lines
    static void _pushHeldLogs(uint64_t nowMs);
    static bool _holdLog(const LogEntry& entry);
    
    // Configuration management
    static void _loadConfigFromPreferences();
    static void _saveConfigToPreferences();
    
    static void _setSendPowerDataEnabled(bool enabled);
    static void _setSendGridDataEnabled(bool enabled);
    static void _setMeterPublishThresholdBytes(uint32_t bytes);
    static void _setMeterPublishMaxIntervalMs(uint32_t intervalMs);
    static void _setMqttLogLevel(const char* logLevel);
    static void _updateMqttMinLogLevel();

    static void _saveCloudServicesEnabledToPreferences(bool enabled);
    static void _saveSendPowerDataEnabledToPreferences(bool enabled);
    static void _saveSendGridDataEnabledToPreferences(bool enabled);
    static void _saveMeterPublishThresholdBytesToPreferences(uint32_t bytes);
    static void _saveMeterPublishMaxIntervalMsToPreferences(uint32_t intervalMs);
    static void _saveMqttLogLevelToPreferences(uint8_t logLevel);
        
    // Task management
    static void _startTask();
    static void _resetTaskState();
    static void _mqttTask(void *parameter);
    static void _mqttTaskPass();

    // Topic management
    static void _constructMqttTopicReservedThings(const char* finalTopic, char* topicBuffer, size_t topicBufferSize);
    static void _constructMqttTopicWithRule(const char* ruleName, const char* finalTopic, char* topicBuffer, size_t topicBufferSize);
    static void _constructMqttTopic(const char* finalTopic, char* topicBuffer, size_t topicBufferSize);
    static void _setupTopics();

    // Publish topics
    static void _setTopicMeter();
    static void _setTopicGrid();
    static void _setTopicEnergy();
    static void _setTopicSystemDynamic();
    static void _setTopicStatistics();
    static void _setTopicCrash();
    static void _setTopicLog();
    static void _setTopicAlarm();

    // Subscription management
    static void _subscribeToTopics();
    static void _subscribeAwsIotJobs();
    static void _subscribeIotCommands();

    // Subscription callback handler
    static void _subscribeCallback(const char* topic, const uint8_t* payload, size_t length);
    static void _handleCommandExecution(const char* topic, const char* message);
    static void _publishCommandStatus(const char* executionId, const char* status, const char* reasonCode, const char* reasonDescription);
    static void _queueCommand(const char* topic, const char* payload);
    static void _drainPendingCommand();
    static void _handleGatewayCommand(const char* executionId, JsonDocument& doc);
    static void _handleCollectorStatus(const char* executionId, JsonDocument& doc);
    static void _drainGatewayResult();
    static void _reportGatewayStatus();
    static void _handleTunnelCommand(const char* executionId, GatewayLogic::Op op, JsonDocument& doc);
    static void _serviceTunnel();
    static void _serviceCollector();
    static void _publishCommandResponse(const char* executionId, char* responseJson);
    static void _handleAwsIotJobMessage(const char* message, const char* topic);
    
    // AWS IoT Jobs OTA functions
    static bool _validateAwsIotJobMessage(const char* message, const char* topic);
    static void _handleJobListResponse(JsonDocument &doc);
    static void _handleSingleJobExecution(JsonDocument &doc);
    static void _publishOtaJobDetail(const char* jobId);
    static void _otaTask(void* parameter);
    static void _probeOtaHost();
    static esp_err_t _otaHttpEventHandler(esp_http_client_event_t *event);
    static bool _performOtaUpdate();
    static bool _verifyOtaSignature(esp_https_ota_handle_t otaHandle);
    
    // OTA validation functions (clearOtaPendingState is public, declared in mqtt.h)
    static void _otaValidationTask(void* parameter);
    static void _checkPendingOtaValidation();
    static bool _publishOtaStatus(const char* jobId, const char* status, const char* reason,
                                  bool withDiagnostics = false, uint8_t attemptsMade = 0);
    static bool _countOtaStart(const char* jobId);
    static void _startOta();
    static void _endFailedOtaStart(uint8_t attemptsMade);
    static void _extendOtaDeadline(uint32_t timeoutMs = OTA_NO_PROGRESS_TIMEOUT);
    static void _saveOtaStarts();
    static void _clearOtaStarts();
    static bool _isJobUnderWay(const char* jobId);
    static void _scheduleJobsRequest(uint32_t interval);
    static bool _isOtaBusy() { return _otaTaskHandle != nullptr || _otaRebootPending; }

    // Publishing functions
    static void _publishMeter();
    static void _publishGrid();
    static void _publishEnergy();
    static void _publishSystemDynamic();
    static void _publishStatistics();
    static void _publishCrash();
    static void _publishLog(const LogEntry& entry);
    static void _publishAlarm(const AlarmEntry& entry);
    static void _publishJobsRequest();

    static void _processAlarmQueue();
    static void _checkPublishMqtt();
    static void _checkIfPublishMeterNeeded();
    static void _checkIfPublishGridNeeded();
    static bool _allActiveChannelsFreshSinceBoundary(uint64_t boundaryUnixMs);
    static void _checkIfPublishEnergyNeeded();
    static void _checkOfflineEnergyCapture(bool connected);
    static void _checkOfflineEnergyReplay();
    static void _flushHeldCapture();
    static void _checkIfPublishSystemDynamicNeeded();
    static void _checkIfPublishStatisticsNeeded();
    static void _checkIfPublishCrashNeeded();

    // Outcome of publishing one archived crash record. The two failure modes are
    // kept apart deliberately: Retry leaves the record at the head of the queue,
    // Skip steps over one that can never be sent so it cannot stall the rest.
    enum class CrashPublishOutcome {
        Published,
        Empty,   // Nothing archived at this index
        Retry,   // Transient failure, try the same record again later
        Skip,    // Permanently unpublishable, but kept on flash
        Dropped, // Corrupt record removed; the remaining ones shifted down
    };
    static CrashPublishOutcome _publishCrashJson(uint32_t index);

    // MQTT operations
    static bool _setCertificatesFromPreferences();
    static bool _setupMqttWithDeviceCertificates();
    static bool _connectMqtt();
    static uint8_t* _serializePayload(JsonDocument &jsonDocument, size_t* length);
    static bool _publishJson(JsonDocument &jsonDocument, const char* topic, bool retain = false);
    static bool _readyForReliable();
    static uint8_t* _allocatePointsPayload(size_t* capacity);
    static bool _publishReliable(Reliable kind, const char* topic, uint8_t* payload, size_t length);
    static bool _publishJsonReliable(Reliable kind, JsonDocument &jsonDocument, const char* topic);
    static void _settleReliable();

    // Queue processing and streaming
    static void _processLogQueue(uint32_t budgetMs);
    
    // Certificate management
    static void _clearCertificatesRuntime();
    static bool _validateCertificateFormat(const char* cert, const char* certType);

    // Connection handling
    static void _handleConnecting();
    static void _handleConnectedState();
    static void _publishLastData();

    // Utilities
    static const char* _getMqttStateReason(int32_t state);
    static bool _sessionLossLogged = false; // MQTT-task-only; one "session lost" WARNING per session
    static constexpr uint32_t MQTT_CONNECT_FAILURE_ERROR_THRESHOLD = 5; // Consecutive failures before the connect line becomes ERROR
    bool extractHost(const char* url, char* buffer, size_t bufferSize);

    // Public API functions
    // ====================
    // ====================

    void begin()
    {
        LOG_DEBUG("Setting up MQTT client...");

        if (!createMutexIfNeeded(&_configMutex)) {
            LOG_ERROR("Failed to create configuration mutex");
            return;
        }

        // Static and permanent config
        ReliableMqtt::Limits limits;
        limits.maxInboundBytes = MQTT_MAX_INBOUND_BYTES;
        _clientMqtt.setLimits(limits);
        _clientMqtt.begin(AWS_IOT_CORE_ENDPOINT, AWS_IOT_CORE_PORT, DEVICE_ID, MQTT_OVERRIDE_KEEPALIVE);
        // Tunnel frames are many and binary: copied straight into the tunnel's own pool
        _clientMqtt.onFastInbound(Tunnel::pushDownlink);

        _setupTopics();
        _loadConfigFromPreferences();
        OfflineEnergy::begin();
        Shadow::begin();
        _initializeLogQueue();
        _initializeMeterQueue();
        _initializeGridQueue();
        _initializeAlarmQueue();
        
        // Initialize OTA buffers before checking pending validation
        if (_otaCurrentUrl == nullptr) {
            _otaCurrentUrl = (char*)ps_malloc(OTA_PRESIGNED_URL_BUFFER_SIZE);
            if (_otaCurrentUrl == nullptr) {
                LOG_ERROR("Failed to allocate OTA URL buffer in PSRAM");
            } else {
                memset(_otaCurrentUrl, 0, OTA_PRESIGNED_URL_BUFFER_SIZE);
            }
        }

        if (_otaHashChunkBuffer == nullptr) {
            _otaHashChunkBuffer = (uint8_t*)ps_malloc(OTA_SIGNATURE_HASH_CHUNK_SIZE);
            if (_otaHashChunkBuffer == nullptr) {
                LOG_ERROR("Failed to allocate OTA signature hash chunk buffer in PSRAM");
            }
        }

        memset(_otaCurrentJobId, 0, sizeof(_otaCurrentJobId));
        
        // Check if we just rebooted after an OTA update (must be AFTER memset to allow job ID loading)
        _checkPendingOtaValidation();

        // Allocate certificate buffers in PSRAM
        if (_awsIotCoreCert == nullptr) {
            _awsIotCoreCert = (char*)ps_malloc(CERTIFICATE_BUFFER_SIZE);
            if (_awsIotCoreCert == nullptr) {
                LOG_ERROR("Failed to allocate certificate buffer in PSRAM");
            } else {
                memset(_awsIotCoreCert, 0, CERTIFICATE_BUFFER_SIZE);
            }
        }
        
        if (_awsIotCorePrivateKey == nullptr) {
            _awsIotCorePrivateKey = (char*)ps_malloc(CERTIFICATE_BUFFER_SIZE);
            if (_awsIotCorePrivateKey == nullptr) {
                LOG_ERROR("Failed to allocate private key buffer in PSRAM");
            } else {
                memset(_awsIotCorePrivateKey, 0, CERTIFICATE_BUFFER_SIZE);
            }
        }

        // Eager certificate loading: certs are factory-provisioned and permanent
        _certificatesLoaded = _setupMqttWithDeviceCertificates();
        if (!_certificatesLoaded) {
            LOG_ERROR("Failed to load device certificates in begin(). Cloud services will not connect.");
        }

        // Held until setup completes: no cloud update can restart the meter while the
        // installer is still configuring it. setup/complete stores the choice and starts it.
        if (_cloudServicesEnabled && _certificatesLoaded && SetupCheck::isSetupDone()) _startTask();
        else if (_cloudServicesEnabled && !_certificatesLoaded) LOG_WARNING("Cloud services enabled but certificates not loaded - reprovision required");
        else if (_cloudServicesEnabled) LOG_INFO("Cloud services held until setup completes");
        else LOG_DEBUG("Cloud services are disabled, MQTT task will not start");

        LOG_DEBUG("MQTT client setup complete");
    }

    void stop()
    {
        LOG_DEBUG("Stopping MQTT client...");
        _lastDataDeadlineMs = millis64() + MQTT_STOP_PUBLISH_BUDGET_MS;
        stopTaskGracefully(&_task.handle, "MQTT task");
        _flushHeldCapture(); // Still there if the task was deleted while blocked in a write
        
        // Queues and the config mutex are kept: other tasks (pushLog from any LOG_*, web handlers
        // via setCloudServicesEnabled) can still reach them during the restart sequence, and
        // freeing them under a live user is a use-after-free. A reboot follows.

        // Zeroize and free certificate buffers
        if (_awsIotCoreCert != nullptr) {
            memset(_awsIotCoreCert, 0, CERTIFICATE_BUFFER_SIZE);
            free(_awsIotCoreCert);
            _awsIotCoreCert = nullptr;
        }
        
        if (_awsIotCorePrivateKey != nullptr) {
            memset(_awsIotCorePrivateKey, 0, CERTIFICATE_BUFFER_SIZE);
            free(_awsIotCorePrivateKey);
            _awsIotCorePrivateKey = nullptr;
        }
        
        // Wake a running OTA task out of its backoff, which lasts minutes.
        if (_otaTaskHandle != nullptr) xTaskNotifyGive(_otaTaskHandle);

        // Free OTA URL buffer, unless the OTA task is still alive: it re-reads
        // this buffer at the top of every retry attempt, and the retry schedule
        // keeps the task around for far longer than a single download. Leaking
        // it is the cheap side of that trade - stop() is followed by a reboot.
        if (_otaCurrentUrl != nullptr && _otaTaskHandle == nullptr) {
            memset(_otaCurrentUrl, 0, OTA_PRESIGNED_URL_BUFFER_SIZE);
            free(_otaCurrentUrl);
            _otaCurrentUrl = nullptr;
        }
        
        LOG_INFO("MQTT client stopped");
    }

    // Cloud services methods
    // ======================

    void setCloudServicesEnabled(bool enabled)
    {
        if (_configMutex == nullptr) begin();
        if (!acquireMutex(&_configMutex, CONFIG_MUTEX_TIMEOUT_MS)) {
            LOG_ERROR("Failed to acquire configuration mutex for setCloudServicesEnabled");
            return;
        }

        if (_cloudServicesEnabled == enabled) {
            // An explicit choice is always stored, so a default that was never written
            // becomes the user's choice; a task held during setup starts now.
            _saveCloudServicesEnabledToPreferences(enabled);
            if (enabled && _certificatesLoaded && SetupCheck::isSetupDone()) _startTask();
            releaseMutex(&_configMutex);
            LOG_DEBUG("Cloud services already %s, choice stored", enabled ? "enabled" : "disabled");
            return;
        }

        LOG_DEBUG("Setting cloud services to %s...", enabled ? "enabled" : "disabled");
        
        _task.stop("MQTT task");

        _cloudServicesEnabled = enabled;
        _saveCloudServicesEnabledToPreferences(enabled);
        if (!enabled) OfflineEnergy::clear();
        // Cleared here, not refused at the push: this setting loads after the meter starts, so
        // refusing there would lose the first readings of every boot
        discardQueuedMeasurements();

        if (_cloudServicesEnabled && _certificatesLoaded && SetupCheck::isSetupDone()) _startTask();
        else if (_cloudServicesEnabled && !_certificatesLoaded) LOG_WARNING("Cannot start MQTT task: device certificates not loaded - reprovision required");
        
        releaseMutex(&_configMutex);

        LOG_INFO("Cloud services %s", enabled ? "enabled" : "disabled");
    }

    bool isCloudServicesEnabled() { return _cloudServicesEnabled; }

    bool isConnected() { return _lastConnectedState; }

    // Public methods for requesting MQTT publications
    // ===============================================

    // Channel config now lives in the channels shadow; a channel change (REST,
    // auto-polarity, etc.) refreshes the shadow's reported state instead of
    // publishing the retired `channel` topic.
    void requestChannelPublish() { Shadow::requestReport("channels"); }
    void requestCrashPublish() {_publishMqtt.crash = true; }

    void requestImmediatePublish()
    {
        if (_task.handle == nullptr) return;
        xTaskNotify(_task.handle, MQTT_NOTIFY_WAKE_BIT, eSetBits);
    }

    // Public methods for pushing data to queues
    // =========================================

    void pushLog(const LogEntry& entry)
    {
        if (!_initializeLogQueue()) return;

        // Before the level filter: the frequent DEBUG lines are what sends the summaries on time
        _pushHeldLogs(_releaseHeldLogs ? UINT64_MAX : entry.millis);

        // Fast log level filtering using precomputed minimum level
        if (entry.level < _mqttMinLogLevel) {
            return;
        }
        
        // Filter out logs from MQTT publishing functions to prevent infinite loops
        if (strstr(entry.function, "_publishLog") != nullptr ||
            strstr(entry.function, "_publishJson") != nullptr
        ) {
            return; // Skip logs from MQTT publishing functions
        }

        if (_holdLog(entry)) return;

        xQueueSend(_logQueue, &entry, pdMS_TO_TICKS(QUEUE_WAIT_TIMEOUT));
    }

    void releaseHeldLogs() { _releaseHeldLogs = true; }

    void discardQueuedMeasurements()
    {
        for (QueueHandle_t queue : {_meterQueue, _gridQueue, _alarmQueue}) if (queue != nullptr) xQueueReset(queue);
    }

    void pushMeter(const PayloadMeter& payload)
    {
        if (!_initializeMeterQueue()) return;
        if (!_sendPowerDataEnabled) return;

        // Drop-oldest on overflow: recent points are worth more than old ones
        if (xQueueSend(_meterQueue, &payload, 0) != pdTRUE) {
            PayloadMeter discarded;
            xQueueReceive(_meterQueue, &discarded, 0);
            xQueueSend(_meterQueue, &payload, 0);
            statistics.mqttMeterPointsDropped++;
        }
    }

    void pushGrid(const PayloadGridPoint& point)
    {
        if (!_initializeGridQueue()) return;
        if (!_sendGridDataEnabled) return; // Sampler already gates on this

        // Drop-oldest on overflow: recent points are worth more than old ones
        if (xQueueSend(_gridQueue, &point, 0) != pdTRUE) {
            PayloadGridPoint discarded;
            xQueueReceive(_gridQueue, &discarded, 0);
            xQueueSend(_gridQueue, &point, 0);
            statistics.mqttGridPointsDropped++;
        }
    }

    void pushAlarm(const AlarmEntry& entry)
    {
        if (!_initializeAlarmQueue()) return;
        // No drop-oldest (unlike meter/grid) - losing an alarm silently isn't
        // acceptable; block briefly instead (same as pushLog).
        if (xQueueSend(_alarmQueue, &entry, pdMS_TO_TICKS(QUEUE_WAIT_TIMEOUT)) != pdTRUE) {
            LOG_WARNING("MQTT alarm queue full, dropping alarm: %s", entry.type);
        }
        requestImmediatePublish();
    }

    TaskInfo getMqttTaskInfo()
    {
        return getTaskInfoSafely(_task.handle, MQTT_TASK_STACK_SIZE, &_mqttHeartbeat);
    }

    TaskInfo getMqttOtaTaskInfo()
    {
        return getTaskInfoSafely(_otaTaskHandle, OTA_TASK_STACK_SIZE);
    }

    // Shadow module helpers
    // =====================

    bool subscribeReservedThings(const char* finalTopic) {
        char topic[MQTT_TOPIC_BUFFER_SIZE];
        _constructMqttTopicReservedThings(finalTopic, topic, sizeof(topic));
        if (!_clientMqtt.subscribe(topic, MQTT_TOPIC_SUBSCRIBE_QOS)) {
            LOG_WARNING("Failed to subscribe to %s", topic);
            return false;
        }
        LOG_DEBUG("Subscribed to %s", topic);
        return true;
    }

    // True once the broker session is known dead. Logs one WARNING per lost session (the flag is
    // re-armed on the next successful connect). Deliberately not called from _publishJson*
    // or _publishLog: pushLog() drops their lines from the cloud queue, and this reason should
    // reach the cloud once the session is back.
    static bool _cloudSessionLost(const char* what) {
        if (_clientMqtt.online()) return false;
        if (!_sessionLossLogged) {
            _sessionLossLogged = true;
            int32_t state = _clientMqtt.state();
            LOG_WARNING("Cloud MQTT session lost while publishing %s: %s (%d)", what, _getMqttStateReason(state), state);
        }
        return true;
    }

    bool notePublishFailure(const char* what) {
        return _cloudSessionLost(what);
    }

    bool publishReservedThings(JsonDocument& jsonDocument, const char* finalTopic, bool retain) {
        char topic[MQTT_TOPIC_BUFFER_SIZE];
        _constructMqttTopicReservedThings(finalTopic, topic, sizeof(topic));
        return _publishJson(jsonDocument, topic, retain);
    }

    int getMqttLogLevel() { return _mqttLogLevelInt; }

    void setMqttLogLevel(const char* level) { _setMqttLogLevel(level); } // validates + persists

    void setRuntimeLogLevel(int level) {
        if (level < 0 || level > 5) {
            LOG_WARNING("Invalid runtime log level %d", level);
            return;
        }
        if (!acquireMutex(&_configMutex, CONFIG_MUTEX_TIMEOUT_MS)) {
            LOG_ERROR("Failed to acquire config mutex for runtime log level");
            return;
        }
        _mqttLogLevelInt = (uint8_t)level;
        _updateMqttMinLogLevel();
        releaseMutex(&_configMutex);
        // Intentionally NOT persisted here: the runtime int stays transient. The
        // separate transient marker (saveTransientLogLevel) is what survives a
        // reboot; the persisted baseline key is never touched by a transient.
    }

    void saveTransientLogLevel(int level) {
        if (level < 0 || level > 5) return;
        Preferences prefs;
        if (!prefs.begin(PREFERENCES_NAMESPACE_MQTT, false)) {
            LOG_WARNING("Failed to open preferences to save transient log level");
            return;
        }
        // Write only on change: a long cloud-held verbose window re-asserts the
        // same level every <5 min, and we must not wear flash for a no-op.
        if (prefs.getUChar(MQTT_PREFERENCES_TRANSIENT_LOG_LEVEL_KEY, 0xFF) != (uint8_t)level) {
            prefs.putUChar(MQTT_PREFERENCES_TRANSIENT_LOG_LEVEL_KEY, (uint8_t)level);
        }
        prefs.end();
    }

    void clearTransientLogLevel() {
        Preferences prefs;
        if (!prefs.begin(PREFERENCES_NAMESPACE_MQTT, false)) return;
        if (prefs.isKey(MQTT_PREFERENCES_TRANSIENT_LOG_LEVEL_KEY)) {
            prefs.remove(MQTT_PREFERENCES_TRANSIENT_LOG_LEVEL_KEY);
        }
        prefs.end();
    }

    int getTransientLogLevel() {
        Preferences prefs;
        if (!prefs.begin(PREFERENCES_NAMESPACE_MQTT, true)) return -1;
        uint8_t v = prefs.getUChar(MQTT_PREFERENCES_TRANSIENT_LOG_LEVEL_KEY, 0xFF);
        prefs.end();
        return (v == 0xFF) ? -1 : (int)v;
    }

    bool getSendPowerData() { return _sendPowerDataEnabled; }

    void setSendPowerData(bool enabled) { _setSendPowerDataEnabled(enabled); } // persists

    bool getSendGridData() { return _sendGridDataEnabled; }

    void setSendGridData(bool enabled) { _setSendGridDataEnabled(enabled); } // persists

    uint32_t getMeterPublishThresholdBytes() { return _meterPublishThresholdBytes; }

    void setMeterPublishThresholdBytes(uint32_t bytes) { _setMeterPublishThresholdBytes(bytes); } // persists, clamped

    uint32_t getMeterPublishMaxIntervalMs() { return _meterPublishMaxIntervalMs; }

    void setMeterPublishMaxIntervalMs(uint32_t intervalMs) { _setMeterPublishMaxIntervalMs(intervalMs); } // persists, clamped

    // Private functions
    // =================
    // =================


    // MQTT log queue management
    // =========================

    bool _initializeLogQueue() // Cannot use logger here to avoid recursion
    {
        static bool isInitializing = false; // Guard against re-entry during initialization
        
        if (_logQueueStorage != nullptr) return true;
        
        // Prevent recursion if ESP-IDF logs during preferences access
        if (isInitializing) {
            Serial.printf("[WARNING] Re-entry detected in _initializeLogQueue, skipping to prevent recursion\n");
            return false;
        }
        
        isInitializing = true;

        // Load MQTT log level from preferences before initializing queue
        // Using read-only mode to minimize risk of triggering internal ESP-IDF logs
        Preferences prefs;
        if (prefs.begin(PREFERENCES_NAMESPACE_MQTT, true)) {
            _mqttLogLevelInt = prefs.getUChar(MQTT_PREFERENCES_MQTT_LOG_LEVEL_KEY, DEFAULT_MQTT_LOG_LEVEL_INT);
            prefs.end();
            _updateMqttMinLogLevel(); // Convert integer to LogLevel enum
            Serial.printf("[DEBUG] MQTT log level loaded from preferences: %u\n", _mqttLogLevelInt);
        } else {
            // Failed to open preferences, use default
            Serial.printf("[WARNING] Failed to load MQTT log level from preferences, using default: %u\n", DEFAULT_MQTT_LOG_LEVEL_INT);
            _mqttLogLevelInt = DEFAULT_MQTT_LOG_LEVEL_INT;
            _updateMqttMinLogLevel();
        }

        // Allocate queue storage in PSRAM
        uint32_t queueLength = MQTT_LOG_QUEUE_SIZE / sizeof(LogEntry);
        size_t realQueueSize = queueLength * sizeof(LogEntry);
        _logQueueStorage = (uint8_t*)ps_malloc(realQueueSize);

        if (_logQueueStorage == nullptr) {
            Serial.printf("[ERROR] Failed to allocate PSRAM for MQTT log queue (%d bytes)\n", realQueueSize);
            isInitializing = false;
            return false;
        }

        _logQueue = xQueueCreateStatic(queueLength, sizeof(LogEntry), _logQueueStorage, &_logQueueStruct);
        if (_logQueue == nullptr) {
            Serial.println("[ERROR] Failed to create MQTT log queue");
            free(_logQueueStorage);
            _logQueueStorage = nullptr;
            isInitializing = false;
            return false;
        }

        _heldLogs = (LogEntry*)ps_malloc(LogCondenser::SLOT_COUNT * sizeof(LogEntry));
        if (_heldLogs == nullptr) Serial.println("[WARNING] No PSRAM to condense MQTT logs, sending them all");

        Serial.printf("[DEBUG] MQTT log queue initialized with PSRAM buffer (%d bytes) | Free PSRAM: %d bytes\n", realQueueSize, heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
        isInitializing = false;
        return true;
    }

    bool _initializeMeterQueue()
    {
        if (_meterQueueStorage != nullptr) return true;

        // Allocate queue storage in PSRAM
        uint32_t queueLength = MQTT_METER_QUEUE_SIZE / sizeof(PayloadMeter);
        size_t realQueueSize = queueLength * sizeof(PayloadMeter);
        _meterQueueStorage = (uint8_t*)ps_malloc(realQueueSize);

        if (_meterQueueStorage == nullptr) {
            LOG_ERROR("Failed to allocate PSRAM for MQTT meter queue (%zu bytes)\n", realQueueSize);
            return false;
        }

        _meterQueue = xQueueCreateStatic(queueLength, sizeof(PayloadMeter), _meterQueueStorage, &_meterQueueStruct);
        if (_meterQueue == nullptr) {
            LOG_ERROR("Failed to create MQTT meter queue\n");
            free(_meterQueueStorage);
            _meterQueueStorage = nullptr;
            return false;
        }

        LOG_DEBUG("MQTT meter queue initialized with PSRAM buffer (%zu bytes) | Free PSRAM: %zu bytes\n", realQueueSize, heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
        return true;
    }

    bool _initializeGridQueue()
    {
        if (_gridQueueStorage != nullptr) return true;

        // Allocate queue storage in PSRAM
        uint32_t queueLength = MQTT_GRID_QUEUE_SIZE / sizeof(PayloadGridPoint);
        size_t realQueueSize = queueLength * sizeof(PayloadGridPoint);
        _gridQueueStorage = (uint8_t*)ps_malloc(realQueueSize);

        if (_gridQueueStorage == nullptr) {
            LOG_ERROR("Failed to allocate PSRAM for MQTT grid queue (%zu bytes)", realQueueSize);
            return false;
        }

        _gridQueue = xQueueCreateStatic(queueLength, sizeof(PayloadGridPoint), _gridQueueStorage, &_gridQueueStruct);
        if (_gridQueue == nullptr) {
            LOG_ERROR("Failed to create MQTT grid queue");
            free(_gridQueueStorage);
            _gridQueueStorage = nullptr;
            return false;
        }

        LOG_DEBUG("MQTT grid queue initialized with PSRAM buffer (%zu bytes) | Free PSRAM: %zu bytes", realQueueSize, heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
        return true;
    }

    bool _initializeAlarmQueue()
    {
        if (_alarmQueueStorage != nullptr) return true;

        // Allocate queue storage in PSRAM
        uint32_t queueLength = MQTT_ALARM_QUEUE_SIZE / sizeof(AlarmEntry);
        size_t realQueueSize = queueLength * sizeof(AlarmEntry);
        _alarmQueueStorage = (uint8_t*)ps_malloc(realQueueSize);

        if (_alarmQueueStorage == nullptr) {
            LOG_ERROR("Failed to allocate PSRAM for MQTT alarm queue (%zu bytes)", realQueueSize);
            return false;
        }

        _alarmQueue = xQueueCreateStatic(queueLength, sizeof(AlarmEntry), _alarmQueueStorage, &_alarmQueueStruct);
        if (_alarmQueue == nullptr) {
            LOG_ERROR("Failed to create MQTT alarm queue");
            free(_alarmQueueStorage);
            _alarmQueueStorage = nullptr;
            return false;
        }

        LOG_DEBUG("MQTT alarm queue initialized with PSRAM buffer (%zu bytes) | Free PSRAM: %zu bytes", realQueueSize, heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
        return true;
    }

    // Held log lines
    // ==================

    // The summary is the last line held, with its own level, time and origin
    static void _pushHeldLogs(uint64_t nowMs)
    {
        for (size_t i = 0; i < LogCondenser::SLOT_COUNT; i++) {
            const bool hasRoom = uxQueueSpacesAvailable(_logQueue) > 0;
            uint32_t heldLines = 0;
            const int slot = LogCondenser::takeSummary(_logCondenser, nowMs, hasRoom, heldLines);
            if (slot == LogCondenser::NOT_HELD) return;

            LogEntry& held = _heldLogs[slot];
            const LogCondenser::Slot& counts = _logCondenser.slots[slot];
            LogCondenser::appendCount(held.message, sizeof(held.message), slot, heldLines, counts.heldSinceMs, counts.lastLineMs);
            xQueueSend(_logQueue, &held, pdMS_TO_TICKS(QUEUE_WAIT_TIMEOUT));
        }
    }

    static bool _holdLog(const LogEntry& entry)
    {
        if (_heldLogs == nullptr) return false;
        if (entry.level <= LogLevel::DEBUG) return false; // The cloud gets DEBUG only when someone is debugging: every line counts

        const uint64_t key = LogCondenser::lineKey((uint8_t)entry.level, entry.file, entry.function, entry.message);
        const bool hasRoom = uxQueueSpacesAvailable(_logQueue) > 0;
        const int slot = LogCondenser::countLine(_logCondenser, key, entry.millis, hasRoom);
        if (slot == LogCondenser::NOT_HELD) return false;

        // Different lines share OTHERS_SLOT: an error must not be hidden by the info line after it
        const bool isFirst = _logCondenser.slots[slot].held == 1;
        if (slot != LogCondenser::OTHERS_SLOT || isFirst || entry.level >= _heldLogs[slot].level) _heldLogs[slot] = entry;
        return true;
    }

    // Configuration management
    // ========================
    
    static void _loadConfigFromPreferences()
    {
        if (!acquireMutex(&_configMutex, CONFIG_MUTEX_TIMEOUT_MS)) {
            LOG_ERROR("Failed to acquire configuration mutex for loading preferences");
            return;
        }

        Preferences prefs;
        prefs.begin(PREFERENCES_NAMESPACE_MQTT, true);

        // No stored value: on by default outside community mode, and NOT written back, so
        // only an explicit choice is ever stored and devices that booted older firmware keep theirs.
        _cloudServicesEnabled = prefs.getBool(MQTT_PREFERENCES_IS_CLOUD_SERVICES_ENABLED_KEY, !globalCommunityMode);
        _sendPowerDataEnabled = prefs.getBool(MQTT_PREFERENCES_SEND_POWER_DATA_KEY, DEFAULT_SEND_POWER_DATA_ENABLED);
        _sendGridDataEnabled = prefs.getBool(MQTT_PREFERENCES_SEND_GRID_DATA_KEY, DEFAULT_SEND_GRID_DATA_ENABLED);
        _meterPublishThresholdBytes = prefs.getUInt(MQTT_PREFERENCES_METER_PUBLISH_THRESHOLD_KEY, MQTT_METER_PUBLISH_THRESHOLD_BYTES_DEFAULT);
        _meterPublishMaxIntervalMs = prefs.getUInt(MQTT_PREFERENCES_METER_PUBLISH_INTERVAL_KEY, MQTT_METER_PUBLISH_MAX_INTERVAL_MS_DEFAULT);
        _mqttLogLevelInt = prefs.getUChar(MQTT_PREFERENCES_MQTT_LOG_LEVEL_KEY, DEFAULT_MQTT_LOG_LEVEL_INT);
        _updateMqttMinLogLevel(); // Convert integer to LogLevel enum

        LOG_DEBUG("Cloud services enabled: %s, Send power data enabled: %s, Send grid data enabled: %s, "
                   "Meter publish threshold: %u bytes, Meter publish max interval: %u ms, MQTT log level: %u",
                   _cloudServicesEnabled ? "true" : "false",
                   _sendPowerDataEnabled ? "true" : "false",
                   _sendGridDataEnabled ? "true" : "false",
                   _meterPublishThresholdBytes,
                   _meterPublishMaxIntervalMs,
                   _mqttLogLevelInt);

        prefs.end();
        releaseMutex(&_configMutex);

        _saveConfigToPreferences();
        LOG_DEBUG("MQTT preferences loaded");
    }

    static void _saveConfigToPreferences()
    {
        // Cloud services are stored only by setCloudServicesEnabled (an explicit choice).
        _saveSendPowerDataEnabledToPreferences(_sendPowerDataEnabled);
        _saveSendGridDataEnabledToPreferences(_sendGridDataEnabled);
        _saveMeterPublishThresholdBytesToPreferences(_meterPublishThresholdBytes);
        _saveMeterPublishMaxIntervalMsToPreferences(_meterPublishMaxIntervalMs);
        _saveMqttLogLevelToPreferences(_mqttLogLevelInt);
        
        LOG_DEBUG("MQTT preferences saved");
    }

    static void _setSendPowerDataEnabled(bool enabled)
    {
        _sendPowerDataEnabled = enabled;
        _saveSendPowerDataEnabledToPreferences(enabled);
        LOG_DEBUG("Set send power data enabled to %s", enabled ? "true" : "false");
    }

    static void _setSendGridDataEnabled(bool enabled)
    {
        _sendGridDataEnabled = enabled;
        _saveSendGridDataEnabledToPreferences(enabled);
        LOG_DEBUG("Set send grid data enabled to %s", enabled ? "true" : "false");
    }

    static void _setMeterPublishThresholdBytes(uint32_t bytes)
    {
        uint32_t clamped = std::clamp<uint32_t>(bytes, MQTT_METER_PUBLISH_THRESHOLD_BYTES_MIN, MQTT_METER_PUBLISH_THRESHOLD_BYTES_MAX);
        if (clamped != bytes) {
            LOG_WARNING("Requested meter publish threshold %u bytes out of range [%u, %u], clamped to %u bytes",
                        bytes, MQTT_METER_PUBLISH_THRESHOLD_BYTES_MIN, MQTT_METER_PUBLISH_THRESHOLD_BYTES_MAX, clamped);
        }
        _meterPublishThresholdBytes = clamped;
        _saveMeterPublishThresholdBytesToPreferences(clamped);
        LOG_DEBUG("Set meter publish threshold to %u bytes", clamped);
    }

    static void _setMeterPublishMaxIntervalMs(uint32_t intervalMs)
    {
        uint32_t clamped = std::clamp<uint32_t>(intervalMs, MQTT_METER_PUBLISH_MAX_INTERVAL_MS_MIN, MQTT_METER_PUBLISH_MAX_INTERVAL_MS_MAX);
        if (clamped != intervalMs) {
            LOG_WARNING("Requested meter publish max interval %u ms out of range [%u, %u], clamped to %u ms",
                        intervalMs, MQTT_METER_PUBLISH_MAX_INTERVAL_MS_MIN, MQTT_METER_PUBLISH_MAX_INTERVAL_MS_MAX, clamped);
        }
        _meterPublishMaxIntervalMs = clamped;
        _saveMeterPublishMaxIntervalMsToPreferences(clamped);
        LOG_DEBUG("Set meter publish max interval to %u ms", clamped);
    }

    static void _updateMqttMinLogLevel()
    {
        // Convert integer to LogLevel enum (0=VERBOSE, 1=DEBUG, 2=INFO, 3=WARNING, 4=ERROR, 5=FATAL)
        switch (_mqttLogLevelInt) {
            case 0: _mqttMinLogLevel = LogLevel::VERBOSE; break; // Same as DEBUG in practice: VERBOSE never reaches the log callbacks (see main.cpp)
            case 1: _mqttMinLogLevel = LogLevel::DEBUG; break;
            case 2: _mqttMinLogLevel = LogLevel::INFO; break;
            case 3: _mqttMinLogLevel = LogLevel::WARNING; break;
            case 4: _mqttMinLogLevel = LogLevel::ERROR; break;
            case 5: _mqttMinLogLevel = LogLevel::FATAL; break;
            default: _mqttMinLogLevel = LogLevel::INFO; break; // Default fallback
        }
        Serial.printf("[DEBUG] Updated MQTT minimum log level to %u\n", _mqttLogLevelInt); // Cannot use LOG_DEBUG here to avoid recursion (this is called in _initializeLogQueue)
    }

    static void _setMqttLogLevel(const char* logLevel)
    {
        if (!acquireMutex(&_configMutex, CONFIG_MUTEX_TIMEOUT_MS)) {
            LOG_ERROR("Failed to acquire configuration mutex for setting MQTT log level");
            return;
        }

        if (logLevel == nullptr) {
            LOG_ERROR("Invalid MQTT log level provided");
            releaseMutex(&_configMutex);
            return;
        }

        // Convert string to integer
        uint8_t levelInt = DEFAULT_MQTT_LOG_LEVEL_INT; // Default fallback
        if (strcmp(logLevel, "VERBOSE") == 0) levelInt = 0;
        else if (strcmp(logLevel, "DEBUG") == 0) levelInt = 1;
        else if (strcmp(logLevel, "INFO") == 0) levelInt = 2;
        else if (strcmp(logLevel, "WARNING") == 0) levelInt = 3;
        else if (strcmp(logLevel, "ERROR") == 0) levelInt = 4;
        else if (strcmp(logLevel, "FATAL") == 0) levelInt = 5;
        else {
            LOG_ERROR("Invalid log level: %s", logLevel);
            releaseMutex(&_configMutex);
            return;
        }

        _mqttLogLevelInt = levelInt;
        _updateMqttMinLogLevel();
        _saveMqttLogLevelToPreferences(_mqttLogLevelInt);
        releaseMutex(&_configMutex);

        LOG_DEBUG("MQTT log level set to %s (%d)", logLevel, _mqttLogLevelInt);
    }

    static void _saveCloudServicesEnabledToPreferences(bool enabled) {
        Preferences prefs;
        
        prefs.begin(PREFERENCES_NAMESPACE_MQTT, false);
        size_t bytesWritten = prefs.putBool(MQTT_PREFERENCES_IS_CLOUD_SERVICES_ENABLED_KEY, enabled);
        if (bytesWritten == 0) LOG_ERROR("Failed to save cloud services enabled preference");

        prefs.end();
    }

    static void _saveSendPowerDataEnabledToPreferences(bool enabled) {
        Preferences prefs;

        prefs.begin(PREFERENCES_NAMESPACE_MQTT, false);
        size_t bytesWritten = prefs.putBool(MQTT_PREFERENCES_SEND_POWER_DATA_KEY, enabled);
        if (bytesWritten == 0) LOG_ERROR("Failed to save send power data enabled preference");
        
        prefs.end();
    }

    static void _saveSendGridDataEnabledToPreferences(bool enabled) {
        Preferences prefs;

        prefs.begin(PREFERENCES_NAMESPACE_MQTT, false);
        size_t bytesWritten = prefs.putBool(MQTT_PREFERENCES_SEND_GRID_DATA_KEY, enabled);
        if (bytesWritten == 0) LOG_ERROR("Failed to save send grid data enabled preference");

        prefs.end();
    }

    static void _saveMeterPublishThresholdBytesToPreferences(uint32_t bytes) {
        Preferences prefs;

        prefs.begin(PREFERENCES_NAMESPACE_MQTT, false);
        size_t bytesWritten = prefs.putUInt(MQTT_PREFERENCES_METER_PUBLISH_THRESHOLD_KEY, bytes);
        if (bytesWritten == 0) LOG_ERROR("Failed to save meter publish threshold preference");

        prefs.end();
    }

    static void _saveMeterPublishMaxIntervalMsToPreferences(uint32_t intervalMs) {
        Preferences prefs;

        prefs.begin(PREFERENCES_NAMESPACE_MQTT, false);
        size_t bytesWritten = prefs.putUInt(MQTT_PREFERENCES_METER_PUBLISH_INTERVAL_KEY, intervalMs);
        if (bytesWritten == 0) LOG_ERROR("Failed to save meter publish max interval preference");

        prefs.end();
    }

    static void _saveMqttLogLevelToPreferences(uint8_t logLevel) {
        Preferences prefs;

        prefs.begin(PREFERENCES_NAMESPACE_MQTT, false);
        size_t bytesWritten = prefs.putUChar(MQTT_PREFERENCES_MQTT_LOG_LEVEL_KEY, logLevel);
        if (bytesWritten == 0) {
            LOG_ERROR("Failed to save MQTT log level preference: %d", logLevel);
        }
        
        prefs.end();
    }

    // Task management
    // ===============

    static void _startTask()
    {
        if (!_task.canStart()) {
            LOG_DEBUG("MQTT task is already running");
            return;
        }

        LOG_DEBUG("Starting MQTT task");

        if (!_initializeLogQueue()) {
            LOG_ERROR("Failed to initialize MQTT log queue");
            return;
        }

        if (!_initializeMeterQueue()) {
            LOG_ERROR("Failed to initialize MQTT meter queue");
            return;
        }

        LOG_DEBUG("Starting MQTT task with %d bytes stack", MQTT_TASK_STACK_SIZE);

        BaseType_t result = xTaskCreate(
            _mqttTask,
            MQTT_TASK_NAME,
            MQTT_TASK_STACK_SIZE,
            nullptr,
            MQTT_TASK_PRIORITY,
            &_task.handle);

        if (result != pdPASS) {
            LOG_ERROR("Failed to create MQTT task (free %lu, maxAlloc %lu)", ESP.getFreeHeap(), ESP.getMaxAllocHeap());
            _task.handle = nullptr;
        }
    }

    void supervise() {
        static uint64_t lastCheckMs = 0;
        static uint64_t silenceMs = 0;
        static uint64_t lowMemoryMs = 0;
        static uint64_t lastConnections = 0;
        uint64_t elapsedMs = millis64() - lastCheckMs;
        lastCheckMs += elapsedMs;
        if (isRestartInProgress()) return;

        uint32_t otaDeadlineSec = _otaDeadlineSec; // Read once: the OTA task can clear it
        if (otaDeadlineSec != 0 && millis64() / 1000 >= otaDeadlineSec) setRestartSystem("The firmware update is not going forward");
        if (_otaValidationPending && _otaValidationTaskHandle == nullptr && !_isOtaBusy()) _checkPendingOtaValidation();

        bool cloudExpected = _cloudServicesEnabled && SetupCheck::isSetupDone();
        if (cloudExpected && _certificatesLoaded && _task.handle == nullptr && acquireMutex(&_configMutex)) {
            if (_cloudServicesEnabled) _startTask(); // Not if disabled just now
            releaseMutex(&_configMutex);
        }

        bool sessionHeld = _lastConnectedState && statistics.mqttConnections == lastConnections; // For the whole time since the last check
        lastConnections = statistics.mqttConnections;
        bool cutOff = cloudExpected && !sessionHeld && !_isOtaBusy(); // An update has its own deadline
        if (!cutOff) lowMemoryMs = 0; // One check with enough memory does not reset it: a dropped session frees its own for a while
        if (!cloudExpected || _cloudAnswered) {
            _cloudAnswered = false;
            silenceMs = 0;
        }
        // Short of memory, a meter can also crash before the checks below restart it. Crashes in the first minutes belong to the boot recovery
        if (_updateBootRequest != UPDATE_BOOT_REQUEST_MAGIC) { // Set by a restart that still waits for the minimum uptime
            bool afterCrash = cutOff && !_updateBoot && millis64() >= COUNTERS_RESET_TIMEOUT;
            _updateBootRequest = afterCrash ? UPDATE_BOOT_AFTER_CRASH_MAGIC : 0;
        }
        if (!cloudExpected || !CustomNet::isFullyConnected()) return; // Link recovery belongs to the network layer

        silenceMs += elapsedMs;
        size_t largestBlock = heap_caps_get_largest_free_block(MALLOC_CAP_DMA); // What TLS needs. ESP.getMaxAllocHeap() also counts the RTC memory
        if (cutOff && largestBlock < CLOUD_MIN_FREE_BLOCK) lowMemoryMs += elapsedMs;
        // Also in an internet outage: with so little memory the network does not work either, so there is no way to tell
        if (lowMemoryMs >= CLOUD_MAX_LOW_MEMORY_BEFORE_RESTART_MS && millis64() >= CLOUD_MIN_UPTIME_BEFORE_LOW_MEMORY_RESTART_MS) {
            LOG_ERROR("Not enough memory to stay connected to the cloud (free %lu, largest block %zu)", ESP.getFreeHeap(), largestBlock);
            lowMemoryMs = 0;
            restartIntoUpdateBoot("Not enough memory to stay connected to the cloud");
        } else if (silenceMs >= CLOUD_MAX_SILENCE_BEFORE_RESTART_MS) {
            silenceMs = 0;
            restartIntoUpdateBoot("No answer from the cloud for 24 hours");
        }
    }

    static void _resetTaskState() {
        _nextMqttConnectionAttemptMillis = 0;
        _mqttConnectionAttempt = 0;
        _reliableRetryAtMs = 0;

        // A minute held from before a stop (cloud disabled, buffer cleared) must not be written back
        _nextOfflineCaptureUnixSecond = 0;
        _heldCaptureCount = 0;
    }

    static void _mqttTask(void *parameter)
    {
        LOG_DEBUG("MQTT task started");

        do {
            _resetTaskState();
            while (!_task.stopRequested) _mqttTaskPass();

            _flushHeldCapture(); // An unconfirmed live minute must survive the restart, so before anything that can block
            if (_lastDataDeadlineMs > 0) _publishLastData();
            _clientMqtt.reset();
            _lastConnectedState = false;
            Tunnel::setCloudConnected(false); // cloud services off: the tunnel's reconnect grace starts now
            Collector::setCloudConnected(false);
            LOG_DEBUG("MQTT task stopping");
        } while (!_task.isOver());
        vTaskDelete(nullptr);
    }

    static void _mqttTaskPass()
    {
        TASK_HEARTBEAT(_mqttHeartbeat);

        bool connectedNow = false;
        bool linkUp = CustomNet::isFullyConnected();
        if (linkUp) {
            if (_clientMqtt.online()) {
                connectedNow = true;
                _lastConnectedState = true; // before the pass: a long first pass after a reconnect is not an outage
                _handleConnectedState();
            } else {
                _handleConnecting();
            }
        }
        if (_task.stopRequested) return; // Cloud switched off during the connect: no minute of after that is captured
        _lastConnectedState = connectedNow;
        Tunnel::setCloudConnected(connectedNow);
        if (!connectedNow) Collector::setCloudConnected(false); // link or TCP gone between loops; true comes from _handleConnectedState
        _checkOfflineEnergyCapture(connectedNow);

        // Wake early on notification (e.g. pushAlarm's requestImmediatePublish)
        // instead of waiting the full interval.
        uint32_t notifiedBits = 0;
        xTaskNotifyWait(0, ULONG_MAX, &notifiedBits,
                        pdMS_TO_TICKS(Tunnel::isActive() || _clientMqtt.hasInbound() ? MQTT_LOOP_INTERVAL_BUSY : MQTT_LOOP_INTERVAL));

        if (notifiedBits & TASK_NOTIFY_SHUTDOWN_BIT) _task.stopRequested = true;
    }

    // Topic management
    // ================

    // Product is a runtime (factory-NVS) value, not a build flag, so the topic
    // namespace segment and Basic Ingest rule names are picked here rather than
    // at compile time (see awsconfig.h).
    static const char* _selectByProduct(const char* homeValue, const char* homeProValue) {
        return (globalHwProfile->product == ProductLine::HOMEPRO) ? homeProValue : homeValue;
    }

    static const char* _topicProductSegment() { return _selectByProduct(MQTT_TOPIC_2_HOME, MQTT_TOPIC_2_HOMEPRO); }

    static void _constructMqttTopicReservedThings(const char* finalTopic, char* topicBuffer, size_t topicBufferSize) {
        // Example: $aws/things/588c81c47a5c/jobs/notify-next
        snprintf(
            topicBuffer,
            topicBufferSize,
            "%s/%s/%s",
            MQTT_THINGS,
            DEVICE_ID,
            finalTopic
        );

        LOG_DEBUG("Constructing MQTT reserved things topic for %s | %s", finalTopic, topicBuffer);
    }

    static void _constructMqttTopicWithRule(const char* ruleName, const char* finalTopic, char* topicBuffer, size_t topicBufferSize) {
        snprintf(
            topicBuffer,
            topicBufferSize,
            "%s/%s/%s/%s/%s/%s/%s",
            MQTT_BASIC_INGEST,
            ruleName,
            MQTT_TOPIC_1,
            _topicProductSegment(),
            MQTT_TOPIC_VERSION,
            DEVICE_ID,
            finalTopic
        );

        LOG_DEBUG("Constructing MQTT topic with rule for %s | %s", finalTopic, topicBuffer);
    }

    static void _constructMqttTopic(const char* finalTopic, char* topicBuffer, size_t topicBufferSize) {
        snprintf(
            topicBuffer,
            topicBufferSize,
            "%s/%s/%s/%s/%s",
            MQTT_TOPIC_1,
            _topicProductSegment(),
            MQTT_TOPIC_VERSION,
            DEVICE_ID,
            finalTopic
        );

        LOG_DEBUG("Constructing MQTT topic for %s | %s", finalTopic, topicBuffer);
    }

    // AWS IoT Commands execution topic: $aws/commands/things/<thing>/executions/
    // <executionId>/<verb>. executionId is "+" for the subscribe wildcard; verb is
    // "request/json" or "response/json".
    static void _constructCommandTopic(const char* executionId, const char* verb,
                                       char* topicBuffer, size_t topicBufferSize) {
        snprintf(topicBuffer, topicBufferSize, "%s/commands/things/%s/executions/%s/%s",
                 AWS_TOPIC, DEVICE_ID, executionId, verb);
    }

    static void _setupTopics() {
        _setTopicMeter();
        _setTopicGrid();
        _setTopicEnergy();
        _setTopicSystemDynamic();
        _setTopicStatistics();
        _setTopicCrash();
        _setTopicLog();
        _setTopicAlarm();

        LOG_DEBUG("MQTT topics setup complete");
    }

    static void _setTopicMeter() { _constructMqttTopicWithRule(_selectByProduct(AWS_IOT_CORE_RULE_METER_HOME, AWS_IOT_CORE_RULE_METER_HOMEPRO), MQTT_TOPIC_METER, _mqttTopicMeter, sizeof(_mqttTopicMeter)); }
    static void _setTopicGrid() { _constructMqttTopicWithRule(_selectByProduct(AWS_IOT_CORE_RULE_GRID_HOME, AWS_IOT_CORE_RULE_GRID_HOMEPRO), MQTT_TOPIC_GRID, _mqttTopicGrid, sizeof(_mqttTopicGrid)); }
    static void _setTopicEnergy() { _constructMqttTopicWithRule(_selectByProduct(AWS_IOT_CORE_RULE_ENERGY_HOME, AWS_IOT_CORE_RULE_ENERGY_HOMEPRO), MQTT_TOPIC_ENERGY, _mqttTopicEnergy, sizeof(_mqttTopicEnergy)); }
    static void _setTopicSystemDynamic() { _constructMqttTopic(MQTT_TOPIC_SYSTEM_DYNAMIC, _mqttTopicSystemDynamic, sizeof(_mqttTopicSystemDynamic)); }
    static void _setTopicStatistics() { _constructMqttTopic(MQTT_TOPIC_STATISTICS, _mqttTopicStatistics, sizeof(_mqttTopicStatistics)); }
    static void _setTopicCrash() { _constructMqttTopic(MQTT_TOPIC_CRASH, _mqttTopicCrash, sizeof(_mqttTopicCrash)); }
    static void _setTopicLog() { _constructMqttTopicWithRule(_selectByProduct(AWS_IOT_CORE_RULE_LOG_HOME, AWS_IOT_CORE_RULE_LOG_HOMEPRO), MQTT_TOPIC_LOG, _mqttTopicLog, sizeof(_mqttTopicLog)); }
    static void _setTopicAlarm() { _constructMqttTopicWithRule(_selectByProduct(AWS_IOT_CORE_RULE_ALARM_HOME, AWS_IOT_CORE_RULE_ALARM_HOMEPRO), MQTT_TOPIC_ALARM, _mqttTopicAlarm, sizeof(_mqttTopicAlarm)); }

    static void _subscribeToTopics() {
        _subscribeAwsIotJobs();
        // IoT Commands request topic (payload-format pinned to "json"; see
        // MQTT_IOT_COMMANDS_SUBSCRIBE_ENABLED). The earlier '+' at the payload-format
        // position was an unsupported reserved-topic subscribe -> broker CLIENT_ERROR
        // reconnect storm; the corrected topic is safe even before a dispatcher exists.
        if (MQTT_IOT_COMMANDS_SUBSCRIBE_ENABLED) _subscribeIotCommands();
        Shadow::onMqttConnected(); // subscribe shadow deltas + queue initial reports
        const char* tunnelTopic = Tunnel::downlinkTopic();
        if (tunnelTopic != nullptr && !_clientMqtt.subscribe(tunnelTopic, 0)) LOG_WARNING("Failed to re-subscribe the tunnel topic");

        LOG_DEBUG("Subscribed to topics");
    }

    static void _subscribeIotCommands() {
        // AWS IoT Commands request topic. '+' is the execution-id wildcard only;
        // the payload-format segment must be a concrete value ("json"), NOT a '+'
        // wildcard. A '+' there is an unsupported reserved-topic subscribe and the
        // broker drops the whole session with CLIENT_ERROR (the ~1.2 s reconnect
        // storm we hit). The cloud dispatcher must create commands with contentType
        // application/json to match. Policy AllowSubscribe covers
        // $aws/commands/things/<thing>/*.
        char topic[MQTT_TOPIC_BUFFER_SIZE];
        _constructCommandTopic("+", "request/json", topic, sizeof(topic));
        if (_clientMqtt.subscribe(topic, MQTT_TOPIC_SUBSCRIBE_QOS)) {
            LOG_DEBUG("Subscribed to IoT Commands: %s", topic);
        } else {
            LOG_WARNING("Failed to subscribe to IoT Commands: %s", topic);
        }
    }

    static void _subscribeAwsIotJobs() {
        char jobNotifyTopic[MQTT_TOPIC_BUFFER_SIZE];
        _constructMqttTopicReservedThings("jobs/notify-next", jobNotifyTopic, sizeof(jobNotifyTopic));
        
        char jobsAcceptedTopic[MQTT_TOPIC_BUFFER_SIZE];
        _constructMqttTopicReservedThings("jobs/get/accepted", jobsAcceptedTopic, sizeof(jobsAcceptedTopic));

        char jobAcceptedTopic[MQTT_TOPIC_BUFFER_SIZE];
        _constructMqttTopicReservedThings("jobs/+/get/accepted", jobAcceptedTopic, sizeof(jobAcceptedTopic));

        // Rejected only: /update/accepted would echo every progress update back
        char jobUpdateRejectedTopic[MQTT_TOPIC_BUFFER_SIZE];
        _constructMqttTopicReservedThings("jobs/+/update/rejected", jobUpdateRejectedTopic, sizeof(jobUpdateRejectedTopic));

        LOG_DEBUG("Attempting to subscribe to: %s", jobNotifyTopic);
        if (_clientMqtt.subscribe(jobNotifyTopic, MQTT_TOPIC_SUBSCRIBE_QOS)) {
            LOG_DEBUG("Subscribed to AWS IoT Jobs notify topic: %s", jobNotifyTopic);
        } else {
            LOG_WARNING("Failed to subscribe to AWS IoT Jobs notify topic: %s", jobNotifyTopic);
        }
        
        LOG_DEBUG("Attempting to subscribe to: %s", jobsAcceptedTopic);
        if (_clientMqtt.subscribe(jobsAcceptedTopic, MQTT_TOPIC_SUBSCRIBE_QOS)) {
            LOG_DEBUG("Subscribed to AWS IoT Jobs accepted topic: %s", jobsAcceptedTopic);
        } else {
            LOG_WARNING("Failed to subscribe to AWS IoT Jobs accepted topic: %s", jobsAcceptedTopic);
        }

        LOG_DEBUG("Attempting to subscribe to: %s", jobAcceptedTopic);
        if (_clientMqtt.subscribe(jobAcceptedTopic, MQTT_TOPIC_SUBSCRIBE_QOS)) {
            LOG_DEBUG("Subscribed to AWS IoT Job accepted topic: %s", jobAcceptedTopic);
        } else {
            LOG_WARNING("Failed to subscribe to AWS IoT Job accepted topic: %s", jobAcceptedTopic);
        }

        if (_clientMqtt.subscribe(jobUpdateRejectedTopic, MQTT_TOPIC_SUBSCRIBE_QOS)) {
            LOG_DEBUG("Subscribed to AWS IoT Job update rejected topic: %s", jobUpdateRejectedTopic);
        } else {
            LOG_WARNING("Failed to subscribe to AWS IoT Job update rejected topic: %s", jobUpdateRejectedTopic);
        }
    }

    // Subscription callback handler
    // =============================

    static void _subscribeCallback(const char* topic, const uint8_t* payload, size_t length)
    {
        if (payload == nullptr) {
            LOG_WARNING("MQTT message from topic %s ignored: %zu bytes, limit %u or no memory", topic, length, MQTT_MAX_INBOUND_BYTES);
            return;
        }
        const char* message = (const char*)payload; // NUL-terminated by the client

        LOG_DEBUG("Received MQTT message from %s", topic);

        if (Shadow::routeMessage(topic, message)) { /* handled by shadow module (copy + flag only) */ }
        // Only the subscribed request topic (.../executions/<id>/request/json) is an
        // inbound command. Match it precisely - matching any "/commands/things/" topic
        // also catches AWS's own .../response/rejected/json echo of our status publish,
        // which has no 'operation', gets re-rejected, and echoes again -> infinite
        // publish loop hammering the broker.
        else if (strstr(topic, "/commands/things/") != nullptr && endsWith(topic, "/request/json")) _queueCommand(topic, message);
        else if (strstr(topic, "/commands/things/") != nullptr) {
            // AWS echoed our own command-status publish back (e.g. rejecting a status
            // for an unknown/expired execution). Never reprocess it - just note it.
            LOG_DEBUG("Ignoring non-request command topic: %s", topic);
        }
        else if (strstr(topic, MQTT_TOPIC_SUBSCRIBE_JOBS)) _handleAwsIotJobMessage(message, topic);
        else LOG_WARNING("Unknown MQTT topic received: %s", topic);
    }

    // AWS IoT Commands (transient operations)
    // =======================================

    // reasonCode MUST match the AWS IoT Commands pattern [A-Z0-9_-]+ (uppercase);
    // a lowercase code makes AWS reject the status update. reasonDescription is free text.
    static void _publishCommandStatus(const char* executionId, const char* status,
                                       const char* reasonCode, const char* reasonDescription) {
        char topic[MQTT_TOPIC_BUFFER_SIZE];
        _constructCommandTopic(executionId, "response/json", topic, sizeof(topic));

        SpiRamAllocator allocator;
        JsonDocument doc(&allocator);
        doc["status"] = status;
        if (reasonCode != nullptr) {
            doc["statusReason"]["reasonCode"] = reasonCode;
            if (reasonDescription != nullptr) doc["statusReason"]["reasonDescription"] = reasonDescription;
        }

        if (_publishJson(doc, topic)) LOG_DEBUG("Command %s status '%s' published", executionId, status);
        else LOG_WARNING("Failed to publish command %s status '%s'", executionId, status);
    }

    // Parses the executionId from the topic, validates, dispatches the operation
    // and publishes IN_PROGRESS then a terminal status. Runs on the MQTT task
    // (from the RX callback or the dev injection drain) so publishing is safe.
    static void _handleCommandExecution(const char* topic, const char* message) {
        char executionId[NAME_BUFFER_SIZE];
        if (!ShadowLogic::extractExecutionId(topic, executionId, sizeof(executionId))) {
            LOG_WARNING("Could not extract executionId from command topic: %s", topic);
            return;
        }

        SpiRamAllocator allocator;
        JsonDocument doc(&allocator);
        DeserializationError error = deserializeJson(doc, message);
        if (error) {
            LOG_ERROR("Failed to parse command %s payload (%s)", executionId, error.c_str());
            _publishCommandStatus(executionId, "FAILED", "BAD_PAYLOAD", "Could not parse command JSON");
            return;
        }

        const char* operation = doc["operation"].as<const char*>();
        if (operation == nullptr) {
            LOG_WARNING("Command %s missing 'operation'", executionId);
            _publishCommandStatus(executionId, "REJECTED", "MISSING_OPERATION", "No 'operation' field");
            return;
        }

        // Staleness guard. MQTT 3.1.1 carries no server timestamp, so this relies
        // on the command payload providing 'created_at' (unix seconds); absent it,
        // the guard is skipped (logged) - see the cloud contract in doc 07.
        uint64_t createdAt = doc["created_at"] | 0ULL;
        if (ShadowLogic::isCommandStale(createdAt, CustomTime::getUnixTime(), COMMAND_MAX_AGE_SECONDS)) {
            LOG_WARNING("Command %s (%s) is stale (created %llu); rejecting", executionId, operation, createdAt);
            _publishCommandStatus(executionId, "REJECTED", "STALE_COMMAND", "Command older than the staleness window");
            return;
        }
        if (createdAt == 0) LOG_DEBUG("Command %s has no created_at; staleness guard skipped", executionId);

        LOG_INFO("Processing command %s: %s", executionId, operation);
        _publishCommandStatus(executionId, "IN_PROGRESS", nullptr, nullptr);

        if (strcmp(operation, "restart") == 0) {
            _publishCommandStatus(executionId, "SUCCEEDED", nullptr, nullptr);
            delay(2000); // let the status flush before the reboot (same pattern as OTA)
            setRestartSystem("Command: restart");
        } else if (strcmp(operation, "factory_reset") == 0) {
            const char* confirm = doc["confirm"].as<const char*>();
            if (confirm == nullptr || strcmp(confirm, DEVICE_ID) != 0) {
                LOG_WARNING("Command %s factory_reset confirm mismatch", executionId);
                _publishCommandStatus(executionId, "REJECTED", "CONFIRM_MISMATCH", "confirm must equal the device id");
                return;
            }
            _publishCommandStatus(executionId, "SUCCEEDED", nullptr, nullptr);
            delay(2000);
            setRestartSystem("Command: factory_reset", true); // wipe user NVS, keep factory, reboot
        } else if (strcmp(operation, "energy_reset") == 0) {
            JsonVariantConst channels = doc["channels"];
            if (channels.is<const char*>() && strcmp(channels.as<const char*>(), "all") == 0) {
                Ade7953::resetEnergyValues();
                LOG_INFO("Command %s: reset energy for all channels", executionId);
            } else if (channels.is<const char*>()) {
                // AWS IoT Commands params are string-typed end-to-end, so this is the
                // only shape the cloud can actually deliver for a selective reset
                // (e.g. "5" or "0,2,5"). See ShadowLogic::parseChannelList.
                uint8_t indices[MAX_CHANNEL_COUNT];
                bool invalidTokenSeen = false;
                size_t count = ShadowLogic::parseChannelList(channels.as<const char*>(), globalHwProfile->totalChannelCount,
                                                               indices, MAX_CHANNEL_COUNT, &invalidTokenSeen);
                if (count == 0) {
                    _publishCommandStatus(executionId, "REJECTED", "BAD_CHANNELS", "channels string contained no valid channel index");
                    return;
                }
                if (invalidTokenSeen) LOG_WARNING("Command %s: invalid token(s) in energy_reset channels list", executionId);
                for (size_t i = 0; i < count; i++) Ade7953::resetChannelEnergyValues(indices[i]);
                LOG_INFO("Command %s: reset energy for listed channels", executionId);
            } else if (channels.is<JsonArrayConst>()) {
                for (JsonVariantConst ch : channels.as<JsonArrayConst>()) {
                    if (!ch.is<int>()) continue;
                    uint8_t idx = (uint8_t)ch.as<int>();
                    if (isChannelValid(idx)) Ade7953::resetChannelEnergyValues(idx);
                    else LOG_WARNING("Command %s: invalid channel %u in energy_reset", executionId, idx);
                }
                LOG_INFO("Command %s: reset energy for listed channels", executionId);
            } else {
                _publishCommandStatus(executionId, "REJECTED", "BAD_CHANNELS", "channels must be \"all\", a comma-separated index string, or an array of indices");
                return;
            }
            _publishCommandStatus(executionId, "SUCCEEDED", nullptr, nullptr);
        } else if (strcmp(operation, "issue_ack") == 0) {
            // Same two payload shapes as the local REST issue-ack endpoint
            // (customserver.cpp's ackIssueHandler): {"all": true} or
            // {"code": "...", "channel": <optional>}. AWS IoT Commands deliver
            // params string-typed end-to-end (same constraint as energy_reset's
            // channels above), so "all" and "channel" each also accept their
            // string-encoded form.
            JsonVariantConst all = doc["all"];
            bool ackAllRequested = (all.is<bool>() && all.as<bool>()) ||
                                   (all.is<const char*>() && strcmp(all.as<const char*>(), "true") == 0);
            if (ackAllRequested) {
                uint32_t ackedCount = IssueRegistry::ackAll();
                LOG_INFO("Command %s: acknowledged %lu issue(s)", executionId, (unsigned long)ackedCount);
                _publishCommandStatus(executionId, "SUCCEEDED", nullptr, nullptr);
            } else if (!doc["code"].is<const char*>()) {
                _publishCommandStatus(executionId, "REJECTED", "MISSING_CODE", "No 'code' (or 'all') field");
            } else {
                uint8_t channel = ISSUE_GLOBAL_SCOPE;
                JsonVariantConst channelField = doc["channel"];
                if (channelField.is<uint8_t>()) {
                    channel = channelField.as<uint8_t>();
                } else if (channelField.is<const char*>()) {
                    // Falls back to ISSUE_GLOBAL_SCOPE on an invalid/out-of-range
                    // digit string; a bogus channel then just misses in ack()
                    // below and reports NO_SUCH_ISSUE rather than misparsing.
                    ShadowLogic::parseChannelIndex(channelField.as<const char*>(), globalHwProfile->totalChannelCount, &channel);
                }
                if (IssueRegistry::ack(doc["code"].as<const char*>(), channel)) {
                    _publishCommandStatus(executionId, "SUCCEEDED", nullptr, nullptr);
                } else {
                    _publishCommandStatus(executionId, "REJECTED", "NO_SUCH_ISSUE", "Unknown issue code or no matching instance");
                }
            }
        } else if (strcmp(operation, "firmware_rollback") == 0) {
            // Boot the passive OTA partition without a download (#237). The required
            // expected_sha256 makes QoS1 redelivery idempotent (a duplicate matches
            // the now-running slot and no-ops) and refuses to boot a partial or
            // unknown image. A fingerprint, not a version: see getOtherPartitionSha256.
            const char* expectedSha = doc["expected_sha256"].is<const char*>()
                                          ? doc["expected_sha256"].as<const char*>()
                                          : nullptr;

            char runningSha[SHA256_HEX_BUFFER_SIZE] = {0};
            char passiveSha[SHA256_HEX_BUFFER_SIZE] = {0};
            getRunningPartitionSha256(runningSha, sizeof(runningSha));
            bool passiveReadable = getOtherPartitionSha256(passiveSha, sizeof(passiveSha));

            switch (RollbackLogic::decide(expectedSha, passiveReadable, passiveSha, runningSha)) {
                case RollbackLogic::Decision::MISSING_SHA:
                    _publishCommandStatus(executionId, "REJECTED", "MISSING_SHA256", "expected_sha256 must be 64 hex chars");
                    break;
                case RollbackLogic::Decision::NO_TARGET:
                    _publishCommandStatus(executionId, "REJECTED", "NO_ROLLBACK_TARGET", "Passive partition has no valid firmware");
                    break;
                case RollbackLogic::Decision::MISMATCH:
                    _publishCommandStatus(executionId, "REJECTED", "TARGET_MISMATCH", "expected_sha256 matches neither partition");
                    break;
                case RollbackLogic::Decision::NOOP_ALREADY_DONE:
                    // Redelivery after a completed rollback: success, touch nothing.
                    LOG_INFO("Command %s: already running expected firmware, no-op", executionId);
                    _publishCommandStatus(executionId, "SUCCEEDED", nullptr, nullptr);
                    break;
                case RollbackLogic::Decision::PROCEED:
                    switch (attemptFirmwareRollback("Command: firmware_rollback")) {
                        case FirmwareRollbackResult::SUCCESS:
                            // The restart task shuts other services down before
                            // Mqtt::stop(), leaving time for this publish to flush.
                            _publishCommandStatus(executionId, "SUCCEEDED", nullptr, nullptr);
                            delay(2000); // let the status flush before the reboot (same pattern as restart)
                            break;
                        case FirmwareRollbackResult::RESTART_BLOCKED:
                            _publishCommandStatus(executionId, "FAILED", "ROLLBACK_FAILED", "Restart blocked; boot partition unchanged");
                            break;
                        case FirmwareRollbackResult::INVALID_IMAGE:
                            _publishCommandStatus(executionId, "FAILED", "ROLLBACK_FAILED", "Passive image failed validation");
                            break;
                    }
                    break;
            }
        } else if (strcmp(operation, "gateway") == 0) {
            _handleGatewayCommand(executionId, doc);
        } else {
            LOG_WARNING("Unknown command operation: %s", operation);
            _publishCommandStatus(executionId, "REJECTED", "UNKNOWN_OPERATION", operation);
        }
    }

    // LAN gateway (openspec capability: lan-gateway). Only the envelope is checked
    // here; the primitive runs in the gateway task and its terminal status comes
    // back through _drainGatewayResult, so nothing slow ever runs on this task.
    // `args` arrives as base64 JSON from the cloud template (no quoting issues in
    // awsJsonSubstitution) or as a plain object from the dev inject harness.
    static void _handleGatewayCommand(const char* executionId, JsonDocument& doc) {
        GatewayLogic::Op op = GatewayLogic::parseOp(doc["op"].as<const char*>());
        const char* status = "REJECTED";
        const char* reasonCode = nullptr;
        const char* description = nullptr;
        if (op == GatewayLogic::Op::TUNNEL_OPEN || op == GatewayLogic::Op::TUNNEL_CLOSE) {
            _handleTunnelCommand(executionId, op, doc);
            return;
        }
        if (!Gateway::isEnabled()) {
            reasonCode = "GATEWAY_DISABLED";
            description = "Enable the gateway from the cloud (system shadow gateway_enabled)";
        } else if (op == GatewayLogic::Op::COLLECTOR_STATUS) {
            _handleCollectorStatus(executionId, doc);
            return;
        } else if (op == GatewayLogic::Op::UNKNOWN) {
            reasonCode = "UNKNOWN_OP";
            description = "op must be ping, net_scan, http_request, https_request, tls_probe, modbus_read, modbus_write, udp_send, tcp_request, wifi_scan, discover, udp_listen, mdns_query, mqtt_publish, batch, secret_set, secret_delete, tunnel_open, tunnel_close or collector_status";
        } else {
            switch (Gateway::submit(executionId, op, doc["args"])) {
                case Gateway::SubmitResult::ACCEPTED:
                    LOG_DEBUG("Gateway command %s (%s) handed to the gateway task", executionId, GatewayLogic::opName(op));
                    return;
                case Gateway::SubmitResult::NOT_ENABLED:
                    reasonCode = "GATEWAY_DISABLED";
                    description = "Enable the gateway from the cloud (system shadow gateway_enabled)";
                    break;
                case Gateway::SubmitResult::BUSY:
                    reasonCode = "GATEWAY_BUSY";
                    description = "Another gateway request is running";
                    break;
                case Gateway::SubmitResult::BAD_ARGS:
                    reasonCode = "BAD_ARGS";
                    description = "args must be a JSON object or base64-encoded JSON";
                    break;
                case Gateway::SubmitResult::NO_MEMORY:
                    status = "FAILED";
                    reasonCode = "NO_MEMORY";
                    description = "Could not queue the request";
                    break;
            }
        }
        LOG_WARNING("Gateway command %s %s: %s", executionId, status, reasonCode);
        _publishCommandStatus(executionId, status, reasonCode, description);
    }

    // collector_status (openspec capability: lan-collector): answered here from the
    // collector's health snapshot, without the gateway slot. `args` as for the primitives.
    static void _handleCollectorStatus(const char* executionId, JsonDocument& doc) {
        SpiRamAllocator allocator;
        JsonDocument args(&allocator);
        const char* job = nullptr;
        if (!doc["args"].isNull()) {
            if (!Gateway::parseArgs(doc["args"], args) || !args.is<JsonObject>() || (!args["job"].isNull() && !args["job"].is<const char*>())) {
                _publishCommandStatus(executionId, "REJECTED", "BAD_ARGS", "args must be {} or {job}");
                return;
            }
            job = args["job"].as<const char*>();
        }
        JsonDocument response(&allocator);
        response["status"] = "SUCCEEDED";
        switch (Collector::statusToResult(job, response["result"].to<JsonObject>())) {
            case Collector::StatusResult::OK: break;
            case Collector::StatusResult::NO_SUCH_JOB:
                _publishCommandStatus(executionId, "REJECTED", "NO_SUCH_JOB", "No job with that id in the active set");
                return;
            case Collector::StatusResult::BUSY:
                _publishCommandStatus(executionId, "FAILED", "NO_MEMORY", "Collector status snapshot unavailable, retry");
                return;
        }
        char topic[MQTT_TOPIC_BUFFER_SIZE];
        _constructCommandTopic(executionId, "response/json", topic, sizeof(topic));
        if (!_publishJson(response, topic)) LOG_WARNING("Failed to publish collector_status %s", executionId);
    }

    static constexpr size_t COLLECTOR_HEADER_TS_BYTES = 32; // Room for a back-filled `ts`, terminator included

    // A queued `ts: null` header gets the reply time back-filled from `up` once
    // the clock is synchronised (`bootUnixMs`: Unix ms at uptime 0, 0 while unknown).
    // Returns the header length written to `out`, 0 when it does not fit.
    static size_t _collectorHeader(const uint8_t* part, size_t headerLength, uint64_t bootUnixMs, char* out, size_t cap) {
        static const char NULL_TS[] = "\"ts\":null,";
        const char* header = (const char*)part;
        if (headerLength >= cap) return 0;
        const char* at = bootUnixMs != 0 ? (const char*)memmem(header, headerLength, NULL_TS, sizeof(NULL_TS) - 1) : nullptr;
        const char* up = at != nullptr ? (const char*)memmem(header, headerLength, "\"up\":", 5) : nullptr;
        if (up == nullptr) {
            memcpy(out, header, headerLength);
            return headerLength;
        }
        uint64_t ts = bootUnixMs + strtoull(up + 5, nullptr, 10);
        size_t prefix = (size_t)(at - header);
        size_t rest = headerLength - prefix - (sizeof(NULL_TS) - 1);
        int n = snprintf(out, cap, "%.*s\"ts\":%llu,%.*s", (int)prefix, header, (unsigned long long)ts, (int)rest, at + sizeof(NULL_TS) - 1);
        return n > 0 && (size_t)n < cap ? (size_t)n : 0;
    }

    // Sends one collector message (header line, newline, bytes per part).
    static bool _publishCollectorMessage(const Collector::Message& message, void* context) {
        (void)context;
        char finalTopic[sizeof(MQTT_TOPIC_COLLECTOR) + 1 + CollectorLogic::SOURCE_ID_MAX + 1];
        char topic[MQTT_TOPIC_BUFFER_SIZE];
        snprintf(finalTopic, sizeof(finalTopic), "%s/%s", MQTT_TOPIC_COLLECTOR, message.sourceId);
        _constructMqttTopicWithRule(_selectByProduct(AWS_IOT_CORE_RULE_COLLECTOR_HOME, AWS_IOT_CORE_RULE_COLLECTOR_HOMEPRO), finalTopic, topic,
                                    sizeof(topic));
        size_t capacity = 0;
        for (size_t i = 0; i < message.count; i++) capacity += message.partBytes[i] + COLLECTOR_HEADER_TS_BYTES;
        uint8_t* payload = (uint8_t*)ps_malloc(capacity);
        if (payload == nullptr) {
            LOG_WARNING("No memory for a collector message of %zu bytes", capacity);
            return false;
        }
        uint64_t bootUnixMs = CustomTime::isTimeSynched() ? CustomTime::getUnixTimeMilliseconds() - millis64() : 0;
        size_t length = 0;
        for (size_t i = 0; i < message.count; i++) {
            size_t h = _collectorHeader(message.parts[i], message.headerLength[i], bootUnixMs, (char*)payload + length,
                                        message.headerLength[i] + COLLECTOR_HEADER_TS_BYTES);
            if (h == 0) {
                free(payload);
                return false;
            }
            length += h;
            // The newline and the payload follow the header in the part record.
            size_t rest = message.partBytes[i] - message.headerLength[i];
            memcpy(payload + length, message.parts[i] + message.headerLength[i], rest);
            length += rest;
        }
        return _publishReliable(Reliable::Collector, topic, payload, length);
    }

    static void _serviceCollector() {
        if (_readyForReliable()) Collector::drain(_publishCollectorMessage, nullptr);
    }

    // LAN tunnel (openspec capability: lan-tunnel). tunnel_open keeps its command
    // IN_PROGRESS for the whole session; its terminal status comes from
    // _serviceTunnel once the tunnel task has closed the session.
    static void _handleTunnelCommand(const char* executionId, GatewayLogic::Op op, JsonDocument& doc) {
        if (op == GatewayLogic::Op::TUNNEL_CLOSE) {
            if (Tunnel::closeFromCloud(doc["args"])) {
                LOG_INFO("Tunnel close requested by command %s", executionId);
                _publishCommandStatus(executionId, "SUCCEEDED", nullptr, nullptr);
            } else {
                LOG_WARNING("Tunnel close %s REJECTED: NO_SUCH_SESSION", executionId);
                _publishCommandStatus(executionId, "REJECTED", "NO_SUCH_SESSION", "No open tunnel session with that sid");
            }
            return;
        }

        const char* status = "REJECTED";
        const char* reasonCode = nullptr;
        const char* description = nullptr;
        if (_isOtaBusy()) {
            reasonCode = "OTA_IN_PROGRESS";
            description = "A firmware update is running";
        } else {
            char topicBase[MQTT_TOPIC_BUFFER_SIZE];
            _constructMqttTopic(MQTT_TOPIC_TUNNEL, topicBase, sizeof(topicBase));
            switch (Tunnel::open(executionId, doc["args"], topicBase, &description)) {
                case Tunnel::OpenResult::ACCEPTED:
                    if (!_clientMqtt.subscribe(Tunnel::downlinkTopic(), 0)) LOG_WARNING("Failed to subscribe the tunnel topic");
                    return;
                case Tunnel::OpenResult::NOT_ENABLED: reasonCode = "TUNNEL_DISABLED"; break;
                case Tunnel::OpenResult::BUSY: reasonCode = "TUNNEL_BUSY"; break;
                case Tunnel::OpenResult::BAD_ARGS: reasonCode = "BAD_ARGS"; break;
                case Tunnel::OpenResult::TARGET_NOT_PRIVATE: reasonCode = "TARGET_NOT_PRIVATE"; break;
                case Tunnel::OpenResult::TARGET_NOT_ALLOWED: reasonCode = "TARGET_NOT_ALLOWED"; break;
                case Tunnel::OpenResult::PORT_NOT_ALLOWED: reasonCode = "PORT_NOT_ALLOWED"; break;
                case Tunnel::OpenResult::NO_MEMORY:
                    status = "FAILED";
                    reasonCode = "NO_MEMORY";
                    break;
            }
        }
        LOG_WARNING("Tunnel open %s %s: %s", executionId, status, reasonCode);
        _publishCommandStatus(executionId, status, reasonCode, description);
    }

    // Publishes queued uplink frames (budgeted, QoS0), then the session's terminal
    // status once the tunnel task has closed it and every frame is out.
    static void _serviceTunnel() {
        if (!Tunnel::isActive()) return;
        const char* topic = Tunnel::uplinkTopic();
        const uint8_t* frame = nullptr;
        size_t length = 0;
        for (int i = 0; i < TUNNEL_MQTT_UPLINK_BUDGET && Tunnel::takeUplink(&frame, &length); i++) {
            _clientMqtt.publish(topic, frame, length); // a failed publish is resent by the ARQ
            Tunnel::releaseUplink();
        }

        char executionId[NAME_BUFFER_SIZE];
        char* responseJson = nullptr;
        if (!Tunnel::takeTerminal(executionId, sizeof(executionId), &responseJson)) return;
        _clientMqtt.unsubscribe(Tunnel::downlinkTopic());
        _publishCommandResponse(executionId, responseJson);
        Tunnel::finish();
    }

    // Publishes a finished command's response document (PSRAM JSON, freed here).
    // Not retried: if this publish fails the cloud sees the execution time out,
    // the same as any command whose status never arrives.
    static void _publishCommandResponse(const char* executionId, char* responseJson) {
        SpiRamAllocator allocator;
        JsonDocument doc(&allocator);
        if (responseJson == nullptr || deserializeJson(doc, responseJson)) {
            LOG_ERROR("Command response for %s is not valid JSON", executionId);
            doc.clear();
            doc["status"] = "FAILED";
            doc["statusReason"]["reasonCode"] = "INTERNAL_ERROR";
        }
        free(responseJson);
        char topic[MQTT_TOPIC_BUFFER_SIZE];
        _constructCommandTopic(executionId, "response/json", topic, sizeof(topic));
        if (_publishJson(doc, topic)) LOG_DEBUG("Command response %s published", executionId);
        else LOG_WARNING("Failed to publish command response %s", executionId);
    }

    static void _drainGatewayResult() {
        char executionId[NAME_BUFFER_SIZE];
        char* responseJson = nullptr;
        if (!Gateway::takeResult(executionId, sizeof(executionId), &responseJson)) return;
        LOG_DEBUG("Gateway result %s (%u bytes): %.300s", executionId, (unsigned)strlen(responseJson), responseJson);
        _publishCommandResponse(executionId, responseJson);
    }

    // The info shadow carries the gateway status (openspec add-gateway-discovery).
    // Reported once the status has been stable for GATEWAY_STATUS_DEBOUNCE_MS, so a
    // burst of commands publishes once and a command still running shows busy.
    static void _reportGatewayStatus() {
        static uint32_t reported = 0;
        static uint32_t seen = 0;
        static uint64_t changedAtMs = 0;
        uint32_t sequence = Gateway::statusSequence();
        if (sequence == reported) return;
        if (sequence != seen) {
            seen = sequence;
            changedAtMs = millis64();
            return;
        }
        if (millis64() - changedAtMs < GATEWAY_STATUS_DEBOUNCE_MS) return;
        Shadow::requestReport("info");
        reported = sequence;
    }

    // Command handoff. Both the broker RX path (_subscribeCallback) and the dev
    // inject copy the request out + stash it here; the MQTT task body drains it
    // through _handleCommandExecution. So the apply (per-channel NVS writes, up to
    // ~1 s) and the status publishes run in the task body, NEVER inside the
    // callback - same rule as shadow deltas (#138). Single slot is safe:
    // dispatchInbound() hands over one message and we drain every iteration. Overwrite
    // is warned, never silent, so a dropped command is always visible.
    static char* _pendingCmdTopic = nullptr;
    static char* _pendingCmdPayload = nullptr;

    static void _queueCommand(const char* topic, const char* payload) {
        if (topic == nullptr || payload == nullptr) return;
        size_t tlen = strlen(topic) + 1, plen = strlen(payload) + 1;
        char* t = (char*)ps_malloc(tlen);
        char* p = (char*)ps_malloc(plen);
        if (t == nullptr || p == nullptr) {
            if (t) free(t);
            if (p) free(p);
            LOG_ERROR("Failed to allocate pending command buffers");
            return;
        }
        memcpy(t, topic, tlen);
        memcpy(p, payload, plen);

        if (acquireMutex(&_configMutex, CONFIG_MUTEX_TIMEOUT_MS)) {
            if (_pendingCmdTopic != nullptr || _pendingCmdPayload != nullptr) {
                LOG_WARNING("Overwriting an undrained pending command; previous one dropped");
                if (_pendingCmdTopic) free(_pendingCmdTopic);
                if (_pendingCmdPayload) free(_pendingCmdPayload);
            }
            _pendingCmdTopic = t;
            _pendingCmdPayload = p;
            releaseMutex(&_configMutex);
        } else {
            free(t);
            free(p);
            LOG_ERROR("Failed to acquire mutex queuing command");
        }
    }

    static void _drainPendingCommand() {
        char* t = nullptr;
        char* p = nullptr;
        if (acquireMutex(&_configMutex, CONFIG_MUTEX_TIMEOUT_MS)) {
            t = _pendingCmdTopic;
            _pendingCmdTopic = nullptr;
            p = _pendingCmdPayload;
            _pendingCmdPayload = nullptr;
            releaseMutex(&_configMutex);
        }
        if (t != nullptr && p != nullptr) _handleCommandExecution(t, p);
        if (t) free(t);
        if (p) free(p);
    }

#ifdef ENV_DEV
    // Dev-only synthetic command injection: build the real request topic and route
    // it through the same queue + task-body drain the broker path uses.
    void injectCommandExecution(const char* executionId, const char* payload) {
        if (executionId == nullptr || payload == nullptr) return;
        char topic[MQTT_TOPIC_BUFFER_SIZE];
        _constructCommandTopic(executionId, "request/json", topic, sizeof(topic));
        _queueCommand(topic, payload);
        LOG_INFO("Injected synthetic command execution %s", executionId);
    }

    // Dev-only synthetic job injection: feeds a full jobs/notify-next payload
    // through the same validate-and-handle path the broker RX uses, so a fake or
    // unreachable firmware URL can exercise the download retry schedule without
    // minting a real job. Staged rather than handled inline for the same reason as
    // the command inject above: the caller is the web server task, and
    // _handleSingleJobExecution publishes IN_PROGRESS, which can block on the network.
    // Its own slot, so a job and a command cannot evict each other.
    static char* _pendingJobPayload = nullptr;

    void injectJobExecution(const char* payload) {
        if (payload == nullptr) return;
        size_t len = strlen(payload) + 1;
        char* p = (char*)ps_malloc(len);
        if (p == nullptr) {
            LOG_ERROR("Failed to allocate pending job buffer");
            return;
        }
        memcpy(p, payload, len);

        if (acquireMutex(&_configMutex, CONFIG_MUTEX_TIMEOUT_MS)) {
            if (_pendingJobPayload != nullptr) {
                LOG_WARNING("Overwriting an undrained pending job; previous one dropped");
                free(_pendingJobPayload);
            }
            _pendingJobPayload = p;
            releaseMutex(&_configMutex);
            LOG_INFO("Injected synthetic job execution");
        } else {
            free(p);
            LOG_ERROR("Failed to acquire mutex queuing job");
        }
    }

    static void _drainPendingJob() {
        char* p = nullptr;
        if (acquireMutex(&_configMutex, CONFIG_MUTEX_TIMEOUT_MS)) {
            p = _pendingJobPayload;
            _pendingJobPayload = nullptr;
            releaseMutex(&_configMutex);
        }
        if (p == nullptr) return;

        char topic[MQTT_TOPIC_BUFFER_SIZE];
        _constructMqttTopicReservedThings("jobs/notify-next", topic, sizeof(topic));
        _handleAwsIotJobMessage(p, topic);
        free(p);
    }
#endif

    // AWS IoT Jobs OTA functions
    // ==========================

    // Custom HTTPS OTA implementation
    // =================================

    // The response status separates an expired-URL 403 from a genuine transport or
    // memory failure, and it is the only thing that does: esp_https_ota() collapses
    // every 4xx and 5xx into a bare ESP_FAIL.
    //
    // Sampled on three events rather than one because the client only assigns
    // response->status_code in its on_headers_complete parser callback, and that
    // runs strictly AFTER every HTTP_EVENT_ON_HEADER dispatch for the response's
    // headers (verified against the esp_http_client.c parser callbacks) - so a read
    // at ON_HEADER always sees the -1 initialiser and there is no point calling this
    // there. ON_DATA, ON_FINISH and ON_DISCONNECTED all fire strictly after
    // on_headers_complete, so each is a valid read; keeping all three is defensive
    // against which one actually turns up for a given failure shape, not because
    // any single one is known to be unreliable. ON_DISCONNECTED matters most: a
    // refused response (404, 403) makes esp_https_ota abandon before any body
    // arrives, so ON_DATA and ON_FINISH never fire for exactly the case that needs
    // it most.
    //
    // esp_https_ota_get_status_code() cannot replace this even though the granular
    // begin/perform/finish sequence is now in use: a refused response (403/404)
    // fails esp_https_ota_begin() itself, which explicitly NULLs the handle on
    // error (per its header docs), so there is no handle left to query for exactly
    // the failure this status exists to distinguish.
    //
    // Only a positive value is stored: 0 then means "no response was ever parsed"
    // (e.g. the host was never reachable), and later events refresh it, so a
    // redirect chain still reports its final status.
    static void _captureOtaHttpStatus(esp_http_client_handle_t client) {
        int status = esp_http_client_get_status_code(client);
        if (status > 0) _otaAttempt.httpStatus = status;
    }

    static esp_err_t _otaHttpEventHandler(esp_http_client_event_t *event) {
        switch (event->event_id) {
            case HTTP_EVENT_ERROR:        LOG_DEBUG("OTA HTTPS Event Error"); break;
            case HTTP_EVENT_ON_CONNECTED: LOG_DEBUG("OTA HTTPS Event On Connected"); break;
            case HTTP_EVENT_HEADER_SENT:  LOG_DEBUG("OTA HTTPS Event Header Sent"); break;
            case HTTP_EVENT_ON_HEADER:
                LOG_DEBUG("OTA HTTPS Event On Header, key=%s, value=%s", event->header_key, event->header_value);
                // No _captureOtaHttpStatus() call here - see the comment above it;
                // this event always fires before the status is assigned.
                if (strcmp(event->header_key, "Content-Length") == 0) {
                    _otaAttempt.contentLength = atoi(event->header_value);
                    LOG_DEBUG("OTA Content-Length: %zu bytes", _otaAttempt.contentLength);
                    _otaAttempt.bytesReceived = 0; // Reset on new download
                    _otaAttempt.lastProgressBytes = 0;
                }
                break;
            case HTTP_EVENT_ON_DATA:
                _captureOtaHttpStatus(event->client);
                // Track progress and log periodically
                _otaAttempt.bytesReceived += event->data_len;
                _otaAttempt.lastDataMs = millis64();
                if (_otaAttempt.bytesReceived >= _otaAttempt.lastProgressBytes + MQTT_OTA_SIZE_REPORT_UPDATE || _otaAttempt.bytesReceived == event->data_len) {
                    float progress = _otaAttempt.contentLength > 0 ? (float)_otaAttempt.bytesReceived / (float)_otaAttempt.contentLength * 100.0f : 0.0f;
                    _extendOtaDeadline();
                    LOG_DEBUG("OTA MQTT progress: %.1f%% (%zu / %zu bytes)", progress, _otaAttempt.bytesReceived, _otaAttempt.contentLength);
                    _otaAttempt.lastProgressBytes = _otaAttempt.bytesReceived;
                }
                break;
            case HTTP_EVENT_ON_FINISH:
                _captureOtaHttpStatus(event->client);
                LOG_DEBUG("OTA HTTPS Event On Finish");
                break;
            case HTTP_EVENT_DISCONNECTED:
                _captureOtaHttpStatus(event->client);
                LOG_DEBUG("OTA HTTPS Event Disconnected");
                break;
            case HTTP_EVENT_REDIRECT:     LOG_DEBUG("OTA HTTPS Event Redirect"); break;
        }
        return ESP_OK;
    }

    // Verifies the just-downloaded (but not yet activated) OTA partition against the
    // decoded signature captured from the job document, using the compiled-in public
    // key. Runs while the currently-active (already-trusted) firmware is still in
    // control, before esp_https_ota_finish() would switch the boot partition - the
    // new image is never given control before this decision is made (see
    // openspec/changes/mqtt-ota-signature-verification/design.md, Decision 3).
    static bool _verifyOtaSignature(esp_https_ota_handle_t otaHandle) {
        _otaVerifyFailureDeterministic = false; // overwritten below on the two deterministic causes

        if (!_otaHashChunkBuffer) {
            LOG_ERROR("OTA signature hash chunk buffer not allocated");
            snprintf(_otaFailureReason, sizeof(_otaFailureReason), "hash_buffer_unavailable");
            return false;
        }

        const esp_partition_t* update_partition = esp_ota_get_next_update_partition(NULL);
        if (!update_partition) {
            LOG_ERROR("Failed to get update partition for signature verification");
            snprintf(_otaFailureReason, sizeof(_otaFailureReason), "partition_error");
            return false;
        }

        int imageLen = esp_https_ota_get_image_len_read(otaHandle);
        if (imageLen <= 0) {
            LOG_ERROR("Invalid downloaded image length for signature verification: %d", imageLen);
            snprintf(_otaFailureReason, sizeof(_otaFailureReason), "invalid_image_length");
            return false;
        }

        // Hash the bytes actually written to flash ourselves - never trust a hash
        // supplied alongside the download, only what we can read back. No
        // MAX_LOOP_ITERATIONS guard needed: the loop is already bounded by
        // imageLen, which esp_https_ota itself bounds to the OTA partition size
        // (~4.3 MB here) - the project's own convention exempts loops "already
        // bounded by a size variable".
        mbedtls_sha256_context shaCtx;
        mbedtls_sha256_init(&shaCtx);
        int shaRet = mbedtls_sha256_starts(&shaCtx, 0); // 0 = SHA-256 (not the SHA-224 variant)

        size_t offset = 0;
        while (shaRet == 0 && offset < (size_t)imageLen) {
            size_t chunkSize = std::min((size_t)OTA_SIGNATURE_HASH_CHUNK_SIZE, (size_t)imageLen - offset);
            esp_err_t readErr = esp_partition_read(update_partition, offset, _otaHashChunkBuffer, chunkSize);
            if (readErr != ESP_OK) {
                LOG_ERROR("Failed to read partition at offset %u for hashing: %s", (unsigned)offset, esp_err_to_name(readErr));
                mbedtls_sha256_free(&shaCtx);
                snprintf(_otaFailureReason, sizeof(_otaFailureReason), "partition_read_error");
                return false;
            }

            shaRet = mbedtls_sha256_update(&shaCtx, _otaHashChunkBuffer, chunkSize);
            offset += chunkSize;
        }

        uint8_t digest[Sha256Hex::DIGEST_LEN];
        if (shaRet == 0) shaRet = mbedtls_sha256_finish(&shaCtx, digest);
        mbedtls_sha256_free(&shaCtx);
        if (shaRet != 0) {
            // A backend fault would fail verification anyway (wrong digest), but
            // report it as what it is rather than as a bad signature.
            LOG_ERROR("SHA-256 computation failed: -0x%04X", -shaRet);
            snprintf(_otaFailureReason, sizeof(_otaFailureReason), "hash_error");
            return false;
        }

        mbedtls_pk_context pk;
        mbedtls_pk_init(&pk);
        const char* otaSigningPublicKeyPem = _selectByProduct(OTA_SIGNING_PUBLIC_KEY_PEM_HOME, OTA_SIGNING_PUBLIC_KEY_PEM_HOMEPRO);
        int parseRet = mbedtls_pk_parse_public_key(
            &pk,
            reinterpret_cast<const unsigned char*>(otaSigningPublicKeyPem),
            strlen(otaSigningPublicKeyPem) + 1); // +1: mbedtls PEM parsing requires the null terminator
        if (parseRet != 0) {
            LOG_ERROR("Failed to parse embedded OTA signing public key: -0x%04X", -parseRet);
            mbedtls_pk_free(&pk);
            snprintf(_otaFailureReason, sizeof(_otaFailureReason), "pubkey_parse_error");
            _otaVerifyFailureDeterministic = true; // constant compiled-in key: retrying never changes this
            return false;
        }

        int verifyRet = mbedtls_pk_verify(&pk, MBEDTLS_MD_SHA256, digest, sizeof(digest), _otaCurrentSignature, _otaCurrentSignatureLen);
        mbedtls_pk_free(&pk);

        if (verifyRet != 0) {
            LOG_WARNING("OTA firmware signature verification failed: -0x%04X", -verifyRet);
            snprintf(_otaFailureReason, sizeof(_otaFailureReason), "signature_invalid");
            _otaVerifyFailureDeterministic = true; // same artifact + signature will fail identically on retry
            return false;
        }

        // No embedded-version anti-downgrade re-check here: esp_app_desc_t.version
        // is a frozen arduino-lib-builder constant on this toolchain (see
        // lib/rollback_logic/rollback_logic.h), not the semantic firmware version,
        // so it cannot gate a downgrade. Anti-rollback against a forging attacker
        // is a Non-Goal of this change (see design.md) and would need the version
        // bound into the signature (a signed manifest), left as a later change.
        // Accidental downgrades are still handled pre-download by the existing
        // job-document version guard in _handleSingleJobExecution.
        LOG_INFO("OTA firmware signature verified successfully (%d bytes)", imageLen);
        return true;
    }

    // Run once per download rather than per attempt: it is only a log-level
    // diagnostic, and each call opens a socket on the heap the download needs.
    static void _probeOtaHost() {
        WiFiClient testClient;
        // Extract the DNS to test from the URL
        char host[URL_BUFFER_SIZE]; // Small since we don't have all the presigned stuff
        if (extractHost(_otaCurrentUrl, host, sizeof(host))) {
            if (testClient.connect(host, 443, 3000)) { // Being HTTPS, the port is 443, and timeout
                LOG_DEBUG("DNS resolution successful");
                testClient.stop();
            } else {
                LOG_WARNING("DNS resolution failed (URL: %.100s...). OTA may not work as expected.", _otaCurrentUrl);
            }
        } else {
            LOG_WARNING("Failed to extract host (URL: %.100s). Could not test DNS resolution.", _otaCurrentUrl);
        }
    }

    // A rejected image must not remain bootable in the passive slot. Both the
    // firmware_rollback cloud command and CrashMonitor's crash rollback switch the
    // boot partition to whatever sits there, gated only by esp_image_verify - a
    // structural check that a well-formed-but-unsigned image passes. Without this,
    // an attacker who can forge job documents downloads a malicious image (rejected
    // by the signature check, but fully written to flash), then issues a
    // firmware_rollback with that image's sha256 and boots it anyway - a complete
    // bypass of signature verification. Erasing the first sector destroys the image
    // magic/header, so any later activation attempt fails validation instead.
    // Nothing of value is lost: the download already overwrote the previous
    // firmware that made the slot a legitimate rollback target.
    static void _scrubRejectedOtaImage() {
        scrubOtaImageHeader(esp_ota_get_next_update_partition(NULL));
    }

    static void _sampleOtaHeap() {
        _otaAttempt.freeHeap = ESP.getFreeHeap();
        _otaAttempt.minFreeHeap = ESP.getMinFreeHeap();
        _otaAttempt.maxAlloc = ESP.getMaxAllocHeap();
    }

    static bool _performOtaUpdate() {
        LOG_DEBUG("Starting OTA update from URL: %.100s...", _otaCurrentUrl); // Truncate long URLs in logs
        LOG_DEBUG("OTA attempt start heap: free %lu, maxAlloc %lu", ESP.getFreeHeap(), ESP.getMaxAllocHeap());

        // Reset per attempt: a retry whose response carries no Content-Length
        // would otherwise inherit the previous attempt's counters.
        _otaAttempt = {};
        snprintf(_otaFailureReason, sizeof(_otaFailureReason), "download_failed");
        _otaFailureRetryable = true;

        esp_http_client_config_t _httpConfig = {
            .url = _otaCurrentUrl,
            .cert_pem = AWS_IOT_CORE_CA_CERT, // Same as the one used to connect to AWS IoT Core via MQTT
            .event_handler = _otaHttpEventHandler,
            .buffer_size_tx = OTA_HTTPS_BUFFER_SIZE_TX, // Increase TX buffer to handle large presigned URLs
            .skip_cert_common_name_check = false
        };

        esp_https_ota_config_t _otaConfig = {
            .http_config = &_httpConfig,
            .http_client_init_cb = nullptr,
            .bulk_flash_erase = false,
            .partial_http_download = false,
            .max_http_request_size = 0
        };

        // Note: there is no bootloader-level rollback protection for the new image.
        // initArduino() calls esp_ota_mark_app_valid_cancel_rollback() before setup()
        // runs (no verifyOta/verifyRollbackLater override in this project), so a crash
        // in setup() or later is covered only by CrashMonitor's application-level
        // rollback, not by the bootloader.
        //
        // Granular begin/perform/verify/finish-or-abort sequence instead of the
        // single esp_https_ota() call, so the signature can be checked - from this
        // still-running trusted firmware - before the boot partition is switched.
        esp_https_ota_handle_t otaHandle = nullptr;
        esp_err_t result = esp_https_ota_begin(&_otaConfig, &otaHandle);

        if (result == ESP_OK) {
            // No MAX_LOOP_ITERATIONS guard: the loop ends when the body (bounded by Content-Length, which
            // esp_https_ota limits to the OTA partition) is fully read, or after OTA_DOWNLOAD_STALL_TIMEOUT
            // without data. A cap would fire long before: each pass reads at most the 512-byte default RX buffer.
            _otaAttempt.lastDataMs = millis64();
            do {
                result = esp_https_ota_perform(otaHandle);
                if (result == ESP_ERR_HTTPS_OTA_IN_PROGRESS && millis64() - _otaAttempt.lastDataMs > OTA_DOWNLOAD_STALL_TIMEOUT) result = ESP_ERR_TIMEOUT;
            } while (result == ESP_ERR_HTTPS_OTA_IN_PROGRESS);

            // Captured while the handle is still valid (abort/finish free it):
            // decides below whether the passive slot was actually written and so
            // needs scrubbing on failure. A failure before any byte arrived (DNS,
            // TLS, 403) leaves the previous firmware intact there - still a
            // legitimate rollback target that must NOT be destroyed.
            int bytesWritten = esp_https_ota_get_image_len_read(otaHandle);

            if (result == ESP_OK && !esp_https_ota_is_complete_data_received(otaHandle)) {
                LOG_ERROR("OTA download incomplete (connection closed early)");
                snprintf(_otaFailureReason, sizeof(_otaFailureReason), "incomplete_download");
                result = ESP_FAIL;
            }

            if (result == ESP_OK && !_verifyOtaSignature(otaHandle)) {
                // _verifyOtaSignature() has already set _otaFailureReason and logged the
                // cause; only its two artifact/key-deterministic causes (signature_invalid,
                // pubkey_parse_error) should abandon the retry schedule - a local, transient
                // cause (heap, flash read) deserves the same retry chance as a download error.
                result = ESP_FAIL;
                _otaFailureRetryable = !_otaVerifyFailureDeterministic;
            }

            if (result == ESP_OK) {
                // Hardware-compatibility gate: the signature proves the image came
                // from us, not that this device can boot it. Read the staged image's
                // own descriptor off the passive partition and reject before
                // esp_https_ota_finish() can switch the boot partition - a
                // wrong-PSRAM image fails PSRAM init before any application code
                // runs, beyond the reach of every post-boot recovery mechanism.
                // Deterministic for a given artifact, like a bad signature: no retry.
                ImageDescriptor::Verdict verdict = AppImageDescriptor::validatePartition(
                    esp_ota_get_next_update_partition(NULL), true);
                if (!ImageDescriptor::accepts(verdict)) {
                    LOG_ERROR("Staged OTA image rejected: %s", ImageDescriptor::verdictToString(verdict));
                    snprintf(_otaFailureReason, sizeof(_otaFailureReason), "image_incompatible:%s",
                             ImageDescriptor::verdictToString(verdict));
                    result = ESP_FAIL;
                    _otaFailureRetryable = false;
                } else if (verdict == ImageDescriptor::Verdict::ACCEPT_LEGACY_NO_DESCRIPTOR) {
                    LOG_WARNING("Staged OTA image carries no descriptor (pre-2.4 release) - accepted on Home");
                }
            }

            if (result == ESP_OK) {
                result = esp_https_ota_finish(otaHandle);
                if (result != ESP_OK) {
                    LOG_ERROR("OTA finish failed: %s (%d)", esp_err_to_name(result), result);
                    snprintf(_otaFailureReason, sizeof(_otaFailureReason), "finish_failed");
                    _otaFailureRetryable = false;
                }
            } else {
                esp_https_ota_abort(otaHandle);
            }

            // Scoped to non-retryable failures: those are the only ones where the
            // written bytes describe a structurally complete-but-rejected image (signature,
            // pubkey, or finish/esp_ota_end failure) that could pass esp_image_verify's
            // structural check and so needs its header destroyed to close the
            // firmware_rollback bypass (see the comment on _scrubRejectedOtaImage). A
            // retryable failure (network drop mid-transfer, transient flash/heap error)
            // leaves a truncated image whose tail is stale bytes from the previous
            // firmware - it already fails esp_image_verify's checksum, so scrubbing it
            // buys no security and only costs a sector erase on every flaky-network retry.
            if (result != ESP_OK && bytesWritten > 0 && !_otaFailureRetryable) _scrubRejectedOtaImage();
        }

        _otaAttempt.error = result;

        if (result == ESP_OK) {
            LOG_INFO("OTA update downloaded, signature verified, and activated (not yet post-reboot validated)");
            LOG_DEBUG("OTA attempt end heap: free %lu, minFree %lu", ESP.getFreeHeap(), ESP.getMinFreeHeap());
            return true;
        }

        // The heap/HTTP diagnostics below explain DOWNLOAD failures (OOM, 403,
        // truncation). A post-download rejection already logged its specific
        // cause, and sampling here would report a meaningless "HTTP 200, all
        // bytes received" plus recovered-heap figures.
        if (!_otaFailureRetryable) return false;

        // Sampled on the failure path only, and before returning rather than
        // after the retry loop unwinds: by then the heap has recovered and the
        // figures would describe the wrong moment. getMaxAllocHeap() walks the
        // free-block list, so it is not worth paying for on a successful attempt.
        _sampleOtaHeap();

        LOG_ERROR(
            "OTA update failed with error: %s (%d), HTTP %d, after %zu/%zu bytes "
            "(free %lu, minFree %lu, maxAlloc %lu)",
            esp_err_to_name(result), result, _otaAttempt.httpStatus,
            _otaAttempt.bytesReceived, _otaAttempt.contentLength,
            _otaAttempt.freeHeap, _otaAttempt.minFreeHeap, _otaAttempt.maxAlloc
        );
        return false;
    }

    // Waits out the backoff, returning false if the module asked the OTA task to
    // stop meanwhile. Uses the same notification mechanism as every other task's
    // shutdown path (see stopTaskGracefully), so the wait ends immediately on
    // stop() instead of being polled, and costs no wakeups until then.
    static bool _waitBeforeOtaRetry(uint64_t delayMs) {
        if (ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(delayMs)) > 0) {
            LOG_WARNING("MQTT module stopping during OTA backoff - abandoning remaining attempts");
            return false;
        }
        return true;
    }

    // Single exit for _otaTask. vTaskDelete() does not return, so a scope guard
    // cannot do this job.
    static void _finishOtaTask() {
        _otaTaskHandle = nullptr;
        vTaskDelete(nullptr);
    }

    // For the validation after the reboot
    static bool _saveOtaPendingState() {
        char sha256Hex[SHA256_HEX_BUFFER_SIZE];
        Preferences prefs;
        if (!getOtherPartitionSha256(sha256Hex, sizeof(sha256Hex)) || !prefs.begin(PREFERENCES_NAMESPACE_MQTT, false)) {
            LOG_ERROR("Failed to save OTA pending state for job %s", _otaCurrentJobId);
            return false;
        }
        bool saved = prefs.putString(MQTT_PREFERENCES_OTA_JOB_ID_KEY, _otaCurrentJobId) > 0
            && prefs.putString(MQTT_PREFERENCES_OTA_EXPECTED_SHA256_KEY, sha256Hex) > 0
            && prefs.putBool(MQTT_PREFERENCES_OTA_PENDING_KEY, true) > 0;
        prefs.end();
        if (saved) LOG_DEBUG("Saved OTA pending state for job %s, expected SHA256: %s", _otaCurrentJobId, sha256Hex);
        else LOG_ERROR("Failed to write OTA pending state for job %s", _otaCurrentJobId);
        return saved;
    }

    static void _otaTask(void* parameter) {
        LOG_DEBUG("OTA task started");

        _probeOtaHost();

        bool otaSuccess = false;
        uint8_t attempt = 1; // hoisted: also the attempt count once the loop exits

        for (; attempt <= OTA_DOWNLOAD_MAX_ATTEMPTS; attempt++) {
            LOG_INFO("OTA download attempt %u/%u for job %s", attempt, OTA_DOWNLOAD_MAX_ATTEMPTS, _otaCurrentJobId);

            otaSuccess = _performOtaUpdate();
            if (otaSuccess || attempt == OTA_DOWNLOAD_MAX_ATTEMPTS) break;

            // A 4xx is the server refusing us, not a transient: an expired or
            // malformed presigned URL answers 403 for every remaining attempt.
            // The next start gets a new URL, which only helps if this one worked
            // at first.
            if (_otaAttempt.httpStatus >= 400 && _otaAttempt.httpStatus < 500) {
                LOG_ERROR(
                    "OTA download refused with HTTP %d - not retryable, abandoning schedule",
                    _otaAttempt.httpStatus
                );
                if (attempt == 1) _otaFailureRetryable = false;
                break;
            }

            // Post-download failures (signature, activation) are deterministic for
            // the same artifact: the bytes were fully received and still rejected,
            // so a retry re-downloads ~4 MB to fail the same way.
            if (!_otaFailureRetryable) {
                LOG_ERROR("OTA failed after complete download (%s) - not retryable, abandoning schedule", _otaFailureReason);
                break;
            }

            uint64_t backoffDelay = BackoffSchedule::delayForAttempt(
                attempt,
                OTA_DOWNLOAD_RETRY_INITIAL_INTERVAL,
                OTA_DOWNLOAD_RETRY_MAX_INTERVAL,
                OTA_DOWNLOAD_RETRY_MULTIPLIER
            );
            LOG_WARNING("OTA download attempt %u failed - retrying in %llu ms", attempt, backoffDelay);

            _extendOtaDeadline(backoffDelay + OTA_NO_PROGRESS_TIMEOUT);
            if (!_waitBeforeOtaRetry(backoffDelay)) { // The meter is restarting: the job starts again after the boot
                _finishOtaTask();
                return;
            }
        }

        if (otaSuccess) {
            LOG_INFO("OTA download successful for job %s. Preparing to reboot.", _otaCurrentJobId);
            
            // The new firmware runs from the next restart on, so nothing from here can make the job fail. If it cannot
            // be saved, the job is refused as already up to date after the boot, or installed again if forced.
            if (_saveOtaPendingState()) _clearOtaStarts();
            _otaRebootPending = true;
            _updateBootRequest = 0; // A crash from here on says nothing about the new firmware

            // Publish IN_PROGRESS status (download complete, about to reboot)
            _publishOtaStatus(_otaCurrentJobId, "IN_PROGRESS", "rebooting");

            // Fresh image in the partition - give it its own rollback chance,
            // independent of whatever the previous firmware already consumed
            BootRecovery::setAutoRollbackBlocked(false);

            // Give time for MQTT message to be sent - no need to rush to the restart
            delay(2000);

            setRestartSystem("OTA download complete, rebooting for validation");
        } else {
            LOG_ERROR("OTA download failed for job %s after %u attempts: %s.", _otaCurrentJobId, attempt, _otaFailureReason);

            _endFailedOtaStart(attempt);
        }

        // Clean up
        _finishOtaTask();
    }

    static bool _validateAwsIotJobMessage(const char* message, const char* topic) {
        // Example of JSON from AWS:
        // Topic: jobs/<jobId>/get/accepted AND jobs/notify-next
        // {
        //     "timestamp": 1755593546,
        //     "execution": {
        //         "jobId": "energyme-home-deploy-00-12-31",
        //         "status": "QUEUED",
        //         "queuedAt": 1755593545,
        //         "lastUpdatedAt": 1755593545,
        //         "versionNumber": 1,
        //         "executionNumber": 1,
        //         "jobDocument": {
        //             "operation": "ota_update",
        //             "firmware": {
        //                 "version": "00.12.31",
        //                 "url": "XXX"
        //             }
        //         }
        //     }
        // }
        // Topic: jobs/get/accepted
        // {
        //     "timestamp": 1755608479,
        //     "inProgressJobs": [],
        //     "queuedJobs": [
        //             {
        //                 "jobId": "energyme-home-ota-00_12_31-thing-588c81c47a00",
        //                 "queuedAt": 1755607935,
        //                 "lastUpdatedAt": 1755607935,
        //                 "executionNumber": 1,
        //                 "versionNumber": 1
        //             }
        //         ]
        // }

        if (!message) {
            LOG_WARNING("Received null message in AWS IoT job handler");
            return false;
        }

        SpiRamAllocator allocator;
        JsonDocument doc(&allocator);
        DeserializationError error = deserializeJson(doc, message);
        if (error) {
            LOG_ERROR("Failed to parse AWS IoT job message JSON (%s): %s", error.c_str(), message);
            return false;
        }

        if (endsWith(topic, "jobs/get/accepted")) {
            // Ensure at least inProgressJobs or queuedJobs is present
            if (!doc["inProgressJobs"].is<JsonArray>() && !doc["queuedJobs"].is<JsonArray>()) {
                LOG_WARNING("Job list response is missing both inProgressJobs and queuedJobs, ignoring.");
                return false;
            }
        } else if (endsWith(topic, "jobs/notify-next") || endsWith(topic, "/get/accepted")) {
            // Single job execution response (notify-next OR specific job get accepted)
            _cloudAnswered = true; // Whatever its content: a job gets here
            if (!doc["execution"].is<JsonObject>()) { LOG_DEBUG("Execution response missing 'execution' object, ignoring."); return false; } // An empty document is sent when the job queue is cleared, so null is expected
            if (!doc["execution"]["jobId"].is<const char*>()) { LOG_WARNING("Execution response missing jobId, ignoring."); return false; }
            if (!doc["execution"]["jobDocument"].is<JsonObject>()) { LOG_WARNING("Execution response missing jobDocument, ignoring."); return false; }
            if (!doc["execution"]["jobDocument"]["operation"].is<const char*>()) { LOG_WARNING("Execution response missing operation, ignoring."); return false; }
            if (!doc["execution"]["jobDocument"]["firmware"].is<JsonObject>()) { LOG_WARNING("Execution response missing firmware object, ignoring."); return false; }
            if (!doc["execution"]["jobDocument"]["firmware"]["url"].is<const char*>()) { LOG_WARNING("Execution response missing firmware URL, ignoring."); return false; }
        } else if (endsWith(topic, "/update/rejected")) {
            // AWS refused a status update we published (e.g. the job was cancelled or already
            // terminal): the device may look locally successful while AWS never recorded it
            LOG_ERROR("AWS IoT rejected a job status update on %s: %s - %s", topic,
                      doc["code"].is<const char*>() ? doc["code"].as<const char*>() : "unknown",
                      doc["message"].is<const char*>() ? doc["message"].as<const char*>() : "");
            return false;
        } else if (endsWith(topic, "/update/accepted")) {
            LOG_DEBUG("Received job update confirmation from AWS IoT: %s", topic);
            return false;
        } else {
            LOG_WARNING("Unrecognized AWS IoT Jobs topic pattern: %s", topic);
            return false;
        }

        // We managed to pass all checks
        return true;
    }

    static void _checkClock(JsonDocument &doc) {
        const char* token = doc["clientToken"] | "";
        if (!startsWith(token, CLOUD_CLOCK_CHECK_TOKEN_PREFIX)) return;

        uint64_t roundTrip = millis64() - strtoull(token + strlen(CLOUD_CLOCK_CHECK_TOKEN_PREFIX), nullptr, 10);
        if (roundTrip > CLOUD_CLOCK_CHECK_MAX_ROUND_TRIP) {
            LOG_DEBUG("Cloud clock check took %llu ms, too long to be used", roundTrip);
            return;
        }
        CustomTime::onCloudTime(doc["timestamp"] | 0ULL, (uint32_t)roundTrip);
    }

    static void _scheduleJobsRequest(uint32_t interval) {
        if (_otaStarts.count > 0 || _updateBoot) interval = CLOUD_JOBS_REQUEST_UNFINISHED_INTERVAL;
        _nextJobsRequestMillis = millis64() + interval;
    }

    static void _handleJobListResponse(JsonDocument &doc) {
        _checkClock(doc);
        if (doc["queuedJobs"].size() + doc["inProgressJobs"].size() == 0) {
            _cloudAnswered = true; // With a job listed, only once the job itself arrives
            if (!_isOtaBusy()) { // Cancelled or timed out
                _clearOtaStarts();
                if (_updateBoot) setRestartSystem("No firmware update to go on with");
            }
        }
        _scheduleJobsRequest(CLOUD_JOBS_REQUEST_INTERVAL);

        const char* const lists[] = {"queuedJobs", "inProgressJobs"};

        // The job under way comes before any other, which would clear its count
        for (const char* list : lists) {
            for (JsonVariant job : doc[list].as<JsonArray>()) {
                if (!_isJobUnderWay(job["jobId"] | "")) continue;
                _publishOtaJobDetail(_otaStarts.jobId);
                return;
            }
        }

        // Only the first of each list, to avoid overwhelming the device
        for (const char* list : lists) {
            const char* jobId = doc[list][0]["jobId"] | "";
            if (strlen(jobId) == 0) continue;
            LOG_INFO("Requesting details for the first of %zu job(s) in %s: %s", doc[list].size(), list, jobId);
            _publishOtaJobDetail(jobId);
        }
    }

    static void _handleSingleJobExecution(JsonDocument &doc) {
        const char* jobId = doc["execution"]["jobId"].as<const char*>();
        const char* operation = doc["execution"]["jobDocument"]["operation"].as<const char*>();
        const char* url = doc["execution"]["jobDocument"]["firmware"]["url"].as<const char*>();
        const char* targetVersion = doc["execution"]["jobDocument"]["firmware"]["version"].as<const char*>();
        const char* signatureBase64 = doc["execution"]["jobDocument"]["firmware"]["signature"].as<const char*>();
        // Read force strictly as a bool: ArduinoJson's as<bool>() returns true
        // for ANY non-null value regardless of type (v6.12+), so a job document
        // with force sent as the JSON string "false" would otherwise silently
        // bypass the guard below. is<bool>() rejects non-bool JSON types first.
        JsonVariant forceVariant = doc["execution"]["jobDocument"]["force"];
        bool force = forceVariant.is<bool>() ? forceVariant.as<bool>() : false;

        // Asked for while it was still in the list, and ended meanwhile
        const char* status = doc["execution"]["status"] | "QUEUED";
        if (strcmp(status, "QUEUED") != 0 && strcmp(status, "IN_PROGRESS") != 0) {
            LOG_DEBUG("Skipping OTA job '%s' - already %s", jobId, status);
            return;
        }

        // This job is the one currently being validated post-reboot: its target
        // version now equals FIRMWARE_BUILD_VERSION, which would otherwise hit the
        // "already up to date" branch below and publish REJECTED - a terminal status
        // that then makes the validation task's later SUCCEEDED publish be refused
        // by AWS IoT Jobs (terminal states cannot transition again).
        if (_otaValidationPending && strcmp(jobId, _otaCurrentJobId) == 0) {
            LOG_DEBUG("Job '%s' is the one currently being validated, skipping re-evaluation", jobId);
            return;
        }

        // Additional validation for operation type (validation function only checks existence)
        if (strcmp(operation, "ota_update") != 0) {
            LOG_WARNING("Job operation '%s' is not supported, rejecting job %s.", operation, jobId);
            _publishOtaStatus(jobId, "REJECTED", "unsupported_operation");
            return;
        }

        // Cross-product gate: the signature proves authenticity, not product, and a
        // wrong-product image fails PSRAM init at boot (quad vs octal). Job targeting
        // by thing attribute is cloud-side; this is the device-side defense. A job
        // with no product declaration is treated as home so the pre-Pro job pipeline
        // keeps working unchanged.
        JsonVariant productVariant = doc["execution"]["jobDocument"]["firmware"]["product"];
        ProductLine jobProduct = ProductLine::HOME;
        if (!productVariant.isNull()) {
            // Same type-confusion defense as `force` above: a non-string product
            // (number, object) must reject, not silently coerce to home.
            if (!productVariant.is<const char*>() ||
                !parseProductLineString(productVariant.as<const char*>(), jobProduct)) {
                LOG_WARNING("Job '%s' declares an unknown or non-string product, rejecting.", jobId);
                _publishOtaStatus(jobId, "REJECTED", "unknown_product");
                return;
            }
        }
        if (jobProduct != globalHwProfile->product) {
            LOG_WARNING("Job '%s' targets product '%s' but this device is '%s', rejecting before download.",
                        jobId, productLineToString(jobProduct), productLineToString(globalHwProfile->product));
            _publishOtaStatus(jobId, "REJECTED", "product_mismatch");
            return;
        }

        // Signature format/presence is validated here (cheap, no shared-state write)
        // so a malformed job is rejected before any download starts; the DECODED
        // bytes are written to shared state further below, only after the
        // already-in-flight guards, to avoid racing a concurrent OTA task that may
        // still be reading a previous job's signature (see the write further down).
        uint8_t decodedSignature[OtaSignature::MAX_DER_SIGNATURE_LEN];
        size_t decodedSignatureLen = 0;
        if (!OtaSignature::decodeAndValidate(signatureBase64, decodedSignature, sizeof(decodedSignature), decodedSignatureLen)) {
            LOG_WARNING("Job '%s' has no valid firmware.signature, rejecting.", jobId);
            _publishOtaStatus(jobId, "REJECTED", "signature_missing_or_invalid");
            return;
        }

        // Reject non-upgrade targets unless explicitly forced (a stale/orphaned CONTINUOUS
        // job could otherwise keep re-applying an old version to devices indefinitely)
        if (!force) {
            // A missing or non-string firmware.version must reject, not silently
            // proceed - guard-by-default is the point of this check, and `force`
            // is already the documented escape hatch for a version-less job.
            if (!targetVersion) {
                LOG_WARNING("Job '%s' has no valid firmware.version and force is not set, rejecting.", jobId);
                _publishOtaStatus(jobId, "REJECTED", "invalid_version");
                return;
            }
            int comparison = compareVersions(FIRMWARE_BUILD_VERSION, targetVersion);
            if (comparison > 0) {
                LOG_WARNING("Job '%s' targets older version '%s' (current '%s'), rejecting.", jobId, targetVersion, FIRMWARE_BUILD_VERSION);
                _publishOtaStatus(jobId, "REJECTED", "downgrade_not_allowed");
                return;
            }
            if (comparison == 0) {
                LOG_INFO("Job '%s' targets current version '%s', rejecting as already up to date.", jobId, targetVersion);
                _publishOtaStatus(jobId, "REJECTED", "already_up_to_date");
                return;
            }
        }

        // Check if there is already a OTA job being validated (no need to check the ID since only one can be active at a time)
        // If so, skip it to prevent download loop during validation period
        if (_otaValidationTaskHandle != nullptr) {
            LOG_DEBUG("Skipping OTA job '%s' - already being validated", jobId);
            return;
        }

        // Check if there is already an OTA job being downloaded, or a reboot pending, after a successful download or to go
        // on with a failed one. Between download success and reboot, MQTT may reconnect and the job still shows
        // IN_PROGRESS on AWS, which would otherwise trigger a second download.
        if (_isOtaBusy()) {
            LOG_DEBUG("Skipping OTA job '%s' - download or reboot already in progress", jobId);
            return;
        }

        // A job that crashes the meter must not take the boot recovery to a rollback or a factory reset
        if (_isJobUnderWay(jobId) && BootRecovery::escalatesAtNextCrash()) {
            LOG_DEBUG("Skipping OTA job '%s' - waiting for a stable boot", jobId);
            return;
        }

        LOG_INFO("Received OTA Job '%s'. Firmware URL length: %d", jobId, strlen(url));

        // Before anything that could crash
        if (!_countOtaStart(jobId)) {
            LOG_ERROR("Job '%s' has no starts left, giving up", jobId);
            _publishOtaStatus(jobId, "FAILED", "interrupted");
            return;
        }
        _extendOtaDeadline();

        // Acknowledge the job and set status to IN_PROGRESS
        _publishOtaStatus(jobId, "IN_PROGRESS", "downloading");

        // Save in the static variables to ensure we don't have any dangling pointers.
        // Deliberately AFTER every "is a job already in flight" guard above: the OTA
        // task reads these from a different task, so writing them earlier could
        // overwrite a previous job's still-in-use signature out from under it.
        snprintf(_otaCurrentUrl, OTA_PRESIGNED_URL_BUFFER_SIZE, "%s", url);
        snprintf(_otaCurrentJobId, sizeof(_otaCurrentJobId), "%s", jobId);
        memcpy(_otaCurrentSignature, decodedSignature, decodedSignatureLen);
        _otaCurrentSignatureLen = decodedSignatureLen;

        // Before the download takes the heap: the LAN sockets are gone when this returns.
        Tunnel::closeAndWait(TunnelLogic::CloseReason::OTA_STARTED, TUNNEL_OTA_CLOSE_WAIT_MS);

        _startOta();
    }

    // The update across restarts, see OTA_MAX_STARTS
    // ----------------------------------------------

    static void _saveOtaStarts() {
        OtaStarts saved;
        Preferences prefs;
        if (prefs.begin(PREFERENCES_NAMESPACE_MQTT, false)) {
            prefs.putBytes(MQTT_PREFERENCES_OTA_STARTS_KEY, &_otaStarts, sizeof(_otaStarts));
            prefs.getBytes(MQTT_PREFERENCES_OTA_STARTS_KEY, &saved, sizeof(saved));
            prefs.end();
        }
        _otaStartsSaved = memcmp(&saved, &_otaStarts, sizeof(saved)) == 0;
    }

    static void _clearOtaStarts() {
        if (_otaStarts.count == 0) return;
        _otaStarts = {};
        _saveOtaStarts();
    }

    static bool _isJobUnderWay(const char* jobId) { return _otaStarts.count > 0 && strcmp(jobId, _otaStarts.jobId) == 0; }

    // The maintenance task restarts the meter at the deadline
    static void _extendOtaDeadline(uint32_t timeoutMs) { _otaDeadlineSec = (uint32_t)((millis64() + timeoutMs) / 1000); }

    void checkUpdateBoot() {
        bool requested = _updateBootRequest == UPDATE_BOOT_REQUEST_MAGIC
            || (_updateBootRequest == UPDATE_BOOT_AFTER_CRASH_MAGIC && BootRecovery::lastBootFailed());
        _updateBootRequest = 0;

        Preferences prefs;
        if (!prefs.begin(PREFERENCES_NAMESPACE_MQTT, true)) return;
        prefs.getBytes(MQTT_PREFERENCES_OTA_STARTS_KEY, &_otaStarts, sizeof(_otaStarts));
        bool cloudEnabled = prefs.getBool(MQTT_PREFERENCES_IS_CLOUD_SERVICES_ENABLED_KEY, !globalCommunityMode);
        prefs.end();
        bool startsAgain = _otaStarts.count == 1;
        if ((!startsAgain && !requested) || !cloudEnabled || globalCommunityMode || BootRecovery::isDegraded() || !SetupCheck::isSetupDone()) return;

        if (startsAgain) {
            _otaStarts.count++; // Even if the job does not come back: the boot after this one is a normal one
            _saveOtaStarts();
            if (!_otaStartsSaved && !requested) return; // It would be an update boot every time. A request is already cleared
            _otaStartCountedAtBoot = true;
        }
        _updateBoot = true;
        _extendOtaDeadline();
        LOG_INFO("Update boot: the web server and the local integrations stay off until the firmware update ends");
    }

    bool isUpdateBoot() { return _updateBoot; }

    void restartIntoUpdateBoot(const char* reason) {
        // Never two in a row, and an update under way has its own restarts
        if (!_updateBoot && !_isOtaBusy()) _updateBootRequest = UPDATE_BOOT_REQUEST_MAGIC;
        setRestartSystem(reason);
    }

    // False if the job has no starts left
    static bool _countOtaStart(const char* jobId) {
        bool underWay = _isJobUnderWay(jobId);
        if (!underWay) {
            _otaStarts = {};
            snprintf(_otaStarts.jobId, sizeof(_otaStarts.jobId), "%s", jobId);
        }
        if (_otaStarts.count >= OTA_MAX_STARTS) return false;
        if (underWay && _otaStartCountedAtBoot) return true;
        _otaStarts.count++;
        _saveOtaStarts();
        return true;
    }

    static void _startOta() {
        LOG_DEBUG("Starting OTA task with %d bytes stack", OTA_TASK_STACK_SIZE);
        if (xTaskCreate(_otaTask, OTA_TASK_NAME, OTA_TASK_STACK_SIZE, nullptr, OTA_TASK_PRIORITY, &_otaTaskHandle) == pdPASS) return;

        _otaAttempt = {};
        _otaAttempt.error = ESP_ERR_NO_MEM;
        _sampleOtaHeap();
        LOG_ERROR("Failed to create OTA task (free %lu, maxAlloc %lu)", _otaAttempt.freeHeap, _otaAttempt.maxAlloc);
        snprintf(_otaFailureReason, sizeof(_otaFailureReason), "no_memory");
        _otaFailureRetryable = true;
        _endFailedOtaStart(0);
    }

    static void _endFailedOtaStart(uint8_t attemptsMade) {
        bool startsAgain = _otaFailureRetryable && _otaStartsSaved && _otaStarts.count < OTA_MAX_STARTS;
        _otaRebootPending = startsAgain || _updateBoot;
        if (!startsAgain) { // If this last status gets lost the job comes back: it is reported again, not started
            _otaStarts.count = OTA_MAX_STARTS;
            _saveOtaStarts();
        }

        // IN_PROGRESS is not final: the cloud sends the job again after the boot, with a new URL
        if (startsAgain) _publishOtaStatus(_otaCurrentJobId, "IN_PROGRESS", "restarting_to_retry", true, attemptsMade);
        else _publishOtaStatus(_otaCurrentJobId, "FAILED", _otaFailureReason, true, attemptsMade);

        if (!_otaRebootPending) {
            _otaDeadlineSec = 0;
            return;
        }
        delay(2000); // Let the status flush
        setRestartSystem(startsAgain ? "Start the firmware update again" : "Firmware update failed, back to a normal boot");
    }

    static void _handleAwsIotJobMessage(const char* message, const char* topic) {
        if (!_validateAwsIotJobMessage(message, topic)) return;

        SpiRamAllocator allocator;
        JsonDocument doc(&allocator);
        DeserializationError error = deserializeJson(doc, message);
        if (error) {
            LOG_ERROR("Failed to deserialize validated AWS IoT job message (%s)", error.c_str());
            return;
        }

        if (endsWith(topic, "jobs/get/accepted")) _handleJobListResponse(doc);
        else if (endsWith(topic, "jobs/notify-next") || strstr(topic, "/get/accepted") != nullptr) _handleSingleJobExecution(doc);
    }

    // Publishing functions
    // ====================

    static bool _readyForReliable() { return millis64() >= _reliableRetryAtMs && _clientMqtt.readyForReliable(); }

    // Points taken out of their queue have no other copy, so this also checks that the client will
    // have room for its own copy of the message. Lowers `capacity` if memory is short: a long backlog
    // must not hold back the smaller messages after it.
    static uint8_t* _allocatePointsPayload(size_t* capacity) {
        do {
            uint8_t* payload = (uint8_t*)ps_malloc(*capacity);
            void* clientCopy = ps_malloc(*capacity + MQTT_PACKET_OVERHEAD_BYTES);
            bool enough = payload != nullptr && clientCopy != nullptr;
            free(clientCopy);
            if (enough) return payload;
            free(payload);
            *capacity /= 2;
        } while (*capacity >= MQTT_POINTS_MIN_PAYLOAD_BYTES);
        _reliableRetryAtMs = millis64() + MQTT_NO_MEMORY_RETRY_MS;
        LOG_ERROR("No memory for a message, keeping its points queued");
        return nullptr;
    }

    // Appends `element` and its ',' to the array text in `payload`. Building the text directly keeps
    // a large queue from needing a JSON document several times its size.
    static size_t _appendElement(uint8_t* payload, size_t used, size_t capacity, const JsonDocument& element) {
        used += serializeJson(element, (char*)payload + used, capacity - used);
        payload[used++] = ',';
        return used;
    }

    static void _publishMeter() {
        // Power-only topic: nothing to publish unless the queue has entries
        // and power data is enabled (voltage/energy moved to _publishEnergy()).
        UBaseType_t queueSize = _meterQueue ? uxQueueMessagesWaiting(_meterQueue) : 0;

        if (queueSize == 0 || !_sendPowerDataEnabled) {
            LOG_VERBOSE("No valid meter data to publish");
            // Clear the flag and reset the timer here too, not just on a real
            // publish - otherwise the max-interval trigger in
            // _checkIfPublishMeterNeeded() re-sets this flag every loop tick
            // (100 ms) forever whenever there's nothing to send (power data
            // disabled, or queue still empty), spinning instead of going quiet.
            _publishMqtt.meter = false;
            _lastMillisMeterPublished = millis64();
            return;
        }

        size_t capacity = MQTT_METER_PAYLOAD_BYTES;
        uint8_t* payload = _allocatePointsPayload(&capacity);
        if (payload == nullptr) return;

        // Power-only: bare array of [unixTimeMs, channel, activePower, powerFactor] points.
        // Deliberately fixed at ~5 KB, independent of _meterPublishThresholdBytes: the threshold
        // only decides WHEN to publish, never how big one message gets. IoT Core bills Basic
        // Ingest rules and actions per 5 KB block, so one 50 KB message costs the same as ten
        // 5 KB ones and bigger messages would only add latency and widen the data lost on a
        // reboot. Consequence: a threshold above ~5 KB has no cost benefit (decided 2026-10-11).
        SpiRamAllocator allocator;
        JsonDocument point(&allocator);
        PayloadMeter payloadMeter;
        size_t length = 0;
        payload[length++] = '[';
        while (length + MQTT_POINT_MAX_BYTES <= capacity && xQueueReceive(_meterQueue, &payloadMeter, 0) == pdTRUE) {
            point.clear();
            point.add(payloadMeter.unixTimeMs);
            point.add(payloadMeter.channel);
            point.add(roundToDecimals(payloadMeter.activePower, POWER_DECIMALS));
            point.add(roundToDecimals(payloadMeter.powerFactor, POWER_FACTOR_DECIMALS));
            length = _appendElement(payload, length, capacity, point);
        }
        if (length == 1) { // Emptied meanwhile by discardQueuedMeasurements()
            free(payload);
            return;
        }
        payload[length - 1] = ']';

        LOG_DEBUG("Publishing meter data | Size: %zu bytes | Remaining in queue: %u", length, uxQueueMessagesWaiting(_meterQueue));
        if (!_publishReliable(Reliable::Meter, _mqttTopicMeter, payload, length)) return;
        _publishMqtt.meter = false;
        _lastMillisMeterPublished = millis64();
    }
    
    static void _publishGrid() {
        UBaseType_t queueSize = _gridQueue ? uxQueueMessagesWaiting(_gridQueue) : 0;
        if (queueSize == 0) return;

        size_t capacity = min((size_t)queueSize, (size_t)MQTT_GRID_MAX_POINTS) * MQTT_POINT_MAX_BYTES + 1;
        uint8_t* payload = _allocatePointsPayload(&capacity);
        if (payload == nullptr) return;

        // Bare top-level array of [t, f, v] triplets (cross-repo contract v1),
        // FIFO-drained so the array is sorted; gaps stay explicit.
        // What does not fit ships at the next aligned boundary.
        SpiRamAllocator allocator;
        JsonDocument triplet(&allocator);
        PayloadGridPoint point;
        size_t length = 0;
        payload[length++] = '[';
        while (length + MQTT_POINT_MAX_BYTES <= capacity && xQueueReceive(_gridQueue, &point, 0) == pdTRUE) {
            triplet.clear();
            triplet.add(point.unixTimeMs);
            triplet.add(roundToDecimals(point.frequency, MQTT_GRID_FREQUENCY_PAYLOAD_DECIMALS));
            triplet.add(roundToDecimals(point.voltage, MQTT_GRID_VOLTAGE_PAYLOAD_DECIMALS));
            length = _appendElement(payload, length, capacity, triplet);
        }
        if (length == 1) {
            free(payload);
            return;
        }
        payload[length - 1] = ']';

        if (!_publishReliable(Reliable::Grid, _mqttTopicGrid, payload, length)) return;
        _publishMqtt.grid = false;
        _nextGridPublishUnixSecond = MqttGridSchedule::nextAlignedBoundarySeconds(CustomTime::getUnixTime(), MQTT_GRID_PUBLISH_ALIGN_SECONDS);
    }

    static void _publishEnergy() {
        // Bare array of self-contained objects (cross-repo contract v1): one
        // voltage object, then one energy object per active channel with valid
        // measurements. Unconditional - independent of _sendPowerDataEnabled.

        // A retry still failing a whole minute after its boundary gives way: the offline
        // capture owns that minute, and a late send would duplicate it with a later timestamp
        uint64_t nowUnixSecond = CustomTime::getUnixTime();
        if (nowUnixSecond >= _nextEnergyPublishUnixSecond + MQTT_ENERGY_PUBLISH_ALIGN_SECONDS) {
            LOG_WARNING("Energy snapshot for %llu not published within a minute, leaving it to the offline buffer", _nextEnergyPublishUnixSecond);
            _publishMqtt.energy = false;
            _nextEnergyPublishUnixSecond = MqttGridSchedule::nextAlignedBoundarySeconds(nowUnixSecond, MQTT_ENERGY_PUBLISH_ALIGN_SECONDS);
            return;
        }

        SpiRamAllocator allocator;
        JsonDocument doc(&allocator);

        MeterValues meterValuesZeroChannel;
        if (Ade7953::getMeterValues(meterValuesZeroChannel, 0) && meterValuesZeroChannel.lastUnixTimeMilliseconds > 0) {
            JsonObject voltageObj = doc.add<JsonObject>();
            voltageObj["unixTime"] = meterValuesZeroChannel.lastUnixTimeMilliseconds;
            voltageObj["voltage"] = Ade7953::getV1Voltage();
        }

        // Hold the exact readings sent until the broker confirms them, so a buffered copy carries
        // the same timestamps and dedups in the cloud. A minute still held from an earlier boundary
        // was never confirmed: buffer it before the hold is replaced.
        if (_heldCaptureBoundary != _nextEnergyPublishUnixSecond) _flushHeldCapture();
        _heldCaptureBoundary = (uint32_t)_nextEnergyPublishUnixSecond;
        _heldCaptureGeneration = OfflineEnergy::getGeneration();
        _heldCaptureCount = 0;

        for (uint8_t i = 0; i < globalHwProfile->totalChannelCount; i++) {
            if (Ade7953::isChannelActive(i) && Ade7953::hasChannelValidMeasurements(i)) {
                MeterValues meterValues;

                if (!Ade7953::getMeterValues(meterValues, i)) {
                    LOG_DEBUG("Failed to get meter values for channel %d. Skipping for energy publishing", i);
                    continue;
                }

                if (_heldCaptureCount < MAX_CHANNEL_COUNT) {
                    _heldCapture[_heldCaptureCount++] = {
                        i,
                        meterValues.lastUnixTimeMilliseconds,
                        meterValues.activeEnergyImported,
                        meterValues.activeEnergyExported
                    };
                }

                JsonObject channelObj = doc.add<JsonObject>();
                channelObj["unixTime"] = meterValues.lastUnixTimeMilliseconds;
                channelObj["channel"] = i;
                channelObj["activeEnergyImported"] = roundToDecimals(meterValues.activeEnergyImported, ENERGY_DECIMALS);
                channelObj["activeEnergyExported"] = roundToDecimals(meterValues.activeEnergyExported, ENERGY_DECIMALS);
                channelObj["reactiveEnergyImported"] = roundToDecimals(meterValues.reactiveEnergyImported, ENERGY_DECIMALS);
                channelObj["reactiveEnergyExported"] = roundToDecimals(meterValues.reactiveEnergyExported, ENERGY_DECIMALS);
                channelObj["apparentEnergy"] = roundToDecimals(meterValues.apparentEnergy, ENERGY_DECIMALS);
            }
        }

        if (doc.size() == 0) {
            LOG_DEBUG("No energy data available for publishing");
            // Clear the flag and advance the boundary anyway - otherwise, with
            // no active channels/voltage yet (e.g. right after boot), this
            // would re-fire every loop tick (100 ms) instead of waiting for
            // the next minute boundary. Unlike grid, energy has no queue-size
            // guard to prevent the flag from being set with nothing to send.
            _publishMqtt.energy = false;
            _nextEnergyPublishUnixSecond = MqttGridSchedule::nextAlignedBoundarySeconds(CustomTime::getUnixTime(), MQTT_ENERGY_PUBLISH_ALIGN_SECONDS);
            return;
        }

        if (_publishJsonReliable(Reliable::Energy, doc, _mqttTopicEnergy)) {
            _lastLiveEnergyBoundaryUnixSecond = _nextEnergyPublishUnixSecond;
            _publishMqtt.energy = false;
            // Past the boundary just sent even if the clock stepped back a little, so it is not sent twice
            uint64_t nextBoundary = MqttGridSchedule::nextAlignedBoundarySeconds(CustomTime::getUnixTime(), MQTT_ENERGY_PUBLISH_ALIGN_SECONDS);
            if (nextBoundary <= _lastLiveEnergyBoundaryUnixSecond) nextBoundary = _lastLiveEnergyBoundaryUnixSecond + MQTT_ENERGY_PUBLISH_ALIGN_SECONDS;
            _nextEnergyPublishUnixSecond = nextBoundary;
        }
    }

    static void _publishSystemDynamic() {
        SpiRamAllocator allocator;
        JsonDocument doc(&allocator);
        doc["unixTime"] = CustomTime::getUnixTimeMilliseconds();

        SpiRamAllocator allocatorSystemDynamic;
        JsonDocument docSystemDynamic(&allocatorSystemDynamic);
        SystemDynamicInfo systemDynamicInfo;
        populateSystemDynamicInfo(systemDynamicInfo);
        systemDynamicInfoToJson(systemDynamicInfo, docSystemDynamic);
        doc["data"] = docSystemDynamic;

        if (!_publishJsonReliable(Reliable::SystemDynamic, doc, _mqttTopicSystemDynamic)) return;
        _publishMqtt.systemDynamic = false;
        _lastMillisSystemDynamicPublished = millis64();
    }

    static void _publishStatistics() {
        SpiRamAllocator allocator;
        JsonDocument doc(&allocator);
        doc["unixTime"] = CustomTime::getUnixTimeMilliseconds();

        SpiRamAllocator allocatorStatistics;
        JsonDocument docStatistics(&allocatorStatistics);
        statisticsToJson(statistics, docStatistics);
        doc["statistics"] = docStatistics;

        if (!_publishJsonReliable(Reliable::Statistics, doc, _mqttTopicStatistics)) return;
        _publishMqtt.statistics = false;
        _lastMillisStatisticsPublished = millis64();
    }

    // One record per cycle. A backlog of archived crashes is a few hundred kB of
    // back-to-back publishes, so draining across cycles lets meter and log
    // traffic still get a turn. The flag is only ever cleared here; re-arming is
    // _checkIfPublishCrashNeeded()'s job, so a failure costs one interval rather
    // than every crash publish until the next reboot.
    static void _publishCrash() {
        uint32_t index = 0;

        for (uint32_t attempt = 0; attempt < CRASH_PUBLISH_MAX_ATTEMPTS_PER_CYCLE; attempt++) {
            switch (_publishCrashJson(index)) {
                case CrashPublishOutcome::Published:
                    _lastMillisCrashPublished = millis64();
                    _publishMqtt.crash = false;
                    return;

                case CrashPublishOutcome::Empty:
                    // Clock advanced even though nothing was sent: an archive
                    // holding only Skip records still reports hasArchivedCrash(),
                    // so _checkIfPublishCrashNeeded() would re-arm on the next
                    // 100 ms tick and rescan the whole archive forever.
                    _lastMillisCrashPublished = millis64();
                    _publishMqtt.crash = false;
                    return;

                case CrashPublishOutcome::Retry:
                    LOG_ERROR("Failed to publish crash data, retrying on a later cycle");
                    _lastMillisCrashPublished = millis64();
                    _publishMqtt.crash = false;
                    return;

                case CrashPublishOutcome::Skip:
                    index++; // Record left in place, so step past it
                    break;

                case CrashPublishOutcome::Dropped:
                    break; // Removed, so the same index now holds the next record
            }
        }

        LOG_WARNING("Gave up on this crash publish cycle after %d records that could not be sent",
                    CRASH_PUBLISH_MAX_ATTEMPTS_PER_CYCLE);
        _lastMillisCrashPublished = millis64();
        _publishMqtt.crash = false;
    }

    static void _publishLog(const LogEntry& entry)
    {
        char logTopic[sizeof(_mqttTopicLog) + 8 + 2]; // 8 is the maximum size of the log level string
        snprintf(logTopic, sizeof(logTopic), "%s/%s", _mqttTopicLog, AdvancedLogger::logLevelToStringLower(entry.level));

        SpiRamAllocator allocator;
        JsonDocument doc(&allocator);
        char timestamp[TIMESTAMP_ISO_BUFFER_SIZE];
        // Boot lines are queued before the first time sync and would reach the cloud dated 1970
        uint64_t unixMs = UnixTime::rebuildPreSyncTime(entry.unixTimeMilliseconds, entry.millis,
                                                       CustomTime::getUnixTimeMilliseconds(), millis64());
        AdvancedLogger::getTimestampIsoUtcFromUnixTimeMilliseconds(unixMs, timestamp, sizeof(timestamp));
        
        doc["timestamp"] = timestamp;
        doc["millis"] = entry.millis;
        doc["core"] = entry.coreId;
        doc["file"] = entry.file;
        doc["function"] = entry.function;
        doc["message"] = entry.message;

        if (!_publishJson(doc, logTopic)) LOG_ERROR("Failed to publish log entry");
    }

    // Fast path meant to beat the capacitor hold-up window: published directly,
    // not through Shadow. Power/pf/voltage snapshot fetched here (not carried in
    // AlarmEntry) to stay fresh and keep the queued struct tiny.
    static void _publishAlarm(const AlarmEntry& entry)
    {
        SpiRamAllocator allocator;
        JsonDocument doc(&allocator);

        doc["eventId"] = entry.eventId;
        doc["unixTime"] = entry.unixTimeMs;
        doc["type"] = entry.type;

        MeterValues voltageValues;
        if (Ade7953::getMeterValues(voltageValues, 0)) {
            doc["voltage"] = roundToDecimals(Ade7953::getV1Voltage(), MQTT_GRID_VOLTAGE_PAYLOAD_DECIMALS);
        }

        JsonArray channels = doc["channels"].to<JsonArray>();
        for (uint8_t i = 0; i < globalHwProfile->totalChannelCount; i++) {
            if (!Ade7953::isChannelActive(i)) continue;
            MeterValues meterValues;
            if (!Ade7953::getMeterValues(meterValues, i)) continue;
            JsonObject channel = channels.add<JsonObject>();
            channel["channel"] = i;
            channel["power"] = roundToDecimals(meterValues.activePower, POWER_DECIMALS);
            channel["pf"] = roundToDecimals(meterValues.powerFactor, POWER_FACTOR_DECIMALS);
        }

        if (!_publishJson(doc, _mqttTopicAlarm)) LOG_ERROR("Failed to publish alarm");
    }

    static void _checkPublishMqtt() {
        // One at a time, the next once the broker confirms it: the flags left set are for the next passes.
        // Meter data comes after the two sent once a minute, which its backlog could otherwise hold back.
        if (_publishMqtt.energy && _readyForReliable()) _publishEnergy();
        if (_publishMqtt.grid && _readyForReliable()) _publishGrid();
        if (_publishMqtt.meter && _readyForReliable()) _publishMeter();
        if (_publishMqtt.systemDynamic && _readyForReliable()) _publishSystemDynamic();
        if (_publishMqtt.statistics && _readyForReliable()) _publishStatistics();
        if (_publishMqtt.crash && _readyForReliable()) _publishCrash();
        if (millis64() >= _nextJobsRequestMillis && !_isOtaBusy()) _publishJobsRequest();
    }

    static void _checkIfPublishMeterNeeded() {
        if (_publishMqtt.meter) return;
        UBaseType_t queueSize = _meterQueue ? uxQueueMessagesWaiting(_meterQueue) : 0;
        size_t estimatedJsonSize = queueSize * MQTT_METER_ESTIMATED_PER_ENTRY;

        // Queue capacity in entries; used to force a publish before pushMeter()'s
        // ring buffer starts silently dropping the oldest queued entry
        UBaseType_t meterQueueCapacity = MQTT_METER_QUEUE_SIZE / sizeof(PayloadMeter);
        bool queueAlmostFull = queueSize >= (UBaseType_t)(meterQueueCapacity * MQTT_METER_QUEUE_ALMOST_FULL_RATIO);

        // Publish (power-only payload) if power data is enabled AND either:
        // 1. Queue reaches the byte threshold (at least the billable size for efficiency), OR
        // 2. The queue is close to capacity, regardless of threshold (avoid silently dropping entries)
        // OR, independent of power data being enabled:
        // 3. Enough time has passed since the last publish (flush whatever is queued)
        // The real size is checked while _publishMeter() builds the message
        // It is better to underestimate here (thus, the real payload will be more than 5kB) so we use all of the billable size
        // and only "risk" losing a few entries, which will just be published on the next cycle
        // Threshold and max interval are shadow-configurable (system.meter_publish_threshold_bytes / max_interval_ms)
        if (
            (((estimatedJsonSize >= _meterPublishThresholdBytes) || queueAlmostFull) && _sendPowerDataEnabled) ||
            ((millis64() - _lastMillisMeterPublished) > _meterPublishMaxIntervalMs)
        ) {
            _publishMqtt.meter = true;
            LOG_DEBUG("Set flag to publish meter data (queue: %u/%u entries, real size checked during publish)", queueSize, meterQueueCapacity);
        }
    }

    static void _checkIfPublishGridNeeded() {
        if (_publishMqtt.grid) return;
        UBaseType_t queueSize = _gridQueue ? uxQueueMessagesWaiting(_gridQueue) : 0;
        if (queueSize == 0) return;

        uint64_t nowUnixSecond = CustomTime::getUnixTime();

        // First check since (re)connect: schedule the next aligned boundary
        // rather than publishing immediately, so even the first grid publish
        // lands on wall-clock alignment.
        // Also after the clock stepped back, instead of waiting for it to catch up.
        if (_nextGridPublishUnixSecond == 0 || _nextGridPublishUnixSecond > nowUnixSecond + 2 * MQTT_GRID_PUBLISH_ALIGN_SECONDS) {
            _nextGridPublishUnixSecond = MqttGridSchedule::nextAlignedBoundarySeconds(nowUnixSecond, MQTT_GRID_PUBLISH_ALIGN_SECONDS);
            return;
        }

        // Wall-clock-aligned, not a relative interval: `>=` (not `==`) so a
        // delayed loop tick still catches the boundary instead of missing it
        if (nowUnixSecond >= _nextGridPublishUnixSecond) {
            _publishMqtt.grid = true;
            LOG_DEBUG("Set flag to publish grid data (queue: %u points)", queueSize);
        }
    }

    // True once every active channel with valid measurements (plus the
    // base-phase voltage read, channel 0) has been serviced at or after the
    // given boundary - i.e. no point in the snapshot would actually be
    // leftover data from before the boundary. Channels are read round-robin
    // over a shared mux (WDRR-scheduled), so this can take a few seconds to
    // become true; the caller caps the wait with a deadline.
    static bool _allActiveChannelsFreshSinceBoundary(uint64_t boundaryUnixMs) {
        MeterValues meterValuesZeroChannel;
        if (!Ade7953::getMeterValues(meterValuesZeroChannel, 0) ||
            meterValuesZeroChannel.lastUnixTimeMilliseconds < boundaryUnixMs) {
            return false;
        }

        for (uint8_t i = 0; i < globalHwProfile->totalChannelCount; i++) {
            if (Ade7953::isChannelActive(i) && Ade7953::hasChannelValidMeasurements(i)) {
                MeterValues meterValues;
                if (!Ade7953::getMeterValues(meterValues, i) ||
                    meterValues.lastUnixTimeMilliseconds < boundaryUnixMs) {
                    return false;
                }
            }
        }
        return true;
    }

    static void _checkIfPublishEnergyNeeded() {
        if (_publishMqtt.energy) return;
        uint64_t nowUnixSecond = CustomTime::getUnixTime();

        // First check since (re)connect: schedule the next aligned boundary
        // rather than publishing immediately, so even the first energy publish
        // lands on wall-clock alignment.
        if (_nextEnergyPublishUnixSecond == 0) {
            _nextEnergyPublishUnixSecond = MqttGridSchedule::nextAlignedBoundarySeconds(nowUnixSecond, MQTT_ENERGY_PUBLISH_ALIGN_SECONDS);
            return;
        }

        // Once the boundary is reached, hold the publish until every channel
        // has crossed it too (so the snapshot can't mix a fresh reading with
        // one that's actually leftover from before the boundary), capped by
        // a deadline so one starved channel can't block the topic forever.
        bool allFresh = nowUnixSecond >= _nextEnergyPublishUnixSecond &&
                         _allActiveChannelsFreshSinceBoundary(_nextEnergyPublishUnixSecond * 1000ULL);
        if (MqttEnergyPublishGate::shouldPublishNow(nowUnixSecond, _nextEnergyPublishUnixSecond,
                                                     MQTT_ENERGY_PUBLISH_DEADLINE_SECONDS, allFresh)) {
            _publishMqtt.energy = true;
            LOG_DEBUG("Set flag to publish energy data");
        }
    }

    static void _snapshotActiveEnergy(uint32_t boundaryUnixSecond) {
        _heldCaptureBoundary = boundaryUnixSecond;
        _heldCaptureGeneration = OfflineEnergy::getGeneration();
        _heldCaptureCount = 0;
        for (uint8_t i = 0; i < globalHwProfile->totalChannelCount && _heldCaptureCount < MAX_CHANNEL_COUNT; i++) {
            if (!Ade7953::isChannelActive(i) || !Ade7953::hasChannelValidMeasurements(i)) continue;
            MeterValues meterValues;
            if (!Ade7953::getMeterValues(meterValues, i)) continue;
            _heldCapture[_heldCaptureCount++] = {
                i,
                meterValues.lastUnixTimeMilliseconds,
                meterValues.activeEnergyImported,
                meterValues.activeEnergyExported
            };
        }
    }

    static void _flushHeldCapture() {
        if (_heldCaptureCount == 0) return;
        OfflineEnergy::append(_heldCapture, _heldCaptureCount, _heldCaptureGeneration);
        _heldCaptureCount = 0;
    }

    static void _checkOfflineEnergyCapture(bool connected) {
        _settleReliable();

        // Without a synced clock a record would carry a wrong absolute time; nothing is captured
        if (!CustomTime::isTimeSynched()) return;

        uint64_t nowUnixSecond = CustomTime::getUnixTime();

        // Clock stepped back: re-arm both targets instead of waiting for the clock to catch up
        if (_nextOfflineCaptureUnixSecond > nowUnixSecond + 2 * MQTT_ENERGY_PUBLISH_ALIGN_SECONDS) {
            _flushHeldCapture();
            _nextOfflineCaptureUnixSecond = 0;
            _nextEnergyPublishUnixSecond = 0;
            _publishMqtt.energy = false;
        }

        // Disconnected with a minute still held: it goes to flash, so a live retry of the same
        // boundary after a brief link flap must not send it again with a later timestamp
        if (!connected && _heldCaptureCount > 0) {
            if (_nextEnergyPublishUnixSecond == _heldCaptureBoundary) {
                _publishMqtt.energy = false;
                _nextEnergyPublishUnixSecond = 0;
            }
            _flushHeldCapture();
        }

        if (_nextOfflineCaptureUnixSecond == 0) {
            _nextOfflineCaptureUnixSecond = MqttGridSchedule::nextAlignedBoundarySeconds(nowUnixSecond, MQTT_ENERGY_PUBLISH_ALIGN_SECONDS);
            return;
        }

        // Same gate as the live snapshot, so a buffered minute holds the readings a live one would have
        bool allFresh = nowUnixSecond >= _nextOfflineCaptureUnixSecond &&
                        _allActiveChannelsFreshSinceBoundary(_nextOfflineCaptureUnixSecond * 1000ULL);
        if (!MqttEnergyPublishGate::shouldPublishNow(nowUnixSecond, _nextOfflineCaptureUnixSecond,
                                                     MQTT_ENERGY_PUBLISH_DEADLINE_SECONDS, allFresh)) {
            return;
        }

        uint64_t boundary = _nextOfflineCaptureUnixSecond;

        // A minute held from an earlier boundary was never confirmed live (_settleReliable
        // clears it on confirmation). One held for this boundary is the live copy awaiting its PUBACK.
        if (_heldCaptureBoundary != boundary) _flushHeldCapture();

        _nextOfflineCaptureUnixSecond = MqttGridSchedule::nextAlignedBoundarySeconds(nowUnixSecond, MQTT_ENERGY_PUBLISH_ALIGN_SECONDS);

        // The live snapshot runs earlier in the same loop pass and may already have sent this boundary
        if (_lastLiveEnergyBoundaryUnixSecond == boundary) return;

        _snapshotActiveEnergy((uint32_t)boundary);

        // Offline: no live publish can follow, write it now rather than a minute later
        if (!connected) _flushHeldCapture();
    }

    static void _checkOfflineEnergyReplay() {
        if (!_readyForReliable()) return;
        if (!OfflineEnergy::hasBacklog()) return;
        // A chunk that the broker refuses by closing the connection must not keep the device reconnecting
        uint64_t interval = _replayFailures >= MQTT_OFFLINE_ENERGY_REPLAY_MAX_FAILURES ? MQTT_OFFLINE_ENERGY_REPLAY_SLOW_INTERVAL_MS : MQTT_OFFLINE_ENERGY_REPLAY_INTERVAL_MS;
        if (millis64() - _lastOfflineReplayMillis < interval) return;
        _lastOfflineReplayMillis = millis64();

        SpiRamAllocator allocator;
        JsonDocument doc(&allocator);
        if (!OfflineEnergy::prepareReplayChunk(doc, MQTT_OFFLINE_ENERGY_REPLAY_MAX_PAYLOAD_BYTES)) return;
        if (doc.overflowed()) {
            LOG_WARNING("Offline energy replay chunk overflowed PSRAM, retrying later");
            return;
        }

        // Committed only once confirmed: a chunk lost with a dropping link is offered again
        _publishJsonReliable(Reliable::EnergyReplay, doc, _mqttTopicEnergy);
    }

    static void _checkIfPublishSystemDynamicNeeded() {
        if (_publishMqtt.systemDynamic) return;
        if ((millis64() - _lastMillisSystemDynamicPublished) > MQTT_MAX_INTERVAL_SYSTEM_DYNAMIC_PUBLISH) {
            _publishMqtt.systemDynamic = true;
            LOG_DEBUG("Set flag to publish system dynamic");
        }
    }
    
    static void _checkIfPublishStatisticsNeeded() {
        if (_publishMqtt.statistics) return;
        if ((millis64() - _lastMillisStatisticsPublished) > MQTT_MAX_INTERVAL_STATISTICS_PUBLISH) {
            _publishMqtt.statistics = true;
            LOG_DEBUG("Set flag to publish statistics");
        }
    }

    // The interval is checked before the archive, since hasArchivedCrash() walks
    // a LittleFS directory and this runs on every MQTT loop tick.
    static void _checkIfPublishCrashNeeded() {
        if (_publishMqtt.crash) return;
        if ((millis64() - _lastMillisCrashPublished) <= MQTT_MAX_INTERVAL_CRASH_PUBLISH) return;
        if (_crashPublishFailures >= CRASH_PUBLISH_MAX_FAILURES) return; // Until the next boot

        if (CrashMonitor::hasArchivedCrash()) {
            _publishMqtt.crash = true;
            LOG_DEBUG("Set flag to publish crash");
        } else {
            // Nothing pending: reset the clock so an idle device is not walking
            // the directory on every single tick
            _lastMillisCrashPublished = millis64();
        }
    }

    // MQTT operations
    // ===============

    static bool _setupMqttWithDeviceCertificates() {
        if (!_setCertificatesFromPreferences()) {
            LOG_ERROR("Failed to set certificates");
            return false;
        }

        // Check if certificate buffers are allocated
        if (_awsIotCoreCert == nullptr || _awsIotCorePrivateKey == nullptr) {
            LOG_ERROR("Certificate buffers not allocated");
            return false;
        }

        // Validate certificates before setting them
        if (!_validateCertificateFormat(_awsIotCoreCert, "device cert") ||
            !_validateCertificateFormat(_awsIotCorePrivateKey, "private key")) {
            LOG_ERROR("Certificate validation failed");
            return false;
        }

        _net.client.setCACert(AWS_IOT_CORE_CA_CERT);
        _net.client.setCertificate(_awsIotCoreCert);
        _net.client.setPrivateKey(_awsIotCorePrivateKey);

        LOG_DEBUG("MQTT certificates setup complete");
        return true;
    }

    static bool _connectMqtt()
    {
        LOG_DEBUG("Attempting to connect to MQTT (attempt %lu)...", _mqttConnectionAttempt + 1);

        if (_clientMqtt.connect()) // Automatically uses the certificates set in _setupMqttWithDeviceCertificates
        {
            LOG_INFO("Connected to MQTT");

            _sessionLossLogged = false;
            _mqttConnectionAttempt = 0; // Reset attempt counter on success
            _nextMqttConnectionAttemptMillis = 0; // Reset next attempt time

            // A target left over from before the outage would publish current readings under an
            // old boundary that the offline capture already holds. Restart at the next boundary.
            _nextEnergyPublishUnixSecond = 0;
            _publishMqtt.energy = false;
            statistics.mqttConnections++;

            _subscribeToTopics();

            // Publish data on connection (except meter and crash)
            _publishMqtt.systemDynamic = true;
            _publishMqtt.statistics = true;
            _nextJobsRequestMillis = 0;

            return true;
        } else {
            int32_t currentState = _clientMqtt.state();
            _mqttConnectionAttempt++;
            statistics.mqttConnectionErrors++;

            uint64_t backoffDelay = calculateExponentialBackoff(_mqttConnectionAttempt, MQTT_INITIAL_RETRY_INTERVAL, MQTT_MAX_RETRY_INTERVAL, MQTT_RETRY_MULTIPLIER);
            _nextMqttConnectionAttemptMillis = millis64() + backoffDelay;
            char backoffHuman[DURATION_FORMAT_BUFFER_SIZE];
            DurationFormat::humanizeDuration(backoffDelay, backoffHuman, sizeof(backoffHuman));
            // A short outage stays a WARNING; a persistent one escalates to ERROR
            if (_mqttConnectionAttempt >= MQTT_CONNECT_FAILURE_ERROR_THRESHOLD) {
                LOG_ERROR("MQTT connect failed (attempt %lu): %s (%d), next attempt in %s", _mqttConnectionAttempt, _getMqttStateReason(currentState), currentState, backoffHuman);
            } else {
                LOG_WARNING("MQTT connect failed (attempt %lu): %s (%d), next attempt in %s", _mqttConnectionAttempt, _getMqttStateReason(currentState), currentState, backoffHuman);
            }

            return false;
        }
    }

    static bool _setCertificatesFromPreferences() {
        if (_awsIotCoreCert == nullptr || _awsIotCorePrivateKey == nullptr) {
            LOG_ERROR("Certificate buffers not allocated");
            return false;
        }

        memset(_awsIotCoreCert, 0, CERTIFICATE_BUFFER_SIZE);
        memset(_awsIotCorePrivateKey, 0, CERTIFICATE_BUFFER_SIZE);

        Preferences preferences;
        if (!preferences.begin(PREFERENCES_NAMESPACE_FACTORY, true)) {
            LOG_ERROR("Failed to open factory namespace");
            return false;
        }

        size_t maxLenCertRetrieval = CERTIFICATE_BUFFER_SIZE - 1; // Leave space for null terminator
        preferences.getString(FACTORY_KEY_CERT_PEM, _awsIotCoreCert, maxLenCertRetrieval);
        preferences.getString(FACTORY_KEY_KEY_PEM, _awsIotCorePrivateKey, maxLenCertRetrieval);
        preferences.end();

        if (strlen(_awsIotCoreCert) == 0 || strlen(_awsIotCorePrivateKey) == 0 ||
            !_validateCertificateFormat(_awsIotCoreCert, "device cert") ||
            !_validateCertificateFormat(_awsIotCorePrivateKey, "private key")) {
            LOG_ERROR("Invalid device certificates in factory namespace");
            _clearCertificatesRuntime();
            return false;
        }

        LOG_DEBUG("Certificates loaded from factory namespace");
        return true;
    }

    // Null if there is nothing to send or no memory
    static uint8_t* _serializePayload(JsonDocument &jsonDocument, size_t* length) {
        *length = jsonDocument.overflowed() ? 0 : measureJson(jsonDocument);
        uint8_t* payload = *length > 0 ? (uint8_t*)ps_malloc(*length + 1) : nullptr;
        if (payload != nullptr) serializeJson(jsonDocument, (char*)payload, *length + 1);
        return payload;
    }

    static bool _publishJson(JsonDocument &jsonDocument, const char* topic, bool retain) {
        bool published = false;
        if (!CustomNet::isFullyConnected() || !_clientMqtt.online()) {
            LOG_WARNING("MQTT not connected (%s). Skipping publish on %s", _getMqttStateReason(_clientMqtt.state()), topic);
        } else {
            size_t length = 0;
            uint8_t* payload = _serializePayload(jsonDocument, &length);
            published = _clientMqtt.publish(topic, payload, length, retain);
            free(payload);
            if (!published) LOG_WARNING("Failed to publish %zu bytes to %s. MQTT client state: %s", length, topic, _getMqttStateReason(_clientMqtt.state()));
        }

        if (published) statistics.mqttMessagesPublished++;
        else statistics.mqttMessagesPublishedError++;
        return published;
    }

    // Reliable publishing
    // ===================

    static const char* _reliableName(Reliable kind) {
        switch (kind) {
            case Reliable::Meter: return "meter data";
            case Reliable::Grid: return "grid data";
            case Reliable::Energy: return "energy data";
            case Reliable::EnergyReplay: return "offline energy";
            case Reliable::SystemDynamic: return "system dynamic info";
            case Reliable::Statistics: return "statistics";
            case Reliable::Crash: return "crash data";
            case Reliable::Collector: return "collector data";
        }
        return "unknown";
    }

    // Frees `payload`. True once handed to the client: _settleReliable() has the outcome.
    static bool _publishReliable(Reliable kind, const char* topic, uint8_t* payload, size_t length) {
        bool onFlash = kind == Reliable::Energy || kind == Reliable::EnergyReplay || kind == Reliable::Crash;
        bool accepted = _clientMqtt.publishReliable(topic, payload, length,
                                                    onFlash ? ReliableMqtt::AfterDrop::Fail : ReliableMqtt::AfterDrop::Resend);
        free(payload);
        if (accepted) {
            _lastReliable = kind;
            return true;
        }
        _reliableRetryAtMs = millis64() + MQTT_NO_MEMORY_RETRY_MS;
        statistics.mqttMessagesPublishedError++;
        LOG_ERROR("Failed to publish %s (%zu bytes): no memory", _reliableName(kind), length);
        return false;
    }

    static bool _publishJsonReliable(Reliable kind, JsonDocument &jsonDocument, const char* topic) {
        size_t length = 0;
        uint8_t* payload = _serializePayload(jsonDocument, &length);
        return _publishReliable(kind, topic, payload, length);
    }

    static void _settleReliable() {
        bool delivered = false;
        if (!_clientMqtt.takeOutcome(&delivered)) return;

        if (delivered) statistics.mqttMessagesPublished++;
        else {
            statistics.mqttMessagesPublishedError++;
            _cloudSessionLost(_reliableName(_lastReliable));
        }

        switch (_lastReliable) {
            case Reliable::Energy:
                if (_heldCaptureBoundary != _lastLiveEnergyBoundaryUnixSecond) break; // Already moved to flash
                if (delivered) _heldCaptureCount = 0;
                else _flushHeldCapture();
                break;
            case Reliable::EnergyReplay:
                if (delivered) {
                    _replayFailures = 0;
                    OfflineEnergy::commitReplayChunk(); // Otherwise the same chunk is offered again
                } else if (++_replayFailures == MQTT_OFFLINE_ENERGY_REPLAY_MAX_FAILURES) {
                    LOG_WARNING("Offline energy not delivered after %lu attempts in a row, trying less often", _replayFailures);
                }
                break;
            case Reliable::Crash:
                if (delivered) {
                    _crashPublishFailures = 0;
                    // Kept in dev, to inspect it locally too: it is then published again and again,
                    // which is harmless since it has the same ID
                    #ifndef ENV_DEV
                    CrashMonitor::removeArchivedCrash(_crashInFlight);
                    #endif
                } else if (++_crashPublishFailures >= CRASH_PUBLISH_MAX_FAILURES) {
                    LOG_WARNING("Crash %s not delivered after %lu attempts, waiting for the next boot", _crashInFlight, _crashPublishFailures);
                }
                break;
            default: // Sent again across reconnects, so this is the end of it
                if (!delivered) LOG_WARNING("Gave up on a message of %s: the broker never confirmed it", _reliableName(_lastReliable));
        }
    }

    // Queue processing and streaming
    // ==============================

    static void _processLogQueue(uint32_t budgetMs)
    {
        if (!_initializeLogQueue()) return;

        // Time-budgeted per pass: after an outage the backlog is drained over several loops instead of
        // blocking the task in one long burst of TLS writes, so the other publishes get their turn.
        const uint64_t startMs = millis64();
        LogEntry entry;
        uint32_t loops = 0;
        while (loops < MAX_LOOP_ITERATIONS &&
               millis64() - startMs < budgetMs &&
               xQueueReceive(_logQueue, &entry, 0) == pdTRUE) { // Time to wait should be 0 so we don't block the publisher
            loops++;
            if (CustomNet::isFullyConnected() && _clientMqtt.online()) {
                _publishLog(entry);
            } else {
                // If not connected, put it back in the queue if there's space
                xQueueSendToFront(_logQueue, &entry, 0);
                break; // Stop processing if not connected
            }
        }
    }

    // Drained ahead of the log queue in _handleConnectedState().
    static void _processAlarmQueue()
    {
        if (!_initializeAlarmQueue()) return;

        AlarmEntry entry;
        uint32_t loops = 0;
        while (xQueueReceive(_alarmQueue, &entry, 0) == pdTRUE && loops < MAX_LOOP_ITERATIONS) {
            loops++;
            if (CustomNet::isFullyConnected() && _clientMqtt.online()) {
                _publishAlarm(entry);
            } else {
                xQueueSendToFront(_alarmQueue, &entry, 0);
                break;
            }
        }
    }

    // Publishes one archived crash as a single message: it either lands whole or
    // does not land at all. The chunked sequence this replaced left permanently
    // incomplete records behind whenever it failed part-way.
    static CrashPublishOutcome _publishCrashJson(uint32_t index) {
        char baseName[CRASH_ARCHIVE_NAME_BUFFER_SIZE];
        if (!CrashMonitor::getArchivedCrashAt(index, baseName, sizeof(baseName))) {
            LOG_DEBUG("No archived crash pending publication at index %lu", index);
            return CrashPublishOutcome::Empty;
        }

        SpiRamAllocator allocator;
        JsonDocument doc(&allocator);
        if (!CrashMonitor::getArchivedCrashMetadata(baseName, doc)) {
            // Unparseable metadata will never become publishable, and leaving it
            // in place would block every later record behind it
            LOG_ERROR("Dropping archived crash %s: its metadata could not be read", baseName);
            CrashMonitor::removeArchivedCrash(baseName);
            return CrashPublishOutcome::Dropped;
        }

        size_t compressedSize = CrashMonitor::getArchivedCrashDumpSize(baseName);
        if (compressedSize == 0) {
            LOG_ERROR("Dropping archived crash %s: its core dump is missing or empty", baseName);
            CrashMonitor::removeArchivedCrash(baseName);
            return CrashPublishOutcome::Dropped;
        }

        doc["unixTime"] = CustomTime::getUnixTimeMilliseconds();
        doc["coreDumpEncoding"] = "gzip+base64";

        // Checked before spending PSRAM on the encode. See fitsPublishLimit() for
        // where the ceiling comes from.
        size_t topicLength = strlen(_mqttTopicCrash);
        size_t metadataBytes = measureJson(doc) + CRASH_PUBLISH_COREDUMP_FIELD_OVERHEAD;
        if (!CrashArchivePolicy::fitsPublishLimit(compressedSize, metadataBytes, topicLength)) {
            LOG_ERROR(
                "Archived crash %s does not fit one publish: %zu compressed bytes plus %zu bytes of metadata exceed the %zu byte payload limit. Record kept on flash for retrieval over the local API.",
                baseName, compressedSize, metadataBytes, CrashArchivePolicy::maxPublishPayloadBytes(topicLength)
            );
            // Never publishable, but still worth keeping on flash. Stepped over
            // rather than retried, otherwise it stays the oldest record forever
            // and no later crash ever reaches the cloud.
            return CrashPublishOutcome::Skip;
        }

        uint8_t* compressed = (uint8_t*)ps_malloc(compressedSize);
        if (compressed == nullptr) {
            LOG_ERROR("Failed to allocate %zu bytes in PSRAM for the archived core dump", compressedSize);
            return CrashPublishOutcome::Retry;
        }

        size_t readSize = 0;
        if (!CrashMonitor::readArchivedCrashDump(baseName, compressed, compressedSize, &readSize) || readSize == 0) {
            LOG_ERROR("Failed to read the archived core dump for %s", baseName);
            free(compressed);
            return CrashPublishOutcome::Retry;
        }

        size_t encodedBufferSize = CrashArchivePolicy::base64EncodedSize(readSize) + 1; // Null terminator
        uint8_t* encoded = (uint8_t*)ps_malloc(encodedBufferSize);
        if (encoded == nullptr) {
            LOG_ERROR("Failed to allocate %zu bytes in PSRAM for the base64 core dump", encodedBufferSize);
            free(compressed);
            return CrashPublishOutcome::Retry;
        }

        size_t encodedLength = 0;
        int32_t ret = mbedtls_base64_encode(encoded, encodedBufferSize, &encodedLength, compressed, readSize);
        free(compressed);

        if (ret != 0) {
            LOG_ERROR("Base64 encoding failed for crash %s (mbedtls: %d)", baseName, ret);
            free(encoded);
            return CrashPublishOutcome::Retry;
        }
        encoded[encodedLength] = '\0';

        // Linked, not copied: the document holds the pointer, so `encoded` has to
        // outlive serialization
        doc["coreDump"] = JsonString((const char*)encoded, encodedLength, true);

        bool published = _publishJsonReliable(Reliable::Crash, doc, _mqttTopicCrash);
        free(encoded);
        if (!published) return CrashPublishOutcome::Retry;

        snprintf(_crashInFlight, sizeof(_crashInFlight), "%s", baseName);
        LOG_DEBUG("Publishing crash %s in a single message (%zu bytes of gzipped dump, %zu bytes encoded)",
                 baseName, readSize, encodedLength);

        return CrashPublishOutcome::Published;
    }

    static void _publishJobsRequest() {
        // Set before the outcome is known: a failure or a lost response waits for the retry interval
        _scheduleJobsRequest(CLOUD_JOBS_REQUEST_RETRY_INTERVAL);

        char token[sizeof(CLOUD_CLOCK_CHECK_TOKEN_PREFIX) + 20]; // 20: digits of a uint64_t
        snprintf(token, sizeof(token), CLOUD_CLOCK_CHECK_TOKEN_PREFIX "%llu", millis64());

        SpiRamAllocator allocator;
        JsonDocument doc(&allocator);
        doc["clientToken"] = token;

        char topic[MQTT_TOPIC_BUFFER_SIZE];
        _constructMqttTopicReservedThings("jobs/get", topic, sizeof(topic));
        if (!_publishJson(doc, topic)) LOG_DEBUG("Failed to publish the jobs request");
    }

    static void _publishOtaJobDetail(const char* jobId) {
        char jobTopic[MQTT_TOPIC_BUFFER_SIZE];
        snprintf(jobTopic, sizeof(jobTopic), "jobs/%s/get", jobId);

        char fullTopic[MQTT_TOPIC_BUFFER_SIZE];
        _constructMqttTopicReservedThings(jobTopic, fullTopic, sizeof(fullTopic));

        SpiRamAllocator allocator;
        JsonDocument doc(&allocator); // This could be empty, but we send the time anyway
        doc["unixTime"] = CustomTime::getUnixTimeMilliseconds();
        
        if (_publishJson(doc, fullTopic)) {
            LOG_DEBUG("Requested job details for: %s", jobId);
        } else {
            LOG_ERROR("Failed to request job details for: %s", jobId);
        }
    }

    // Certificates management
    // =======================

    static void _clearCertificatesRuntime() {
        if (_awsIotCoreCert) memset(_awsIotCoreCert, 0, CERTIFICATE_BUFFER_SIZE);
        if (_awsIotCorePrivateKey) memset(_awsIotCorePrivateKey, 0, CERTIFICATE_BUFFER_SIZE);
        LOG_INFO("In-memory certificates cleared");
    }

    static bool _validateCertificateFormat(const char* cert, const char* certType) {
        if (!cert || strlen(cert) == 0) {
            LOG_ERROR("Certificate %s is empty or null", certType);
            return false;
        }

        // Check for valid PEM format (either standard or RSA private key)
        bool hasValidHeader = strstr(cert, "-----BEGIN CERTIFICATE-----") != nullptr ||
                              strstr(cert, "-----BEGIN PRIVATE KEY-----") != nullptr ||
                              strstr(cert, "-----BEGIN RSA PRIVATE KEY-----") != nullptr;

        if (!hasValidHeader) {
            LOG_ERROR("Certificate %s does not have valid PEM header", certType);
            return false;
        }

        return true;
    }

    // Connection handling
    // ===================

    static void _handleConnecting() {
        // Already disconnected: a pending interface-change request has nothing to
        // drop, and leaving it set would kill the FIRST session established over
        // the new route for no reason.
        _reconnectRequested = false;

        // Wait for time sync before attempting connection to avoid LWIP lock conflicts
        if (!CustomTime::isTimeSynched()) {
            delay(5000);
            LOG_DEBUG("Waiting for time sync before MQTT connection");
            return;
        }

#ifdef ENV_DEV
        if (_isSimulatedOutage()) return;
#endif

        if (millis64() >= _nextMqttConnectionAttemptMillis) {
            // Small delay to allow LWIP/SNTP operations to complete
            delay(100);
            if (CustomNet::isFullyConnected(true)) _connectMqtt();
        }
    }

    // True once nothing is waiting for the broker's confirmation
    static bool _waitForReliable(uint32_t timeoutMs) {
        uint64_t startMs = millis64();
        while (_clientMqtt.isInFlight()) {
            if (millis64() - startMs >= timeoutMs || !_clientMqtt.pump()) return false;
            _clientMqtt.discardInbound(); // Too late to act on it, and a full inbox would stop the reads
            delay(MQTT_STOP_POLL_INTERVAL_MS);
        }
        _settleReliable();
        return true;
    }

    // Sends what only lives in RAM before a restart. The deadline counts from the stop request:
    // stopTaskGracefully() deletes the task after TASK_STOPPING_TIMEOUT, wherever it is.
    static void _publishLastData() {
        auto remainingMs = []() -> uint32_t {
            uint64_t now = millis64();
            return now < _lastDataDeadlineMs ? (uint32_t)(_lastDataDeadlineMs - now) : 0;
        };
        auto canSend = [&remainingMs]() { return remainingMs() > 0 && CustomNet::isFullyConnected() && _clientMqtt.online(); };
        if (_reconnectRequested || !canSend()) return;

        // First one small publish, to be confirmed: on a link that died silently the rest would block
        // in a write for longer than the task has left
        _settleReliable();
        _publishMqtt.statistics = true;
        if (_clientMqtt.readyForReliable()) _publishStatistics();
        if (!_waitForReliable(min(remainingMs(), (uint32_t)MQTT_STOP_PING_TIMEOUT_MS))) {
            LOG_DEBUG("Broker not answering, skipping the last publishes");
            return;
        }

        _processAlarmQueue();
        for (uint32_t loops = 0; loops < MAX_LOOP_ITERATIONS && canSend() && _sendPowerDataEnabled &&
                                 _meterQueue && uxQueueMessagesWaiting(_meterQueue) > 0; loops++) {
            _publishMeter(); // One message per call
            if (!_clientMqtt.isInFlight()) break; // No memory for it
            if (!_waitForReliable(remainingMs())) return;
        }
        if (canSend()) _publishGrid();
        if (!_waitForReliable(remainingMs())) return;
        if (canSend() && _publishMqtt.statistics) _publishStatistics();
        if (!_waitForReliable(remainingMs())) return;
        uint32_t leftMs = remainingMs();
        _processLogQueue(leftMs > MQTT_STOP_CONFIRM_RESERVE_MS ? leftMs - MQTT_STOP_CONFIRM_RESERVE_MS : 0);
        // Its confirmation means that the broker has read the logs before it too
        if (canSend()) _publishSystemDynamic();
        bool delivered = _waitForReliable(remainingMs());
        LOG_DEBUG("Last publishes %s, %lu ms left", delivered ? "delivered" : "not confirmed", (unsigned long)remainingMs());
    }

    static void _handleConnectedState() {
        if (_reconnectRequested) {
            _reconnectRequested = false;
            LOG_INFO("Interface change - dropping MQTT session to reconnect on the new route");
            _clientMqtt.disconnect();
            return; // State machine reconnects on the next loop
        }

        // MQTT connection check is sufficient - if TCP to AWS fails, we'll detect it here
        // Use vars explicitly here so later in the logs they have the same exact values
        bool wifiOk = CustomNet::isFullyConnected();
        bool mqttConnected = _clientMqtt.online();
        bool mqttLoopOk = _clientMqtt.pump();
        _settleReliable();
        if (_clientMqtt.isInFlight()) _cloudSessionLost(_reliableName(_lastReliable));

        Collector::setOtaBusy(_isOtaBusy());
        Collector::setCloudConnected(wifiOk && mqttConnected && mqttLoopOk);
        if (!wifiOk || !mqttConnected || !mqttLoopOk) {
            LOG_DEBUG(
                "MQTT disconnected, will reconnect next loop (wifi: %d, connected: %d, loop: %d)",
                wifiOk, mqttConnected, mqttLoopOk
            );
            statistics.mqttConnectionErrors++;
            return;
        }

        _clientMqtt.dispatchInbound(_subscribeCallback); // One per pass: commands and shadow deltas have a single slot each

        // Process queues and publishing. Alarm goes first, ahead of routine logs.
        _processAlarmQueue();
        _processLogQueue(MQTT_LOG_DRAIN_BUDGET_MS);
        _checkIfPublishMeterNeeded();
        _checkIfPublishGridNeeded();
        _checkIfPublishEnergyNeeded();
        _checkIfPublishSystemDynamicNeeded();
        _checkIfPublishStatisticsNeeded();
        _checkIfPublishCrashNeeded();
        _checkPublishMqtt();
        Shadow::checkPublish(); // drain shadow deltas/local-edits/reports (MQTT task body)
        _drainPendingCommand(); // process queued IoT Command (broker RX or dev inject) off the callback
        _drainGatewayResult(); // publish a finished LAN gateway request from the task body
        _reportGatewayStatus(); // info shadow gateway status, debounced
        _serviceTunnel(); // tunnel uplink frames and terminal status, after telemetry
        _serviceCollector(); // collector parts, at most one message per second
        _checkOfflineEnergyReplay(); // last, so a backlog never delays live publishes, commands or the tunnel
#ifdef ENV_DEV
        _drainPendingJob(); // dev-injected synthetic job, same off-the-callback rule
#endif
        if (_clientMqtt.isInFlight() && !_clientMqtt.pump()) _cloudSessionLost(_reliableName(_lastReliable)); // Sent now, not on the next pass
    }

    // Utilities
    // =========

    static const char* _getMqttStateReason(int32_t state)
    {
        // Full description of the MQTT state codes
        // -4 : MQTT_CONNECTION_TIMEOUT - the server accepted the connection but did not answer
        // -3 : MQTT_CONNECTION_LOST - the network connection was broken
        // -2 : MQTT_CONNECT_FAILED - the network connection failed
        // -1 : MQTT_DISCONNECTED - the client is disconnected cleanly
        // 0 : MQTT_CONNECTED - the client is connected
        // 1 : MQTT_CONNECT_BAD_PROTOCOL - the server doesn't support the requested version of MQTT
        // 2 : MQTT_CONNECT_BAD_CLIENT_ID - the server rejected the client identifier
        // 3 : MQTT_CONNECT_UNAVAILABLE - the server was unable to accept the connection
        // 4 : MQTT_CONNECT_BAD_CREDENTIALS - the username/password were rejected
        // 5 : MQTT_CONNECT_UNAUTHORIZED - the client was not authorized to connect

        switch (state)
        {
            case -4: return "MQTT_CONNECTION_TIMEOUT";
            case -3: return "MQTT_CONNECTION_LOST";
            case -2: return "MQTT_CONNECT_FAILED";
            case -1: return "MQTT_DISCONNECTED";
            case 0: return "MQTT_CONNECTED";
            case 1: return "MQTT_CONNECT_BAD_PROTOCOL";
            case 2: return "MQTT_CONNECT_BAD_CLIENT_ID";
            case 3: return "MQTT_CONNECT_UNAVAILABLE";
            case 4: return "MQTT_CONNECT_BAD_CREDENTIALS";
            case 5: return "MQTT_CONNECT_UNAUTHORIZED";
            default: return "Unknown MQTT state";
        }
    }

    bool extractHost(const char* url, char* buffer, size_t bufferSize) {
        if (!url || !buffer || bufferSize == 0) return false;

        const char* start = strstr(url, "://");
        if (!start) return false;
        start += 3; // skip "://"

        const char* end = strchr(start, '/');
        if (!end) {
            // No slash after host, take entire remaining string
            end = url + strlen(url);
        }

        size_t length = end - start;
        if (length + 1 > bufferSize) return false; // not enough space

        snprintf(buffer, bufferSize, "%.*s", (int)length, start);
        return true;
    }

    // OTA validation functions
    // ========================

    void clearOtaPendingState() {
        Preferences prefs;
        if (!prefs.begin(PREFERENCES_NAMESPACE_MQTT, false)) {
            LOG_ERROR("Failed to clear OTA pending state");
            return;
        }
        prefs.remove(MQTT_PREFERENCES_OTA_PENDING_KEY);
        prefs.remove(MQTT_PREFERENCES_OTA_JOB_ID_KEY);
        prefs.remove(MQTT_PREFERENCES_OTA_EXPECTED_SHA256_KEY);
        prefs.end();
    }

    static bool _publishOtaStatus(const char* jobId, const char* status, const char* reason,
                                  bool withDiagnostics, uint8_t attemptsMade) {
        if (!jobId || !status || !reason) return false;

        char partialTopic[MQTT_TOPIC_BUFFER_SIZE];
        snprintf(partialTopic, sizeof(partialTopic), "jobs/%s/update", jobId);

        char fullTopic[MQTT_TOPIC_BUFFER_SIZE];
        _constructMqttTopicReservedThings(partialTopic, fullTopic, sizeof(fullTopic));

        SpiRamAllocator allocator;
        JsonDocument doc(&allocator);
        doc["status"] = status;
        doc["statusDetails"]["reason"] = reason;

        // AWS types statusDetails as a string-to-string map, so every value is
        // rendered rather than sent as a number. Only what the cloud cannot
        // already derive goes here: the target version, its checksum, the job id
        // and the device id are all known server-side and deliberately omitted.
        //
        // setDetail renders through one reused buffer and stores by copy, since a
        // bare char[] is stored by address and every key would alias the last
        // write. Same reason as the JsonString wrapping on the config structs.
        if (withDiagnostics) {
            JsonObject details = doc["statusDetails"];
            auto setDetail = [&details](const char* key, const char* format, ...) {
                char value[OTA_STATUS_DETAIL_VALUE_BUFFER_SIZE];
                va_list args;
                va_start(args, format);
                vsnprintf(value, sizeof(value), format, args);
                va_end(args);
                details[key] = JsonString(value);
            };

            // Static storage, so it can be linked rather than copied
            details["espError"] = JsonString(esp_err_to_name(_otaAttempt.error), true);

            setDetail("httpStatus", "%d", _otaAttempt.httpStatus);

            // Progress is only meaningful for a response that actually carried
            // the image; on an error response the byte counters describe the
            // error body, which would otherwise read as a completed download.
            if (_otaAttempt.httpStatus >= 200 && _otaAttempt.httpStatus < 300) {
                setDetail("progress", "%zu/%zu", _otaAttempt.bytesReceived, _otaAttempt.contentLength);
            } else {
                setDetail("progress", "n/a");
            }

            // One key rather than three: it is read as a triple anyway, and it
            // keeps the map well clear of the statusDetails pair limit. Only sampled
            // on a download failure: a post-download rejection would report 0/0/0.
            if (_otaAttempt.freeHeap != 0) {
                setDetail(
                    "heapFreeMinMax", "%lu/%lu/%lu",
                    _otaAttempt.freeHeap, _otaAttempt.minFreeHeap, _otaAttempt.maxAlloc
                );
            }

            setDetail("attempts", "%u", attemptsMade);
            setDetail("uptime", "%llu", millis64() / 1000);
            setDetail("rssi", "%d", WiFi.RSSI());
        }

        if (_publishJson(doc, fullTopic)) {
            LOG_DEBUG("Published OTA status '%s' for job %s", status, jobId);
            if (strcmp(status, "IN_PROGRESS") == 0) return true;
            if (_isJobUnderWay(jobId) && strcmp(status, "FAILED") != 0) _clearOtaStarts();
            return true;
        }
        LOG_ERROR("Failed to publish OTA status '%s' for job %s", status, jobId);
        return false;
    }

    static void _checkPendingOtaValidation() {
        Preferences prefs;
        if (!prefs.begin(PREFERENCES_NAMESPACE_MQTT, true)) {
            LOG_ERROR("Failed to open preferences for OTA validation check");
            return;
        }

        bool otaPending = prefs.getBool(MQTT_PREFERENCES_OTA_PENDING_KEY, false);
        char jobId[OTA_JOB_ID_BUFFER_SIZE];
        memset(jobId, 0, sizeof(jobId));
        prefs.getString(MQTT_PREFERENCES_OTA_JOB_ID_KEY, jobId, sizeof(jobId));
        prefs.end();

        if (!otaPending || strlen(jobId) == 0) {
            LOG_DEBUG("No pending OTA validation");
            return;
        }

        LOG_INFO("Detected pending OTA validation for job %s", jobId);
        
        // Copy job ID to global variable for validation task
        snprintf(_otaCurrentJobId, sizeof(_otaCurrentJobId), "%s", jobId);

        _otaValidationPending = true;

        // Create validation task to monitor stability
        LOG_DEBUG("Starting OTA validation task with %d bytes stack", OTA_VALIDATION_TASK_STACK_SIZE);
        
        BaseType_t result = xTaskCreate(
            _otaValidationTask,
            OTA_VALIDATION_TASK_NAME,
            OTA_VALIDATION_TASK_STACK_SIZE,
            nullptr,
            OTA_VALIDATION_TASK_PRIORITY,
            &_otaValidationTaskHandle);

        if (result != pdPASS) {
            LOG_ERROR("Failed to create OTA validation task, trying again later");
            _otaValidationTaskHandle = nullptr;
        }
    }

    // Returns false when there is no terminal status to report; the caller clears the pending state
    static bool _validateOtaUpdate(const char* &status, const char* &reason) {
        LOG_INFO("OTA validation task started - monitoring stability for %d seconds", OTA_VALIDATION_TIMEOUT / 1000);
        
        uint64_t validationStartTime = millis64();

        // Monitor for stability period. This wait is telemetry-only: the image was
        // already marked valid by initArduino() before setup(), so no bootloader
        // rollback fires on failure - a crash during this window is handled by
        // CrashMonitor's application-level rollback instead.
        // Not in an update boot, which has no time for it and may have to install the next firmware.
        while (!_updateBoot && millis64() - validationStartTime < OTA_VALIDATION_TIMEOUT) {
            char otaRemainingHuman[DURATION_FORMAT_BUFFER_SIZE];
            DurationFormat::humanizeDuration(OTA_VALIDATION_TIMEOUT + validationStartTime - millis64(), otaRemainingHuman, sizeof(otaRemainingHuman));
            LOG_DEBUG("OTA validation in progress - %s remaining", otaRemainingHuman);
            delay(OTA_VALIDATION_CHECK_INTERVAL);
        }

        // If we reached here, the firmware is stable - verify SHA256 before marking as valid
        Preferences prefs;
        if (!prefs.begin(PREFERENCES_NAMESPACE_MQTT, true)) {
            LOG_ERROR("Failed to open preferences for SHA256 validation");
            return false;
        }
        
        char expectedSha256[SHA256_HEX_BUFFER_SIZE];
        memset(expectedSha256, 0, sizeof(expectedSha256));
        prefs.getString(MQTT_PREFERENCES_OTA_EXPECTED_SHA256_KEY, expectedSha256, sizeof(expectedSha256));
        prefs.end();

        if (!RollbackLogic::isValidSha256Hex(expectedSha256)) {
            LOG_ERROR("Invalid expected SHA256 in preferences (length: %d)", strlen(expectedSha256));
            return false;
        }

        char currentSha256[SHA256_HEX_BUFFER_SIZE];
        if (!getRunningPartitionSha256(currentSha256, sizeof(currentSha256))) {
            LOG_ERROR("Failed to get current partition description");
            return false;
        }

        // Compare SHA256 hashes
        if (!RollbackLogic::sha256HexEquals(expectedSha256, currentSha256)) {
            LOG_ERROR("OTA validation failed - SHA256 mismatch (expected: %s, current: %s) - firmware rolled back", expectedSha256, currentSha256);
            status = "FAILED";
            reason = "sha256_mismatch_firmware_rollback";
            return true;
        }

        if (_updateBoot && !_otaStartCountedAtBoot) { // This firmware crashed, or had to be restarted, before its job got a final status
            LOG_ERROR("OTA validation failed - the new firmware crashed or ran out of memory");
            status = "FAILED";
            reason = "unstable_after_update";
            return true;
        }

        LOG_INFO("OTA validation successful - SHA256 verified: %s", currentSha256);
        status = "SUCCEEDED";
        reason = "validated after successful boot and stability period";
        return true;
    }

    // The job stays IN_PROGRESS on AWS until this report lands, so one lost to an MQTT
    // outage at the end of the validation window would surface as TIMED_OUT on a meter
    // already running the new firmware. Retry until published or the job has timed out
    // on AWS anyway. The task stays alive meanwhile, so the guards in
    // _handleSingleJobExecution keep the job from being re-evaluated as REJECTED
    // (already_up_to_date) and keep _otaCurrentJobId from being overwritten.
    // A reboot before it lands keeps the persisted pending state, and the next boot
    // validates and reports again. Retries wait for the MQTT task's own connection fact:
    // asking the client from this task would wait for a whole connect in progress.
    static bool _reportOtaFinalStatus(const char* status, const char* reason) {
        const uint32_t maxAttempts = OTA_FINAL_STATUS_RETRY_WINDOW / OTA_FINAL_STATUS_RETRY_INTERVAL;
        for (uint32_t attempt = 0; attempt <= maxAttempts; attempt++) {
            if (attempt == 0 || _lastConnectedState) {
                if (_publishOtaStatus(_otaCurrentJobId, status, reason)) return true;
                if (attempt == 0) LOG_WARNING("OTA status '%s' for job %s not published, retrying once MQTT is back", status, _otaCurrentJobId);
            }
            delay(OTA_FINAL_STATUS_RETRY_INTERVAL);
        }
        LOG_ERROR("Giving up on OTA status '%s' for job %s: the job has timed out on AWS", status, _otaCurrentJobId);
        return false;
    }

    static void _otaValidationTask(void* parameter) {
        const char* status = nullptr;
        const char* reason = nullptr;
        if (_validateOtaUpdate(status, reason) && _reportOtaFinalStatus(status, reason)) {
            LOG_INFO("OTA update completed and reported as %s", status);
        }
        clearOtaPendingState();
        _otaValidationPending = false;
        _otaValidationTaskHandle = nullptr;
        vTaskDelete(nullptr);
    }
}