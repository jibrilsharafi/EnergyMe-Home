// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2025 Jibril Sharafi

#include "ade7953.h"
#include "bootrecovery.h"
#include "channel_groups.h"
#include "setupcheck.h"
#include "taskprofiler.h"
#include "duration_format.h"
#include "grid_frequency.h"
#include "hardware_logic.h"
#include "mqtt.h"
#include "shadow_logic.h"
#include "voltage_events.h"

namespace Ade7953
{
    static TaskHeartbeat _meterReadingHeartbeat;
    static TaskHeartbeat _energySaveHeartbeat;
    static TaskHeartbeat _hourlyCsvHeartbeat;
    static TaskHeartbeat _gridSamplerHeartbeat;

    // Static variables
    // =========================================================
    // =========================================================
    
    // Hardware pins
    static uint8_t _ssPin;
    static uint8_t _sckPin;
    static uint8_t _misoPin;
    static uint8_t _mosiPin;
    static uint8_t _resetPin;
    static uint8_t _interruptPin;

    // Timing and measurement variables
    static uint64_t _sampleTime; // in milliseconds, requested time between linecycles readings
    static volatile float _windowHours = 0.0f; // Real length of the accumulation window, which is a whole number of half line cycles
    static float _readingWindowHours = 0.0f; // _windowHours of the window being read. Meter task only
    // Line V1 is wired to. Written at boot and under _configMutex, read lock-free (aligned 32-bit enum).
    static volatile Phase _voltagePhase = DEFAULT_VOLTAGE_PHASE;
    // NVS holds _voltagePhase. False before the boot load and after a boot that could not store the value it derived.
    // Written at boot and under _configMutex, read lock-free by isVoltagePhaseStored.
    static volatile bool _voltagePhasePersisted = false;
    // Set once at the end of the boot load. begin() can fail before it, leaving the default in _voltagePhase.
    static bool _voltagePhaseLoaded = false;
    // Set when setVoltagePhase stored and applied a change but could not take _channelDataMutex:
    // the next reading re-arms CT polarity detection, rather than the setter writing the old value back.
    static volatile bool _voltagePhaseRearmPending = false;
    // Supply without neutral: the meter's N is on the line lagging _voltagePhase. Same writers as _voltagePhase.
    static volatile bool _noNeutral = false;
    static uint8_t _currentChannel = INVALID_CHANNEL; // By default, no channel is selected (except for channel 0 which is always active)
    // Dynamic channel scheduling state (Weighted Deficit Round-Robin)
    static float _channelWeight[MAX_CHANNEL_COUNT] = {};     // Computed dynamic weight per channel
    static float _channelDeficit[MAX_CHANNEL_COUNT] = {};    // Deficit counter for scheduling
    static float _prevActivePower[MAX_CHANNEL_COUNT] = {};   // Previous power reading for variability tracking
    static float _powerVariability[MAX_CHANNEL_COUNT] = {};  // EMA of |delta power| for variability scoring
    static uint8_t _wdrrCursor = 0;                          // Round-robin tie-break cursor for argmax
    static uint64_t _lastForcedPickMillis[MAX_CHANNEL_COUNT] = {}; // Starvation watchdog throttle, apart from lastMillis (the energy base). Guarded by _meterValuesMutex (64-bit, not atomic)
    static int8_t _polarityVoteCount[MAX_CHANNEL_COUNT] = {}; // Net consistent-sign vote accumulator for CT-reversal detection (runtime only; reset on arm/decision)
    static uint16_t _polarityConductingReads[MAX_CHANNEL_COUNT] = {}; // Conducting reads since arming - bounds a sign-oscillating channel (runtime only; reset on arm/decision)
    static bool _lastConducting[MAX_CHANNEL_COUNT] = {}; // Was the channel's most recent reading conducting (pre-clamp)? Drives the CT-detection boost so a clamped reversed load/PV still gets it (meter-task only)
    static float _gridFrequency = 50.0f; // Pre-EMA fallback, updated by the raw read in the channel-0 path

    // Per-cycle grid frequency EMA (issue #157), fed from the ZXV interrupt path.
    // Written only by the meter task; read lock-free (aligned 32-bit is atomic).
    static GridFrequency::State _gridFreqEma;
    static const GridFrequency::Config _gridFreqCfg = {GRID_FREQUENCY_CONVERSION_FACTOR, VALIDATE_GRID_FREQUENCY_MIN, VALIDATE_GRID_FREQUENCY_MAX};

    // The library returns MeterLogic::NO_CHANNEL for "no channel"; the firmware
    // compares scheduler results against its own INVALID_CHANNEL macro. They must
    // hold the same value. (The library cannot reuse the name INVALID_CHANNEL: it
    // is an object-like macro here and would rewrite MeterLogic::INVALID_CHANNEL.)
    static_assert(INVALID_CHANNEL == MeterLogic::NO_CHANNEL, "INVALID_CHANNEL / MeterLogic::NO_CHANNEL value mismatch");

    // Set by the meter task when the CT-reversal detector flips the persisted reverse flag.
    // Drained by the energy save task instead of writing NVS directly from the meter task,
    // keeping the hot meter-reading path free of flash I/O latency.
    static volatile bool _pendingPolaritySave[MAX_CHANNEL_COUNT] = {};

    // Issue-registry facts (issue #145), RAM-only and monotonic within this boot.
    // Single writer is the meter task; the registry tick reads them as 32-bit loads.
    static volatile uint32_t _factEvidenceReads[MAX_CHANNEL_COUNT] = {};
    static volatile uint32_t _factClampedEvidenceReads[MAX_CHANNEL_COUNT] = {};
    static volatile uint32_t _factPolarityFlipCount[MAX_CHANNEL_COUNT] = {};

    // Voltage-to-LSB conversion factors, computed once in begin() from globalHwProfile voltage divider.
    static float _voltPerLsb = 0.0f;
    static float _voltPerLsbInstantaneous = 0.0f;

    // Failure tracking
    static uint32_t _failureCount = 0;
    static uint64_t _firstFailureTime = 0;
    static uint64_t _readingCountAtFirstFailure = 0;

    // Why failures were recorded in the current window (diagnostics only, reset with _failureCount).
    // Touched by the meter task and by SPI verify paths from other tasks, so guarded by a spinlock.
    enum class FailureCause : uint8_t {
        SPI_READ_VERIFY = 0,
        SPI_WRITE_VERIFY,
        MUTEX,
        CHANNEL_DATA,
        DELTA_MILLIS,
        INVALID_READING,
        COUNT
    };
    static constexpr uint8_t FAILURE_CHANNEL_NONE = 0xFF;
    static const char *const FAILURE_CAUSE_NAMES[static_cast<uint8_t>(FailureCause::COUNT)] = {
        "spi_read", "spi_write", "mutex", "channel_data", "delta_millis", "invalid"
    };
    static portMUX_TYPE _failureDiagMux = portMUX_INITIALIZER_UNLOCKED;
    static uint32_t _failureCauseCount[static_cast<uint8_t>(FailureCause::COUNT)] = {};
    static uint32_t _failureChannelCount[MAX_CHANNEL_COUNT] = {};

    // Critical failure tracking (for missed interrupts)
    static uint32_t _criticalFailureCount = 0;
    static uint64_t _firstCriticalFailureTime = 0;

    // ZXTO suppression window (see _handleZxtoInterrupt). 0 = never triggered.
    static uint64_t _zxtoLastTriggerMs = 0;

    // Voltage dips and swells. Meter task only
    static VoltageEvents::State _voltageEvents;
    static VoltageEvents::LogBudget _voltageEventLogs;
    static volatile uint16_t _nominalVoltage = VoltageEvents::NOMINAL_AUTOMATIC; // The meter task takes a change at the next reading
    static volatile bool _nominalVoltageLoaded = false; // begin() can fail before the load, leaving the default in _nominalVoltage

    // Operational flags
    static bool _hasConfigurationChanged = false; // Flag to track if configuration has changed (needed since we will get an interrupt for CRC change)
    static bool _hasToSkipReading = true; // Flag to skip the first reading on Channel B after a mux switch so the contaminated (transition-spanning) window is discarded
    static uint64_t _muxSwitchMillis = 0; // End of the CYCEND handling that switched the mux
    static volatile uint8_t _windowsToIgnore = 0; // Windows that may still have the length of the previous sample time

    // Synchronization primitives
    static SemaphoreHandle_t _spiMutex = NULL; // To handle single SPI operations
    static SemaphoreHandle_t _spiOperationMutex = NULL; // To handle full SPI operations (like read with verification, which is 2 SPI operations)
    static SemaphoreHandle_t _ade7953InterruptSemaphore = NULL;
    static SemaphoreHandle_t _configMutex = NULL;
    static volatile float _v1Voltage = 0.0f; // V1 RMS, never scaled by a channel's split-phase multiplier
    static SemaphoreHandle_t _meterValuesMutex = NULL;
    static SemaphoreHandle_t _channelDataMutex = NULL;
    static SemaphoreHandle_t _channelWriteMutex = NULL; // Held from the group rule check to the last write it allowed. Taken before the others

    static bool _notResponding = false; // Set once in begin(), before any reader exists

    // FreeRTOS task handles and control flags
    static TaskHandle_t _meterReadingTaskHandle = NULL;
    static bool _meterReadingTaskShouldRun = false;
    
    static TaskHandle_t _energySaveTaskHandle = NULL;
    static bool _energySaveTaskShouldRun = false;
    
    static TaskHandle_t _hourlyCsvSaveTaskHandle = NULL;
    static bool _hourlyCsvSaveTaskShouldRun = false;

    static TaskHandle_t _gridSamplerTaskHandle = NULL;
    static bool _gridSamplerTaskShouldRun = false;

    static SemaphoreHandle_t _historyClearMutex = NULL;

    // Waveform capture state and buffers
    static CaptureState _captureState = CaptureState::IDLE;
    static uint8_t _captureRequestedChannel = INVALID_CHANNEL;
    static uint8_t _captureChannel = INVALID_CHANNEL;  // The channel being actively captured
    static uint16_t _captureSampleCount = 0;
    static uint64_t _captureStartUnixMillis = 0;
    static uint64_t _captureStartMicros = 0;  // Microseconds timestamp at capture start
    static int32_t* _voltageWaveformBuffer = nullptr;
    static int32_t* _currentWaveformBuffer = nullptr;
    static uint64_t* _microsWaveformBuffer = nullptr;  // Microseconds delta from start for each sample

    // Configuration and data arrays
    static Ade7953Configuration _configuration;
    MeterValues _meterValues[MAX_CHANNEL_COUNT];
    EnergyValues _energyValues[MAX_CHANNEL_COUNT]; // Store previous energy values for energy comparisons (optimize saving to flash)
    ChannelData _channelData[MAX_CHANNEL_COUNT];
    static uint16_t _lineFrequency = DEFAULT_FALLBACK_FREQUENCY; // Line frequency (fixed 50 or 60 Hz value)

    // Private function declarations
    // =========================================================
    // =========================================================

    // Hardware initialization and control
    static void _setHardwarePins(
        uint8_t ssPin,
        uint8_t sckPin,
        uint8_t misoPin,
        uint8_t mosiPin,
        uint8_t resetPin,
        uint8_t interruptPin
    );
    static void _reset();
    // According to the datasheet, setting these registers is mandatory for optimal operation
    static void _setOptimumSettings();
    static void _setDefaultParameters();

    // System management
    static void _initializeMutexes();
    static void _cleanup();
    static bool _verifyCommunication();

    // Interrupt handling
    static void _setupInterrupts();
    static void _handleInterrupt(uint64_t linecycUnix);
    static void _attachInterruptHandler();
    static void _detachInterruptHandler();
    static void IRAM_ATTR _isrHandler();
    static void _handleZxvInterrupt();
    static void _handleCycendInterrupt(uint64_t linecycUnix);
    static void _pollWaveformSamples();
    static void _handleCrcChangeInterrupt();
    static void _handleResetInterrupt();
    static void _handleZxtoInterrupt();
    static void _handleVoltageThresholdInterrupt(VoltageEvents::Kind kind);
    static void _trackVoltageEvent();
    static void _reportVoltageEvent(const VoltageEvents::Event& event);
    static void _updateVoltageReference();

    // Task management
    static void _startMeterReadingTask();
    static void _stopMeterReadingTask();
    static void _meterReadingTask(void* parameter);

    static void _startEnergySaveTask();
    static void _stopEnergySaveTask();
    static void _energySaveTask(void* parameter);

    static void _startHourlyCsvSaveTask();
    static void _stopHourlyCsvSaveTask();
    static void _hourlyCsvSaveTask(void* parameter);

    static void _startGridSamplerTask();
    static void _stopGridSamplerTask();
    static void _gridSamplerTask(void* parameter);

    static void _historyClearTask(void* parameter);
    static void _spawnHistoryClearTask(uint8_t channelIndex);
    static void _clearAllHistoricalData();

    // Configuration management
    static void _seedConfigurationFromFactory();
    static void _setConfigurationFromPreferences();
    static void _saveConfigurationToPreferences();
    static void _applyConfiguration(const Ade7953Configuration &config); // Apply all the single register values from the configuration
    static bool _validateJsonConfiguration(const JsonDocument &jsonDocument, bool partial = false);

    // Channel data management
    static void _setChannelDataFromPreferences(uint8_t channelIndex);
    static bool _saveChannelDataToPreferences(uint8_t channelIndex);
    static void _updateChannelData(uint8_t channelIndex);
    static void _armPolarityLocked(uint8_t channelIndex, bool pending);
    static bool _validateChannelDataJson(JsonVariantConst json, bool partial);
    static bool _writeChannelFromJson(JsonVariantConst json, bool partial, bool *roleChanged);
    static uint32_t _settleChannelWrites(JsonArrayConst writes, bool partial, bool &complete);
    static bool _writeChannelsOrNone(JsonArrayConst writes, bool partial, uint32_t *roleChangedMask);
    static void _calculateLsbValues(CtSpecification &ctSpec);

    // Energy data management
    static void _setEnergyFromPreferences(uint8_t channelIndex);
    static void _saveEnergyToPreferences(uint8_t channelIndex, bool forceSave = false); // Needed for saving data anyway on first setup (energy is 0 and not saved otherwise)
    static void _clearStartMeasuring(uint8_t channelIndex); // reset back to 0 (unset) on every reset
    static void _saveHourlyEnergyToCsv(); // Not per channel so that we open the file only once
    static void _saveEnergyComplete();
    static bool _clearChannelHistoricalData(uint8_t channelIndex);

    // Meter reading and processing
    static bool _readMeterValues(uint8_t channelIndex, uint64_t linecycUnixTime);
    static bool _processChannelReading(uint8_t channelIndex, uint64_t linecycUnix);
    static void _addMeterDataToPayload(uint8_t channelIndex);

    // ADE7953 register writing functions
    static void _setLinecyc(uint32_t linecyc);
    static void _setPgaGain(int32_t pgaGain, Ade7953Channel ade7953Channel, MeasurementType measurementType);
    static void _setPhaseCalibration(int32_t phaseCalibration, Ade7953Channel ade7953Channel);
    static void _setGain(int32_t gain, Ade7953Channel ade7953Channel, MeasurementType measurementType);
    static void _setOffset(int32_t offset, Ade7953Channel ade7953Channel, MeasurementType measurementType);

    // Sample time management
    static void _updateSampleTime();
    static void _setSampleTimeFromPreferences();
    static void _saveSampleTimeToPreferences();

    // Voltage phase management
    static void _setVoltagePhaseFromPreferences();
    static bool _saveVoltagePhaseToPreferences(Phase voltagePhase, bool noNeutral);
    static void _setNominalVoltageFromPreferences();
    static bool _saveNominalVoltageToPreferences(uint16_t nominalVoltage);
    static bool _hasActiveSplitChannelLocked();
    static uint8_t _rearmPolarityOnVoltagePhaseChangeLocked();

    // ADE7953 register reading functions
    /*
    This allows you see the actual sinusoidal waveform, so both positive and 
    negative values. At full scale (so 500 mV), the value returned is 9032007d.

    @param channel The channel to read from. Either CHANNEL_A or CHANNEL_B.
    @return The actual instantaneous current in LSB.
    */
    static int32_t _readCurrentInstantaneous(Ade7953Channel ade7953Channel);
    /*
    Reads the actual instantaneous voltage. 

    This allows you 
    to see the actual sinusoidal waveform, so both positive
    and negative values. At full scale (so 500 mV), the value
    returned is 9032007d.

    @return The actual instantaneous voltage in LSB.
    */
    static int32_t _readVoltageInstantaneous();
    static int32_t _readAndResetVoltagePeak();
    /*
    Reads the current in RMS.

    This measurement is updated at 6.99 kHz and has a settling
    time of 200 ms. The value is in LSB.

    @param channel The channel to read from. Either CHANNEL_A or CHANNEL_B.
    @return The current in RMS in LSB.
    */
    static int32_t _readCurrentRms(Ade7953Channel ade7953Channel);
    static bool _isFailedRead(int32_t value);
    /*
    Reads the voltage in RMS.

    This measurement is updated at 6.99 kHz and has a settling
    time of 200 ms. The value is in LSB.

    @return The voltage in RMS in LSB.
    */
    static int32_t _readVoltageRms();
    static int32_t _readActiveEnergy(Ade7953Channel ade7953Channel);
    static int32_t _readReactiveEnergy(Ade7953Channel ade7953Channel);
    static int32_t _readApparentEnergy(Ade7953Channel ade7953Channel);
    static int32_t _readPeriod();
    static float _readGridFrequency();

    // Verification and validation functions
    static void _recordFailure(FailureCause cause, uint8_t channelIndex = FAILURE_CHANNEL_NONE);
    static void _resetFailureWindow();
    static void _checkForTooManyFailures();
    static void _recordCriticalFailure();
    static void _checkForTooManyCriticalFailures();
    static bool _verifyLastSpiCommunication(uint16_t expectedAddress, uint8_t expectedBits, int32_t expectedData, bool signedData, bool wasWrite);
    static bool _validateVoltage(float newValue);
    static bool _validateCurrent(float newValue);
    static bool _validatePower(float newValue);
    static bool _validatePowerFactor(float newValue);
    static bool _validateGridFrequency(float newValue);

    // Utility functions
    static void _recalculateWeights();
    static void _updateVariability(uint8_t channelIndex, float newActivePower);
    static uint8_t _findNextActiveChannel(uint8_t currentChannel);
    // Returns the string name of the IRQSTATA bit, or UNKNOWN if the bit is not recognized.
    static const char *_irqstataBitName(uint32_t bit);
    void _printMeterValues(uint8_t channelIndex);


    // Public API functions
    // =========================================================
    // =========================================================

    // Core lifecycle management
    // =========================

    // A recovery boot leaves the meter passive: nothing was loaded from NVS, so a
    // write would persist defaults over the user's configuration, channels or energy
    // The sign vote of load and PV channels waits while the setup phase check runs on a
    // three-phase install (SetupCheck::holdPolarityFlips)
    static bool _polarityHeld(ChannelRole role) {
        return SetupCheck::holdPolarityFlips() && (role == CHANNEL_ROLE_LOAD || role == CHANNEL_ROLE_PV);
    }

    static bool _refusedWhilePassive() {
        if (!BootRecovery::meterPassive()) return false;
        LOG_WARNING("Recovery boot: meter is passive, change refused");
        return true;
    }

    bool begin(
        uint8_t ssPin,
        uint8_t sckPin,
        uint8_t misoPin,
        uint8_t mosiPin,
        uint8_t resetPin,
        uint8_t interruptPin
    ) {
        LOG_DEBUG("Initializing Ade7953");

        _initializeMutexes();
        LOG_DEBUG("Initialized SPI mutexes");

        // Allocate PSRAM buffers for waveform capture
        _voltageWaveformBuffer = (int32_t*)ps_malloc(WAVEFORM_BUFFER_SIZE * sizeof(int32_t));
        _currentWaveformBuffer = (int32_t*)ps_malloc(WAVEFORM_BUFFER_SIZE * sizeof(int32_t));
        _microsWaveformBuffer = (uint64_t*)ps_malloc(WAVEFORM_BUFFER_SIZE * sizeof(uint64_t));

        if (!_voltageWaveformBuffer || !_currentWaveformBuffer || !_microsWaveformBuffer) {
            LOG_ERROR("Failed to allocate waveform buffers from PSRAM");
            _captureState = CaptureState::ERROR;
            // Continue initialization - waveform capture just won't be available
        } else {
            LOG_DEBUG("Allocated waveform buffers in PSRAM (%u samples)", WAVEFORM_BUFFER_SIZE);
        }
      
        _setHardwarePins(ssPin, sckPin, misoPin, mosiPin, resetPin, interruptPin);
        LOG_DEBUG("Successfully set up hardware pins");

        // Compute voltage-per-LSB from the hardware profile's voltage divider values.
        // ratio = R2 / (R1 + R2), the fraction of the mains voltage seen by the ADE7953 input.
        const float ratio = globalHwProfile->voltageDividerR2 / (globalHwProfile->voltageDividerR1 + globalHwProfile->voltageDividerR2);
        _voltPerLsb             = (MAXIMUM_ADC_CHANNEL_INPUT / 1.41421356f) / ratio / static_cast<float>(FULL_SCALE_LSB_FOR_RMS_VALUES);
        _voltPerLsbInstantaneous = MAXIMUM_ADC_CHANNEL_INPUT / ratio / static_cast<float>(FULL_SCALE_LSB_FOR_INSTANTANEOUS_VALUES);

        // Same state as a meter that does not answer, which the rest of the firmware
        // already tolerates: mutexes and buffers exist, no SPI, interrupts or tasks
        if (BootRecovery::meterPassive()) {
            LOG_WARNING("Recovery boot: meter left passive");
            return false;
        }

        if (!_verifyCommunication()) {
            LOG_ERROR("Failed to communicate with ADE7953");
            _notResponding = true;
            return false;
        }
        LOG_DEBUG("Communication with ADE7953 verified");
                
        _setOptimumSettings();
        LOG_DEBUG("Set optimum settings");
        
        _setDefaultParameters();
        LOG_DEBUG("Set default parameters");

        _seedConfigurationFromFactory();
        _setConfigurationFromPreferences();
        LOG_DEBUG("Done setting configuration from Preferences");

        _setSampleTimeFromPreferences();
        LOG_DEBUG("Done setting sample time from Preferences");

        for (uint8_t i = 0; i < globalHwProfile->totalChannelCount; i++) {
            _setChannelDataFromPreferences(i);
        }
        LOG_DEBUG("Done setting channel data from Preferences");

        // After the channels, before the meter task
        _setVoltagePhaseFromPreferences();
        _setNominalVoltageFromPreferences();

        for (uint8_t i = 0; i < globalHwProfile->totalChannelCount; i++) {
            _setEnergyFromPreferences(i);
        }
        LOG_DEBUG("Done setting energy from Preferences");

        _setupInterrupts();
        LOG_DEBUG("Set up interrupts");

        _startMeterReadingTask();
        LOG_DEBUG("Meter reading task started");

        _startEnergySaveTask();
        LOG_DEBUG("Energy save task started");

        _startHourlyCsvSaveTask();
        LOG_DEBUG("Hourly CSV save task started");

        _startGridSamplerTask();
        LOG_DEBUG("Grid sampler task started");

        return true;
    }

    bool isNotResponding() { return _notResponding; }

    void stop() {
        LOG_DEBUG("Stopping ADE7953...");
        
        // Clean up resources (where the data will also be saved)
        _cleanup();

        // Mutexes are kept: Modbus, MQTT and web handlers can still be inside getters while the
        // restart sequence runs, and deleting a mutex in use trips a FreeRTOS assert. A reboot follows.
        
        LOG_DEBUG("ADE7953 stopped successfully");
    }

    // Register operations
    // ===================

    int32_t readRegister(uint16_t registerAddress, uint8_t nBits, bool signedData, bool isVerificationRequired) {
        // Ensure the bits are valid (must be 8, 16, 24, or 32 bits)
        if (nBits != BIT_8 && nBits != BIT_16 && nBits != BIT_24 && nBits != BIT_32) {
            LOG_ERROR(
                "Invalid number of bits (%u) for register read operation on register %ld (0x%04lX)",
                nBits, registerAddress, registerAddress
            );
            return INVALID_SPI_READ_WRITE; // Return an invalid value
        }

        // If we need to verify, ensure we are able to take the full SPI operation mutex
        if (isVerificationRequired) {
            if (!acquireMutex(&_spiOperationMutex, ADE7953_SPI_OPERATION_MUTEX_TIMEOUT_MS)) {
                LOG_ERROR("Failed to acquire SPI operation mutex for read operation on register %ld (0x%04lX)", registerAddress, registerAddress);
                return INVALID_SPI_READ_WRITE;
            }
        }

        // Acquire direct SPI mutex
        if (!acquireMutex(&_spiMutex, ADE7953_SPI_MUTEX_TIMEOUT_MS)) {
            LOG_ERROR("Failed to acquire SPI mutex for read operation on register %ld (0x%04lX)", registerAddress, registerAddress);
            if (isVerificationRequired) releaseMutex(&_spiOperationMutex);
            return INVALID_SPI_READ_WRITE;
        }

        // Signal the start of the SPI operation
        digitalWrite(_ssPin, LOW);

        // Send the register address (two 8-bit transfers) and read command
        // Note: The register address is sent in big-endian format (MSB first)
        SPI.transfer((uint8_t)(registerAddress >> 8));
        SPI.transfer((uint8_t)(registerAddress & 0xFF));
        SPI.transfer((uint8_t)(READ_TRANSFER));

        // Create the array of bytes to read (one element per each 8 bits)
        uint8_t response[nBits / 8];
        for (uint8_t i = 0; i < nBits / 8; i++) {
            response[i] = SPI.transfer((uint8_t)(READ_TRANSFER)); // Read the data byte by byte
        }

        // Signal the end of the SPI operation
        digitalWrite(_ssPin, HIGH);

        releaseMutex(&_spiMutex); // Leave as soon as possible since no more direct SPI operations are needed

        // Compose the raw response from the byte array
        uint32_t rawResponse = 0;
        for (uint8_t i = 0; i < nBits / 8; i++) {
            rawResponse = (rawResponse << 8) | response[i];
        }

        int32_t longResponse = signedData ? MeterLogic::signExtendRegister(rawResponse, nBits) : (int32_t)rawResponse;

        // Verify the data if required by reading the dedicated ADE7953 register
        if (isVerificationRequired) {
            if (!_verifyLastSpiCommunication(registerAddress, nBits, longResponse, signedData, false)) {
                LOG_DEBUG("Failed to verify last read communication for register %lu (0x%04lX). Value was %ld (0x%04lX)", registerAddress, registerAddress, longResponse, longResponse);
                _recordFailure(FailureCause::SPI_READ_VERIFY);
                longResponse = INVALID_SPI_READ_WRITE; // Return an invalid value if verification fails
            }
            releaseMutex(&_spiOperationMutex);
        }

        LOG_VERBOSE(
            "Read successfully %ld from register %lu with %u bits",
            longResponse,
            registerAddress,
            nBits
        );
        return longResponse;
    }

    void writeRegister(uint16_t registerAddress, uint8_t nBits, int32_t data, bool isVerificationRequired) {
        // Ensure the bits are valid (must be 8, 16, 24, or 32 bits)
        if (nBits != BIT_8 && nBits != BIT_16 && nBits != BIT_24 && nBits != BIT_32) {
            LOG_ERROR(
                "Invalid number of bits (%u) for register write operation on register %ld (0x%04lX)",
                nBits, registerAddress, registerAddress
            );
            return; // Return an invalid value
        }

        // If we need to verify, ensure we are able to take the full SPI operation mutex
        if (isVerificationRequired) {
            if (!acquireMutex(&_spiOperationMutex, ADE7953_SPI_OPERATION_MUTEX_TIMEOUT_MS)) {
                LOG_ERROR("Failed to acquire SPI operation mutex for read operation on register %ld (0x%04lX)", registerAddress, registerAddress);
                return;
            }
        }

        // Acquire direct SPI mutex
        if (!acquireMutex(&_spiMutex, ADE7953_SPI_MUTEX_TIMEOUT_MS)) {
            LOG_ERROR("Failed to acquire SPI mutex for write operation on register %ld (0x%04lX)", registerAddress, registerAddress);
            if (isVerificationRequired) releaseMutex(&_spiOperationMutex);
            return;
        }

        // Signal the start of the SPI operation
        digitalWrite(_ssPin, LOW);

        // Send the register address (two 8-bit transfers) and write command
        // Note: The register address is sent in big-endian format (MSB first)
        SPI.transfer((uint8_t)(registerAddress >> 8));
        SPI.transfer((uint8_t)(registerAddress & 0xFF));
        SPI.transfer((uint8_t)(WRITE_TRANSFER));

        // Send the data to write, depending on the number of bits
        // Note: The data is sent in big-endian format (MSB first)
        if (nBits == BIT_32) {
            SPI.transfer((uint8_t)((data >> 24) &  0xFF));
            SPI.transfer((uint8_t)((data >> 16) & 0xFF));
            SPI.transfer((uint8_t)((data >> 8) & 0xFF));
            SPI.transfer((uint8_t)(data & 0xFF));
        } else if (nBits == BIT_24) {
            SPI.transfer((uint8_t)((data >> 16) & 0xFF));
            SPI.transfer((uint8_t)((data >> 8) & 0xFF));
            SPI.transfer((uint8_t)(data & 0xFF));
        } else if (nBits == BIT_16) {
            SPI.transfer((uint8_t)((data >> 8) & 0xFF));
            SPI.transfer((uint8_t)(data & 0xFF));
        } else if (nBits == BIT_8) {
            SPI.transfer((uint8_t)(data & 0xFF));
        } else {
            LOG_ERROR("Invalid number of bits (%u) for register write operation on register %ld (0x%04lX)", nBits, registerAddress, registerAddress);
            digitalWrite(_ssPin, HIGH); // Ensure we release the SS pin
            releaseMutex(&_spiMutex);
            if (isVerificationRequired) releaseMutex(&_spiOperationMutex);
            return; // Return without writing
        }

        // Signal the end of the SPI operation
        digitalWrite(_ssPin, HIGH);

        releaseMutex(&_spiMutex);

        // Verify the data if required by reading the dedicated ADE7953 register
        if (isVerificationRequired) {
            if (!_verifyLastSpiCommunication(registerAddress, nBits, data, false, true)) {
                LOG_WARNING("Failed to verify last write communication for register %ld", registerAddress);
                _recordFailure(FailureCause::SPI_WRITE_VERIFY);
            }
            releaseMutex(&_spiOperationMutex);
        }

        // When writing a register, we inherently change the configuration and thus trigger a CRC change interrupt
        _hasConfigurationChanged = true;

        LOG_DEBUG(
            "Written successfully %ld (0x%04lX) to register %lu (0x%04lX) with %u bits",
            data, data,
            registerAddress, registerAddress,
            nBits
        );
    }

    // Configuration management
    // ========================

    void getConfiguration(Ade7953Configuration &config) {
        config = _configuration;
    }

    bool setConfiguration(const Ade7953Configuration &config) {
        if (_refusedWhilePassive()) return false;
        if (!acquireMutex(&_configMutex, CONFIG_MUTEX_TIMEOUT_MS)) {
            LOG_ERROR("Failed to acquire config mutex for setConfiguration");
            return false;
        }

        _configuration = config;
        _applyConfiguration(_configuration);
        
        _saveConfigurationToPreferences();
        
        releaseMutex(&_configMutex);

        LOG_DEBUG("Configuration set successfully");
        return true;
    }

    void resetConfiguration() {
        if (_refusedWhilePassive()) return;
        LOG_DEBUG("Resetting ADE7953 configuration to defaults...");

        Ade7953Configuration defaultConfig;
        setConfiguration(defaultConfig);
    }

    // Configuration management - JSON operations
    // ==========================================

    void getConfigurationAsJson(JsonDocument &jsonDocument) {
        configurationToJson(_configuration, jsonDocument);
    }

    bool setConfigurationFromJson(const JsonDocument &jsonDocument, bool partial)
    {
        if (_refusedWhilePassive()) return false;
        Ade7953Configuration config;
        config = _configuration; // Start with current configuration
        if (!configurationFromJson(jsonDocument, config, partial)) {
            LOG_ERROR("Failed to set configuration from JSON");
            return false;
        }

        return setConfiguration(config);
    }

    void configurationToJson(const Ade7953Configuration &config, JsonDocument &jsonDocument)
    {
        jsonDocument["aVGain"] = config.aVGain;
        jsonDocument["aIGain"] = config.aIGain;
        jsonDocument["bIGain"] = config.bIGain;
        jsonDocument["aIRmsOs"] = config.aIRmsOs;
        jsonDocument["bIRmsOs"] = config.bIRmsOs;
        jsonDocument["aWGain"] = config.aWGain;
        jsonDocument["bWGain"] = config.bWGain;
        jsonDocument["aWattOs"] = config.aWattOs;
        jsonDocument["bWattOs"] = config.bWattOs;
        jsonDocument["aVarGain"] = config.aVarGain;
        jsonDocument["bVarGain"] = config.bVarGain;
        jsonDocument["aVarOs"] = config.aVarOs;
        jsonDocument["bVarOs"] = config.bVarOs;
        jsonDocument["aVaGain"] = config.aVaGain;
        jsonDocument["bVaGain"] = config.bVaGain;
        jsonDocument["aVaOs"] = config.aVaOs;
        jsonDocument["bVaOs"] = config.bVaOs;
        jsonDocument["phCalA"] = config.phCalA;
        jsonDocument["phCalB"] = config.phCalB;

        LOG_DEBUG("Successfully converted configuration to JSON");
    }

    bool configurationFromJson(const JsonDocument &jsonDocument, Ade7953Configuration &config, bool partial)
    {
        if (!_validateJsonConfiguration(jsonDocument, partial))
        {
            LOG_WARNING("Invalid JSON configuration");
            return false;
        }

        if (partial) {
            // Update only fields that are present in JSON
            if (jsonDocument["aVGain"].is<int32_t>()) config.aVGain = jsonDocument["aVGain"].as<int32_t>();
            if (jsonDocument["aIGain"].is<int32_t>()) config.aIGain = jsonDocument["aIGain"].as<int32_t>();
            if (jsonDocument["bIGain"].is<int32_t>()) config.bIGain = jsonDocument["bIGain"].as<int32_t>();
            if (jsonDocument["aIRmsOs"].is<int32_t>()) config.aIRmsOs = jsonDocument["aIRmsOs"].as<int32_t>();
            if (jsonDocument["bIRmsOs"].is<int32_t>()) config.bIRmsOs = jsonDocument["bIRmsOs"].as<int32_t>();
            if (jsonDocument["aWGain"].is<int32_t>()) config.aWGain = jsonDocument["aWGain"].as<int32_t>();
            if (jsonDocument["bWGain"].is<int32_t>()) config.bWGain = jsonDocument["bWGain"].as<int32_t>();
            if (jsonDocument["aWattOs"].is<int32_t>()) config.aWattOs = jsonDocument["aWattOs"].as<int32_t>();
            if (jsonDocument["bWattOs"].is<int32_t>()) config.bWattOs = jsonDocument["bWattOs"].as<int32_t>();
            if (jsonDocument["aVarGain"].is<int32_t>()) config.aVarGain = jsonDocument["aVarGain"].as<int32_t>();
            if (jsonDocument["bVarGain"].is<int32_t>()) config.bVarGain = jsonDocument["bVarGain"].as<int32_t>();
            if (jsonDocument["aVarOs"].is<int32_t>()) config.aVarOs = jsonDocument["aVarOs"].as<int32_t>();
            if (jsonDocument["bVarOs"].is<int32_t>()) config.bVarOs = jsonDocument["bVarOs"].as<int32_t>();
            if (jsonDocument["aVaGain"].is<int32_t>()) config.aVaGain = jsonDocument["aVaGain"].as<int32_t>();
            if (jsonDocument["bVaGain"].is<int32_t>()) config.bVaGain = jsonDocument["bVaGain"].as<int32_t>();
            if (jsonDocument["aVaOs"].is<int32_t>()) config.aVaOs = jsonDocument["aVaOs"].as<int32_t>();
            if (jsonDocument["bVaOs"].is<int32_t>()) config.bVaOs = jsonDocument["bVaOs"].as<int32_t>();
            if (jsonDocument["phCalA"].is<int32_t>()) config.phCalA = jsonDocument["phCalA"].as<int32_t>();
            if (jsonDocument["phCalB"].is<int32_t>()) config.phCalB = jsonDocument["phCalB"].as<int32_t>();
        } else {
            // Full update - set all fields
            config.aVGain = jsonDocument["aVGain"].as<int32_t>();
            config.aIGain = jsonDocument["aIGain"].as<int32_t>();
            config.bIGain = jsonDocument["bIGain"].as<int32_t>();
            config.aIRmsOs = jsonDocument["aIRmsOs"].as<int32_t>();
            config.bIRmsOs = jsonDocument["bIRmsOs"].as<int32_t>();
            config.aWGain = jsonDocument["aWGain"].as<int32_t>();
            config.bWGain = jsonDocument["bWGain"].as<int32_t>();
            config.aWattOs = jsonDocument["aWattOs"].as<int32_t>();
            config.bWattOs = jsonDocument["bWattOs"].as<int32_t>();
            config.aVarGain = jsonDocument["aVarGain"].as<int32_t>();
            config.bVarGain = jsonDocument["bVarGain"].as<int32_t>();
            config.aVarOs = jsonDocument["aVarOs"].as<int32_t>();
            config.bVarOs = jsonDocument["bVarOs"].as<int32_t>();
            config.aVaGain = jsonDocument["aVaGain"].as<int32_t>();
            config.bVaGain = jsonDocument["bVaGain"].as<int32_t>();
            config.aVaOs = jsonDocument["aVaOs"].as<int32_t>();
            config.bVaOs = jsonDocument["bVaOs"].as<int32_t>();
            config.phCalA = jsonDocument["phCalA"].as<int32_t>();
            config.phCalB = jsonDocument["phCalB"].as<int32_t>();
        }

        LOG_DEBUG("Successfully converted JSON to configuration%s", partial ? " (partial)" : "");
        return true;
    }

    // Sample time management
    // ======================

    uint64_t getSampleTime() { 
        return _sampleTime; 
    }

    bool setSampleTime(uint64_t sampleTime) {
        if (_refusedWhilePassive()) return false;
        if (sampleTime < MINIMUM_SAMPLE_TIME) {
            LOG_WARNING("Sample time %llu is below minimum %llu", sampleTime, MINIMUM_SAMPLE_TIME);
            return false;
        }
        if (sampleTime > MAXIMUM_SAMPLE_TIME) {
            LOG_WARNING("Sample time %llu is above maximum %llu", sampleTime, MAXIMUM_SAMPLE_TIME);
            return false;
        }

        // REST and shadow can call this together: two changes must not mix their LINECYC, _windowHours and NVS writes
        if (!acquireMutex(&_configMutex, CONFIG_MUTEX_TIMEOUT_MS)) {
            LOG_ERROR("Failed to acquire config mutex for setSampleTime");
            return false;
        }

        // The chip ends the running window with the old length, and one more may end before LINECYC is written.
        // Must be set before _windowHours changes, see _handleCycendInterrupt.
        _windowsToIgnore = 2;
        _sampleTime = sampleTime;
        _updateSampleTime();
        _saveSampleTimeToPreferences();
        releaseMutex(&_configMutex);

        return true;
    }

    // Voltage phase management
    // ========================

    Phase getVoltagePhase() {
        return _voltagePhase;
    }

    bool getNoNeutral() {
        return _noNeutral;
    }

    bool isVoltagePhaseStored() {
        return _voltagePhasePersisted;
    }

    bool setVoltagePhase(Phase voltagePhase, bool noNeutral) {
        if (_refusedWhilePassive()) return false;
        if (!PhaseUtils::isValidVoltagePhase(voltagePhase)) {
            LOG_WARNING("Invalid voltage phase %lu (valid: 1-3)", static_cast<unsigned long>(voltagePhase));
            return false;
        }
        // A write before the boot load would replace the stored value from the default
        if (!_voltagePhaseLoaded) {
            LOG_WARNING("Voltage phase not loaded yet (meter not initialized), refusing %u", static_cast<unsigned>(voltagePhase));
            return false;
        }

        // Serializes the REST handler and the shadow apply, so two writes can never
        // persist in one order and apply in the other.
        if (!acquireMutex(&_configMutex, CONFIG_MUTEX_TIMEOUT_MS)) {
            LOG_ERROR("Failed to acquire config mutex for setVoltagePhase");
            return false;
        }

        const Phase oldVoltagePhase = _voltagePhase;
        const bool oldNoNeutral = _noNeutral;
        if (voltagePhase == oldVoltagePhase && noNeutral == oldNoNeutral) {
            // Same rotation, so nothing to re-arm. Store it only if the boot could not.
            const bool stored = _voltagePhasePersisted || _saveVoltagePhaseToPreferences(voltagePhase, noNeutral);
            releaseMutex(&_configMutex);
            LOG_DEBUG("Voltage phase already %u", static_cast<unsigned>(voltagePhase));
            return stored;
        }

        // A split-phase 240 V channel has no place on a supply without neutral
        if (noNeutral && !oldNoNeutral) {
            bool split = true;
            if (acquireMutex(&_channelDataMutex)) {
                split = _hasActiveSplitChannelLocked();
                releaseMutex(&_channelDataMutex);
            }
            if (split) {
                releaseMutex(&_configMutex);
                LOG_WARNING("Supply without neutral refused: a channel is split-phase 240 V (or the channels could not be read)");
                return false;
            }
        }

        // Persist before applying: a failed write leaves NVS and RAM both on the old value
        if (!_saveVoltagePhaseToPreferences(voltagePhase, noNeutral)) {
            _saveVoltagePhaseToPreferences(oldVoltagePhase, oldNoNeutral); // one of the two keys may have been written
            releaseMutex(&_configMutex);
            return false;
        }
        _voltagePhase = voltagePhase;
        _noNeutral = noNeutral;

        uint8_t rearmed = 0;
        bool deferred = false;
        if (acquireMutex(&_channelDataMutex)) {
            rearmed = _rearmPolarityOnVoltagePhaseChangeLocked();
            _voltagePhaseRearmPending = false;
            releaseMutex(&_channelDataMutex);
        } else {
            _voltagePhaseRearmPending = true;
            deferred = true;
        }
        releaseMutex(&_configMutex);
        SetupCheck::onConfigWrite(0xFF);

        if (deferred) {
            LOG_ERROR("Voltage phase %u applied, CT polarity re-arm deferred to the next reading", static_cast<unsigned>(voltagePhase));
        } else {
            LOG_INFO(
                "Voltage phase changed from %u to %u (no neutral %d to %d), CT polarity detection re-armed on %u channels",
                static_cast<unsigned>(oldVoltagePhase), static_cast<unsigned>(voltagePhase),
                oldNoNeutral, noNeutral, static_cast<unsigned>(rearmed)
            );
        }
        return true;
    }

    // Nominal voltage management
    // ==========================

    uint16_t getNominalVoltage() {
        return _nominalVoltage;
    }

    bool isNominalVoltageLoaded() {
        return _nominalVoltageLoaded;
    }

    uint16_t getNominalVoltageInUse() {
        return VoltageEvents::nominalInUse(_voltageEvents, _v1Voltage, _nominalVoltage);
    }

    bool setNominalVoltage(uint16_t nominalVoltage) {
        if (_refusedWhilePassive()) return false;
        if (!VoltageEvents::isValidNominal(nominalVoltage)) {
            LOG_WARNING("Invalid nominal voltage %u V (valid: 0 for automatic, or %u-%u)", nominalVoltage, VoltageEvents::NOMINAL_MIN, VoltageEvents::NOMINAL_MAX);
            return false;
        }
        if (!acquireMutex(&_configMutex, CONFIG_MUTEX_TIMEOUT_MS)) {
            LOG_ERROR("Failed to acquire config mutex for setNominalVoltage");
            return false;
        }
        const uint16_t oldNominalVoltage = _nominalVoltage;
        const bool stored = _saveNominalVoltageToPreferences(nominalVoltage);
        if (stored) {
            _nominalVoltage = nominalVoltage;
            _nominalVoltageLoaded = true;
        }
        releaseMutex(&_configMutex);

        if (stored && nominalVoltage != oldNominalVoltage) {
            LOG_INFO("Nominal voltage changed from %u to %u V (0 is automatic)", oldNominalVoltage, nominalVoltage);
        }
        return stored;
    }

    // Channel data management
    // =======================

    bool isChannelActive(uint8_t channelIndex) {
        if (channelIndex == INVALID_CHANNEL) return false; // Invalid (and expected to be) channel, thus no logs

        if (!isChannelValid(channelIndex)) {
            LOG_WARNING("Channel index out of bounds: %lu", channelIndex);
            return false;
        }

        return _channelData[channelIndex].active;
    }

    bool hasChannelValidMeasurements(uint8_t channelIndex) {
        if (!isChannelValid(channelIndex)) {
            LOG_WARNING("Channel index out of bounds: %lu", channelIndex);
            return false;
        }

        return CustomTime::isUnixTimeValid(_meterValues[channelIndex].lastUnixTimeMilliseconds);
    }

    void getChannelLabel(uint8_t channelIndex, char* buffer, size_t bufferSize) {
        if (!isChannelValid(channelIndex)) {
            LOG_WARNING("Channel index out of bounds: %lu", channelIndex);
            return;
        }

        ChannelData channelData(channelIndex);
        getChannelData(channelData, channelIndex);

        snprintf(buffer, bufferSize, "%s", channelData.label); // Fallback is the default constructor value if getChannelData failed
    }

    bool getChannelData(ChannelData &channelData, uint8_t channelIndex) {
        if (!isChannelValid(channelIndex)) {
            LOG_WARNING("Channel index out of bounds: %lu", channelIndex);
            return false;
        }

        if (!acquireMutex(&_channelDataMutex)) {
            LOG_ERROR("Failed to acquire mutex for channel data");
            return false;
        }

        channelData = _channelData[channelIndex];
        releaseMutex(&_channelDataMutex);
        return true;
    }

    bool setChannelData(const ChannelData &channelData, uint8_t channelIndex, bool* roleChanged, bool armTransients) {
        if (_refusedWhilePassive()) return false;
        if (!isChannelValid(channelIndex)) {
            LOG_WARNING("Channel index out of bounds: %lu", channelIndex);
            return false;
        }

        // Snapshot old role, active state, reverse flag and phase before applying new data
        ChannelRole oldRole = _channelData[channelIndex].role;
        bool wasInactive = !_channelData[channelIndex].active;
        bool oldReverse = _channelData[channelIndex].reverse;
        Phase oldPhase = _channelData[channelIndex].phase;
        bool oldLineCurrent = _channelData[channelIndex].lineCurrent;

        // Baseline lastMillis on inactive->active BEFORE the channel can be scheduled:
        // otherwise its first read integrates P over the whole inactive span from the
        // stale pre-deactivation stamp. It also gives the watchdog a zero point for a
        // channel whose first read fails.
        // Done ahead of _channelDataMutex since the two mutexes are never held together;
        // a baseline left behind by a write that then fails is harmless (still inactive).
        if (channelIndex > 0 && wasInactive && channelData.active) {
            if (!acquireMutex(&_meterValuesMutex)) {
                LOG_ERROR("Failed to acquire mutex for meter values");
                return false;
            }
            _meterValues[channelIndex].lastMillis = millis64();
            releaseMutex(&_meterValuesMutex);
        }

        if (!acquireMutex(&_channelDataMutex)) {
            LOG_ERROR("Failed to acquire mutex for channel data");
            return false;
        }

        // Protect channel 0 from being disabled
        if (channelIndex == 0 && !channelData.active) {
            LOG_WARNING("Attempt to disable channel 0 blocked - channel 0 must remain active");
            _channelData[channelIndex].active = true;
        } else {
            _channelData[channelIndex] = channelData;
        }

        // Arm transient flags on inactive->active transition. Polarity check runs for
        // every channel (including channel 0); the priority slot is meaningful only
        // for mux-routed channels (channel 0 bypasses the rotation entirely). Already
        // under _channelDataMutex - meter task / scheduler take the same mutex when
        // reading or clearing these flags.
        // armTransients=false suppresses arming for boot-time restore from NVS, where
        // the apparent inactive->active edge is just the default-constructed array
        // being filled in (not a real config change). Without this guard, every boot
        // re-runs the auto-polarity detection and can oscillate the persisted reverse
        // flag on channels that genuinely read negative at idle.
        if (armTransients) {
            bool reverseChanged = (oldReverse != _channelData[channelIndex].reverse);
            bool activated = (wasInactive && _channelData[channelIndex].active);
            bool roleChangedActive = (!wasInactive && _channelData[channelIndex].active && oldRole != _channelData[channelIndex].role);
            // A line current flag moves the rotation like a phase does (on a supply without neutral)
            bool phaseChangedActive = (!wasInactive && _channelData[channelIndex].active &&
                                       (oldPhase != _channelData[channelIndex].phase ||
                                        (_noNeutral && oldLineCurrent != _channelData[channelIndex].lineCurrent)));

            if (reverseChanged) {
                // A manual reverse change is the trusted value: disarm CT-reversal
                // detection so it can never override the user's explicit choice, and
                // (issue #149) read once now so the corrected sign lands immediately
                // instead of up to 15 s away on a heavily loaded scheduler.
                _armPolarityLocked(channelIndex, false);
            } else if (activated || roleChangedActive || phaseChangedActive) {
                // Fresh activation / role / phase change with no explicit polarity
                // choice: arm auto-detection from a clean vote count. The sign
                // convention can legitimately differ between roles, so a role change
                // re-validates. A phase change invalidates the detector's premise
                // outright (the sign of active power is only meaningful if the phase
                // is right), and re-arming also self-heals the stale case where a
                // wrong phase made a correctly-wired CT read steady-negative and the
                // detector flipped reverse: once the user fixes the phase, the next
                // votes flip it back within seconds (issue #174).
                _armPolarityLocked(channelIndex, true);
            }
        }

        _recalculateWeights();

        const ChannelRole newRole = _channelData[channelIndex].role; // not the requested one: a blocked write changes nothing
        releaseMutex(&_channelDataMutex);

        _updateChannelData(channelIndex);
        _saveChannelDataToPreferences(channelIndex);
        if (!globalCommunityMode) Mqtt::requestChannelPublish();
        SetupCheck::onConfigWrite(channelIndex);

        // Detect role change
        bool detected = (oldRole != newRole);
        if (detected) {
            LOG_DEBUG("Channel %u role changed: %s -> %s",
                     channelIndex, channelRoleToString(oldRole), channelRoleToString(newRole));
        }
        if (roleChanged) *roleChanged = detected;

        LOG_DEBUG("Successfully set channel data for channel %lu", channelIndex);
        return true;
    }

    bool applyLineConfiguration(const uint8_t channelIndices[3], const Phase phases[3], const bool reverses[3]) {
        if (_refusedWhilePassive()) return false;
        for (int i = 0; i < 3; i++) {
            if (!isChannelValid(channelIndices[i]) || !PhaseUtils::isValidVoltagePhase(phases[i])) return false;
        }
        // Lock order as setVoltagePhase: config, then channel data. All three channels change
        // in one step, so no intermediate configuration is ever read or persisted.
        if (!acquireMutex(&_configMutex)) {
            LOG_ERROR("Failed to acquire config mutex for a line apply");
            return false;
        }
        if (!acquireMutex(&_channelDataMutex)) {
            releaseMutex(&_configMutex);
            LOG_ERROR("Failed to acquire channel data mutex for a line apply");
            return false;
        }
        ChannelData old[3];
        for (int i = 0; i < 3; i++) old[i] = _channelData[channelIndices[i]];
        for (int i = 0; i < 3; i++) {
            ChannelData &c = _channelData[channelIndices[i]];
            // A generated label (<group> L<phase>) follows the new phase; any other label is kept.
            char generated[NAME_BUFFER_SIZE];
            snprintf(generated, sizeof(generated), "%s L%u", c.groupLabel, static_cast<unsigned>(c.phase));
            if (strcmp(c.label, generated) == 0 && c.phase != phases[i]) {
                snprintf(c.label, sizeof(c.label), "%s L%u", c.groupLabel, static_cast<unsigned>(phases[i]));
            }
            const bool reverseChanged = c.reverse != reverses[i];
            const bool phaseChanged = c.phase != phases[i];
            c.phase = phases[i];
            c.reverse = reverses[i];
            // Same rule as setChannelData: an explicit reverse is trusted, a phase change re-arms.
            if (reverseChanged) _armPolarityLocked(channelIndices[i], false);
            else if (phaseChanged) _armPolarityLocked(channelIndices[i], true);
        }
        _recalculateWeights();
        releaseMutex(&_channelDataMutex);

        bool saved = true;
        for (int i = 0; i < 3 && saved; i++) saved = _saveChannelDataToPreferences(channelIndices[i]);
        if (!saved) {
            LOG_ERROR("Line apply on channels %u, %u, %u failed to persist, rolling back",
                      channelIndices[0], channelIndices[1], channelIndices[2]);
            if (acquireMutex(&_channelDataMutex)) {
                for (int i = 0; i < 3; i++) { // only the fields the apply changed: a concurrent write keeps the rest
                    ChannelData &c = _channelData[channelIndices[i]];
                    c.phase = old[i].phase;
                    c.reverse = old[i].reverse;
                    memcpy(c.label, old[i].label, sizeof(c.label));
                }
                _recalculateWeights();
                releaseMutex(&_channelDataMutex);
                for (int i = 0; i < 3; i++) _saveChannelDataToPreferences(channelIndices[i]);
            } else {
                // No rollback: the new values are live, so report what is true once they are stored
                saved = true;
                for (int i = 0; i < 3; i++) saved = _saveChannelDataToPreferences(channelIndices[i]) && saved;
            }
        }
        releaseMutex(&_configMutex);
        if (!globalCommunityMode) Mqtt::requestChannelPublish();
        for (int i = 0; i < 3; i++) SetupCheck::onConfigWrite(channelIndices[i]);
        if (saved) {
            LOG_INFO("Phase check applied to channels %u, %u, %u: phases %u %u %u, reverse %d %d %d",
                     channelIndices[0], channelIndices[1], channelIndices[2],
                     static_cast<unsigned>(phases[0]), static_cast<unsigned>(phases[1]), static_cast<unsigned>(phases[2]),
                     reverses[0], reverses[1], reverses[2]);
        }
        return saved;
    }

    bool resetChannelData(uint8_t channelIndex) {
        if (_refusedWhilePassive()) return false;
        if (!isChannelValid(channelIndex)) {
            LOG_WARNING("Channel index out of bounds: %lu", channelIndex);
            return false;
        }

        // This is a config-only reset; it must not touch the energy-reset boundary
        // (only resetEnergyValues / resetChannelEnergyValues own that). Read the current
        // value first rather than defaulting to 0 on failure, which would silently wipe it.
        ChannelData current(channelIndex);
        if (!getChannelData(current, channelIndex)) {
            LOG_ERROR("Failed to read current data for channel %u before reset; aborting to avoid wiping startMeasuringUnixTimeMs", channelIndex);
            return false;
        }

        ChannelData channelData(channelIndex); // Constructor with index sets proper defaults
        channelData.startMeasuringUnixTimeMs = current.startMeasuringUnixTimeMs;
        if (!setChannelData(channelData, channelIndex)) {
            LOG_ERROR("Failed to reset channel data for channel %lu", channelIndex);
            return false;
        }

        LOG_DEBUG("Successfully reset channel data for channel %lu", channelIndex);
        return true;
    }

    // Channel data management - JSON operations
    // =========================================

    bool getChannelDataAsJson(JsonDocument &jsonDocument, uint8_t channelIndex) {
        if (!isChannelValid(channelIndex)) {
            LOG_WARNING("Channel index out of bounds: %lu", channelIndex);
            return false;
        }

        ChannelData channelData(channelIndex);
        if (!getChannelData(channelData, channelIndex)) {
            LOG_WARNING("Failed to get channel data as JSON for channel %lu", channelIndex);
            return false;
        }
        channelDataToJson(channelData, jsonDocument);
        return true;
    }

    bool getAllChannelDataAsJson(JsonDocument &jsonDocument) {
        for (uint8_t channelIndex = 0; channelIndex < globalHwProfile->totalChannelCount; channelIndex++) {
            SpiRamAllocator allocator;
            JsonDocument channelDoc(&allocator);
            if (!getChannelDataAsJson(channelDoc, channelIndex)) {
                LOG_WARNING("Failed to get channel data as JSON for channel %lu", channelIndex);
                continue;
            }
            jsonDocument[channelIndex] = channelDoc;
        }

        if (!jsonDocument.isNull() && jsonDocument.size() > 0) return true;
        else return false;
    }

    uint32_t computeAllChannelDataHash() {
        ChannelData allChannelData[MAX_CHANNEL_COUNT];

        // Zero-initialize to ensure padding bytes and unused char array bytes are consistent
        memset(allChannelData, 0, sizeof(allChannelData));

        // Collect all channel data
        for (uint8_t i = 0; i < globalHwProfile->totalChannelCount; i++) {
            if (!getChannelData(allChannelData[i], i)) {
                LOG_WARNING("Failed to get channel data for hash computation (channel %u)", i);
                return 0; // Return 0 on error to force fresh data
            }
        }

        // Compute CRC32 hash using ESP32 hardware CRC
        return crc32_le(0, (const uint8_t*)allChannelData, sizeof(allChannelData));
    }

    bool setChannelDataFromJson(const JsonDocument &jsonDocument, bool partial, bool* roleChanged) {
        SpiRamAllocator allocator;
        JsonDocument writes(&allocator);
        uint32_t roleChangedMask = 0;
        const bool written = writes.add(jsonDocument) && !writes.overflowed() &&
                             _writeChannelsOrNone(writes.as<JsonArrayConst>(), partial, &roleChangedMask);
        if (roleChanged) *roleChanged = roleChangedMask != 0;
        return written;
    }

    // Overlays a validated JSON on the channel as it is now, and applies it.
    bool _writeChannelFromJson(JsonVariantConst json, bool partial, bool *roleChanged) {
        uint8_t channelIndex = json["index"].as<uint8_t>();
        ChannelData channelData(channelIndex);
        if (!getChannelData(channelData, channelIndex)) {
            LOG_WARNING("Failed to get channel data from JSON for channel %u", channelIndex);
            return false;
        }

        channelDataFromJson(json, channelData, partial);

        if (!setChannelData(channelData, channelIndex, roleChanged)) {
            LOG_WARNING("Failed to set channel data from JSON for channel %u", channelIndex);
            return false;
        }

        return true;
    }

    void channelDataToJson(const ChannelData &channelData, JsonDocument &jsonDocument) {
        jsonDocument["index"] = channelData.index;
        jsonDocument["active"] = channelData.active;
        jsonDocument["reverse"] = channelData.reverse;
        jsonDocument["label"] = JsonString(channelData.label); // Ensure it is not a dangling pointer
        jsonDocument["phase"] = channelData.phase;
        jsonDocument["lineCurrent"] = channelData.lineCurrent;

        jsonDocument["ctSpecification"]["currentRating"] = channelData.ctSpecification.currentRating;
        jsonDocument["ctSpecification"]["voltageOutput"] = channelData.ctSpecification.voltageOutput;
        jsonDocument["ctSpecification"]["scalingFraction"] = channelData.ctSpecification.scalingFraction;

        // Channel grouping
        jsonDocument["groupLabel"] = JsonString(channelData.groupLabel);

        // Channel role
        jsonDocument["role"] = channelRoleToString(channelData.role);

        // Device-reported reset boundary. Always reported, including the 0/"unset" value.
        jsonDocument["startMeasuringUnixTimeMs"] = channelData.startMeasuringUnixTimeMs;

        LOG_VERBOSE("Successfully converted channel data to JSON for channel %u", channelData.index);
    }

    void channelDataFromJson(JsonVariantConst jsonDocument, ChannelData &channelData, bool partial) {
        // Transient flags are runtime-only and never carried in/out via JSON.
        channelData._pendingPriorityRead = false;
        channelData._pendingPolarityCheck = false;

        if (partial) {
            // Update only fields that are present in JSON
            if (jsonDocument["index"].is<uint8_t>()) channelData.index = jsonDocument["index"].as<uint8_t>();
            if (jsonDocument["active"].is<bool>()) channelData.active = jsonDocument["active"].as<bool>();
            if (jsonDocument["reverse"].is<bool>()) channelData.reverse = jsonDocument["reverse"].as<bool>();
            if (jsonDocument["label"].is<const char*>()) {
                snprintf(channelData.label, sizeof(channelData.label), "%s", jsonDocument["label"].as<const char*>());
            }
            if (jsonDocument["phase"].is<uint8_t>()) channelData.phase = static_cast<Phase>(jsonDocument["phase"].as<uint8_t>());
            
            // CT Specification fields
            if (jsonDocument["ctSpecification"]["currentRating"].is<float>()) {
                channelData.ctSpecification.currentRating = jsonDocument["ctSpecification"]["currentRating"].as<float>();
            }
            if (jsonDocument["ctSpecification"]["voltageOutput"].is<float>()) {
                channelData.ctSpecification.voltageOutput = jsonDocument["ctSpecification"]["voltageOutput"].as<float>();
            }
            if (jsonDocument["ctSpecification"]["scalingFraction"].is<float>()) {
                channelData.ctSpecification.scalingFraction = jsonDocument["ctSpecification"]["scalingFraction"].as<float>();
            }

            // Channel grouping
            if (jsonDocument["groupLabel"].is<const char*>()) {
                snprintf(channelData.groupLabel, sizeof(channelData.groupLabel), "%s", jsonDocument["groupLabel"].as<const char*>());
            }

            // Channel role
            if (jsonDocument["role"].is<const char*>()) {
                channelData.role = channelRoleFromString(jsonDocument["role"].as<const char*>());
            }
        } else {
            // Full update - set all fields
            channelData.index = jsonDocument["index"].as<uint8_t>();
            channelData.active = jsonDocument["active"].as<bool>();
            channelData.reverse = jsonDocument["reverse"].as<bool>();
            snprintf(channelData.label, sizeof(channelData.label), "%s", jsonDocument["label"].as<const char*>());
            channelData.phase = static_cast<Phase>(jsonDocument["phase"].as<uint8_t>());

            channelData.ctSpecification.currentRating = jsonDocument["ctSpecification"]["currentRating"].as<float>();
            channelData.ctSpecification.voltageOutput = jsonDocument["ctSpecification"]["voltageOutput"].as<float>();
            channelData.ctSpecification.scalingFraction = jsonDocument["ctSpecification"]["scalingFraction"].as<float>();

            // Channel grouping
            snprintf(channelData.groupLabel, sizeof(channelData.groupLabel), "%s", jsonDocument["groupLabel"].as<const char*>());

            // Channel role
            channelData.role = channelRoleFromString(jsonDocument["role"].as<const char*>());
        }

        // Optional on both paths, so clients that predate it keep the stored value.
        if (jsonDocument["lineCurrent"].is<bool>()) channelData.lineCurrent = jsonDocument["lineCurrent"].as<bool>();

        // Device-reported reset boundary. Applies to both the partial and full paths above:
        // channelData is always preloaded with the current value before this function runs (see
        // setChannelDataFromJson), so absent or implausible (e.g. seconds/microseconds sent
        // instead of ms) simply leaves it unchanged rather than fabricating a false reset.
        bool startMeasuringPresent = jsonDocument["startMeasuringUnixTimeMs"].is<uint64_t>();
        uint64_t startMeasuringCandidate = jsonDocument["startMeasuringUnixTimeMs"].as<uint64_t>();
        if (ShadowLogic::shouldAdoptStartMeasuringUnixTimeMs(startMeasuringPresent, startMeasuringCandidate)) {
            channelData.startMeasuringUnixTimeMs = startMeasuringCandidate;
        } else if (startMeasuringPresent) {
            LOG_WARNING("Rejected implausible startMeasuringUnixTimeMs %llu for channel %u",
                        startMeasuringCandidate, channelData.index);
        } else if (!jsonDocument["startMeasuringUnixTimeMs"].isNull()) {
            LOG_WARNING("Ignored startMeasuringUnixTimeMs for channel %u: wrong type (expected integer)", channelData.index);
        }
    }

    ChannelRole getChannelRole(uint8_t channelIndex) {
        if (!isChannelValid(channelIndex)) {
            LOG_WARNING("Channel index out of bounds: %lu", channelIndex);
            return CHANNEL_ROLE_LOAD; // Default role
        }

        if (!acquireMutex(&_channelDataMutex)) {
            LOG_ERROR("Failed to acquire mutex for channel data");
            return CHANNEL_ROLE_LOAD; // Default role
        }

        ChannelRole role = _channelData[channelIndex].role;
        releaseMutex(&_channelDataMutex);
        return role;
    }

    const char* channelRoleToString(ChannelRole role) {
        switch (role) {
            case CHANNEL_ROLE_GRID:     return "grid";
            case CHANNEL_ROLE_PV:       return "pv";
            case CHANNEL_ROLE_BATTERY:  return "battery";
            case CHANNEL_ROLE_INVERTER: return "inverter";
            case CHANNEL_ROLE_BIDIRECTIONAL: return "bidirectional";
            case CHANNEL_ROLE_LOAD:
            default:                    return "load";
        }
    }

    ChannelRole channelRoleFromString(const char* roleStr) {
        if (strcmp(roleStr, "grid") == 0)     return CHANNEL_ROLE_GRID;
        if (strcmp(roleStr, "pv") == 0)       return CHANNEL_ROLE_PV;
        if (strcmp(roleStr, "battery") == 0)  return CHANNEL_ROLE_BATTERY;
        if (strcmp(roleStr, "inverter") == 0) return CHANNEL_ROLE_INVERTER;
        if (strcmp(roleStr, "bidirectional") == 0) return CHANNEL_ROLE_BIDIRECTIONAL;
        return CHANNEL_ROLE_LOAD; // Default
    }

    bool isValidChannelRoleString(const char* roleStr) {
        return (strcmp(roleStr, "load") == 0 ||
                strcmp(roleStr, "grid") == 0 ||
                strcmp(roleStr, "pv") == 0 ||
                strcmp(roleStr, "battery") == 0 ||
                strcmp(roleStr, "inverter") == 0 ||
                strcmp(roleStr, "bidirectional") == 0);
    }

    // Energy data management
    // ======================

    // Clears startMeasuringUnixTimeMs back to 0 (unset) for a reset channel. No
    // isTimeSynched() check here, deliberately: the _energySaveTask drain loop is the single
    // place that ever resolves 0 to a real timestamp, once the clock is synced.
    void _clearStartMeasuring(uint8_t channelIndex) {
        if (!isChannelValid(channelIndex)) return;

        if (acquireMutex(&_channelDataMutex)) {
            _channelData[channelIndex].startMeasuringUnixTimeMs = 0;
            releaseMutex(&_channelDataMutex);
            _saveChannelDataToPreferences(channelIndex);
        } else {
            LOG_ERROR("Failed to acquire mutex to clear channel %u start-measuring timestamp", channelIndex);
        }
    }

    void resetEnergyValues() {
        if (_refusedWhilePassive()) return;
        if (!acquireMutex(&_meterValuesMutex)) {
            LOG_ERROR("Failed to acquire mutex for meter values");
            return;
        }

        // Set all energy values to 0 (safe since we acquired the mutex). Rebase the
        // baselined channels too, so a discard streak spanning the reset does not book
        // its pre-reset time into the new counters.
        uint64_t nowMillis = millis64();
        for (uint8_t i = 0; i < globalHwProfile->totalChannelCount; i++) {
            _meterValues[i].activeEnergyImported = 0.0;
            _meterValues[i].activeEnergyExported = 0.0;
            _meterValues[i].reactiveEnergyImported = 0.0;
            _meterValues[i].reactiveEnergyExported = 0.0;
            _meterValues[i].apparentEnergy = 0.0;
            if (_meterValues[i].lastMillis != 0) _meterValues[i].lastMillis = nowMillis;
        }

        releaseMutex(&_meterValuesMutex);

        // Clear energy preferences
        Preferences preferences;
        preferences.begin(PREFERENCES_NAMESPACE_ENERGY, false);
        preferences.clear();
        preferences.end();

        for (uint8_t i = 0; i < globalHwProfile->totalChannelCount; i++) {
            // Forced: a plain save only writes once a counter rises ENERGY_SAVE_THRESHOLD above
            // the last saved (pre-reset) value, so a reboot before that brought the old counters back.
            _saveEnergyToPreferences(i, true);
            _clearStartMeasuring(i);
        }

        // Offload heavy file I/O to background task
        _spawnHistoryClearTask(CLEAR_ALL_CHANNELS_SENTINEL);

        LOG_DEBUG("Started task for clearing history of all channels");
    }

    void resetChannelEnergyValues(uint8_t channelIndex) {
        if (_refusedWhilePassive()) return;
        if (!isChannelValid(channelIndex)) {
            LOG_ERROR("Invalid channel index: %u", channelIndex);
            return;
        }

        if (!acquireMutex(&_meterValuesMutex)) {
            LOG_ERROR("Failed to acquire mutex for meter values");
            return;
        }

        _meterValues[channelIndex].activeEnergyImported = 0.0;
        _meterValues[channelIndex].activeEnergyExported = 0.0;
        _meterValues[channelIndex].reactiveEnergyImported = 0.0;
        _meterValues[channelIndex].reactiveEnergyExported = 0.0;
        _meterValues[channelIndex].apparentEnergy = 0.0;
        if (_meterValues[channelIndex].lastMillis != 0) _meterValues[channelIndex].lastMillis = millis64(); // See resetEnergyValues

        releaseMutex(&_meterValuesMutex);

        _saveEnergyToPreferences(channelIndex, true); // Force save zeroed values
        _clearStartMeasuring(channelIndex);

        // Offload heavy file I/O to background task
        _spawnHistoryClearTask(channelIndex);

        LOG_DEBUG("Started task for clearing history for channel %u", channelIndex);
    }

    bool _clearChannelHistoricalData(uint8_t channelIndex) {
        if (!isChannelValid(channelIndex)) {
            LOG_ERROR("Invalid channel index: %u", channelIndex);
            return false;
        }

        LOG_INFO("Clearing historical data for channel %u...", channelIndex);

        // Process all three energy directories (daily, monthly, yearly)
        const char* energyDirs[] = { ENERGY_CSV_DAILY_PREFIX, ENERGY_CSV_MONTHLY_PREFIX, ENERGY_CSV_YEARLY_PREFIX };
        uint32_t filesProcessed = 0;
        uint32_t filesModified = 0;

        for (const char* dirPath : energyDirs) {
            if (!LittleFS.exists(dirPath)) continue;

            File dir = LittleFS.open(dirPath);
            if (!dir) continue;

            // Collect filenames first (to avoid modifying while iterating)
            // Skip temporary working files (TEMPORARY_FILE_PREFIX*) that may be left over from previous crashes
            std::vector<char*> filenames;
            File file = dir.openNextFile();
            uint32_t loops = 0;
            while (file && loops < MAX_LOOP_ITERATIONS) {
                loops++;
                const char* filename = file.name();
                // Skip temporary working files (TEMPORARY_FILE_PREFIX_decompressed.csv, TEMPORARY_FILE_PREFIX_filter.csv, etc.)
                if (!file.isDirectory() && (endsWith(filename, ".csv") || endsWith(filename, ".csv.gz"))
                    && strncmp(filename, TEMPORARY_FILE_PREFIX, strlen(TEMPORARY_FILE_PREFIX)) != 0) {
                    char* nameCopy = (char*)ps_malloc(strlen(filename) + 1);
                    if (nameCopy) {
                        strcpy(nameCopy, filename);
                        filenames.push_back(nameCopy);
                    }
                }
                file.close();
                file = dir.openNextFile();
            }
            dir.close();

            // Process each file
            for (const char* filename : filenames) {
                char filepath[NAME_BUFFER_SIZE];
                snprintf(filepath, sizeof(filepath), "%s/%s", dirPath, filename);
                filesProcessed++;

                bool isGzip = endsWith(filename, ".csv.gz");
                char csvPath[NAME_BUFFER_SIZE];
                char tempPath[NAME_BUFFER_SIZE];
                snprintf(tempPath, sizeof(tempPath), "%s/%s_filter.csv", dirPath, TEMPORARY_FILE_PREFIX);

                // If gzip, decompress first
                if (isGzip) {
                    snprintf(csvPath, sizeof(csvPath), "%s/%s_decompressed.csv", dirPath, TEMPORARY_FILE_PREFIX);

                    LOG_DEBUG("Decompressing %s...", filepath);
                    // Use GzUnpacker to decompress
                    GzUnpacker *unpacker = new GzUnpacker();
                    if (!unpacker) {
                        LOG_ERROR("Failed to allocate GzUnpacker for %s", filepath);
                        continue;
                    }
                    unpacker->haltOnError(false);
                    bool decompressSuccess = unpacker->gzExpander(LittleFS, filepath, LittleFS, csvPath);
                    delete unpacker;

                    if (!decompressSuccess) {
                        LOG_ERROR("Failed to decompress %s", filepath);
                        LittleFS.remove(csvPath);
                        continue;
                    }
                } else {
                    snprintf(csvPath, sizeof(csvPath), "%s", filepath);
                }

                LOG_DEBUG("Filtering channel %u from %s...", channelIndex, filepath);
                // Filter the CSV file - remove lines for the specified channel
                File srcFile = LittleFS.open(csvPath, FILE_READ);
                if (!srcFile) {
                    LOG_ERROR("Failed to open source file: %s", csvPath);
                    if (isGzip) LittleFS.remove(csvPath);
                    continue;
                }

                File destFile = LittleFS.open(tempPath, FILE_WRITE);
                if (!destFile) {
                    LOG_ERROR("Failed to create temp file: %s", tempPath);
                    srcFile.close();
                    if (isGzip) LittleFS.remove(csvPath);
                    continue;
                }

                // Read line by line and filter
                char lineBuffer[256];
                bool isFirstLine = true;
                bool hasDataRemaining = false;
                char channelStr[8];
                snprintf(channelStr, sizeof(channelStr), ",%u,", channelIndex);

                uint32_t loops = 0;
                while (srcFile.available() && loops < MAX_LOOP_ITERATIONS) {
                    loops++;
                    size_t len = 0;
                    char c;
                    while (srcFile.available() && len < sizeof(lineBuffer) - 1) {
                        c = static_cast<char>(srcFile.read());
                        if (c == '\n') break;
                        lineBuffer[len++] = c;
                    }
                    lineBuffer[len] = '\0';

                    // Skip empty lines
                    if (len == 0) continue;

                    // Always keep the header
                    if (isFirstLine) {
                        destFile.println(lineBuffer);
                        isFirstLine = false;
                        continue;
                    }

                    // Check if this line belongs to the channel we want to remove
                    // CSV format: timestamp,channel,active_imported,active_exported
                    // We check for ",X," pattern where X is the channel number
                    if (strstr(lineBuffer, channelStr) == nullptr) {
                        destFile.println(lineBuffer);
                        hasDataRemaining = true;
                    }
                }

                srcFile.close();
                destFile.close();

                // Clean up decompressed temp file if we used gzip
                if (isGzip) {
                    LittleFS.remove(csvPath);
                }

                // Replace original file with filtered version
                if (hasDataRemaining) {
                    // Remove original and rename temp
                    LittleFS.remove(filepath);
                    
                    if (isGzip) {
                        // Recompress the filtered file
                        char finalCsvPath[NAME_BUFFER_SIZE];
                        // Remove the .gz extension to get the csv path for compression
                        snprintf(finalCsvPath, sizeof(finalCsvPath), "%s", filepath);
                        finalCsvPath[strlen(finalCsvPath) - 3] = '\0'; // Remove ".gz"
                        
                        LittleFS.rename(tempPath, finalCsvPath);

                        LOG_DEBUG("Recompressing %s...", finalCsvPath);
                        if (!compressFile(finalCsvPath)) {
                            LOG_WARNING("Failed to recompress %s, keeping as CSV", finalCsvPath);
                        }
                    } else {
                        LittleFS.rename(tempPath, filepath);
                    }
                    filesModified++;
                } else {
                    // No data remaining, remove the file entirely
                    LittleFS.remove(filepath);
                    LittleFS.remove(tempPath);
                    filesModified++;
                    LOG_DEBUG("Removed empty file after filtering: %s", filepath);
                }
            }

            // Cleanup filename copies
            for (char* name : filenames) free(name);
        }

        LOG_INFO("Cleared historical data for channel %u: %lu files processed, %lu files modified", 
                 channelIndex, filesProcessed, filesModified);
        return true;
    }

    bool setEnergyValues(
        uint8_t channelIndex,
        double activeEnergyImported,
        double activeEnergyExported,
        double reactiveEnergyImported,
        double reactiveEnergyExported,
        double apparentEnergy
    ) {
        if (_refusedWhilePassive()) return false;
        if (!isChannelValid(channelIndex)) {
            LOG_ERROR("Invalid channel index %d", channelIndex);
            return false;
        }

        if (activeEnergyImported < 0 || activeEnergyExported < 0 || 
            reactiveEnergyImported < 0 || reactiveEnergyExported < 0 || 
            apparentEnergy < 0) {
            LOG_ERROR("Energy values must be non-negative");
            return false;
        }

        if (!acquireMutex(&_meterValuesMutex)) {
            LOG_ERROR("Failed to acquire mutex for meter values");
            return false;
        }

        _meterValues[channelIndex].activeEnergyImported = activeEnergyImported;
        _meterValues[channelIndex].activeEnergyExported = activeEnergyExported;
        _meterValues[channelIndex].reactiveEnergyImported = reactiveEnergyImported;
        _meterValues[channelIndex].reactiveEnergyExported = reactiveEnergyExported;
        _meterValues[channelIndex].apparentEnergy = apparentEnergy;

        releaseMutex(&_meterValuesMutex);

        _saveEnergyToPreferences(channelIndex);
        
        LOG_INFO("Successfully set energy values for channel %d", channelIndex);
        return true;
    }

    // Data output
    // ===========

    bool singleMeterValuesToJson(JsonDocument &jsonDocument, uint8_t channelIndex) { // Around 250 bytes per channel of meter values
        if (!isChannelValid(channelIndex)) {
            LOG_WARNING("Channel index out of bounds: %u", channelIndex);
            return false;
        }

        MeterValues meterValues;
        if (!getMeterValues(meterValues, channelIndex)) { // We use it here to ensure non-concurrent access
            LOG_WARNING("Failed to get meter values for channel %d", channelIndex);
            return false;
        }

        // Reduce the decimals since we don't have or need too much precision, and we save on space
        jsonDocument["voltage"] = roundToDecimals(meterValues.voltage, VOLTAGE_DECIMALS);
        jsonDocument["current"] = roundToDecimals(meterValues.current, CURRENT_DECIMALS);
        jsonDocument["activePower"] = roundToDecimals(meterValues.activePower, POWER_DECIMALS);
        jsonDocument["apparentPower"] = roundToDecimals(meterValues.apparentPower, POWER_DECIMALS);
        jsonDocument["reactivePower"] = roundToDecimals(meterValues.reactivePower, POWER_DECIMALS);
        jsonDocument["powerFactor"] = roundToDecimals(meterValues.powerFactor, POWER_FACTOR_DECIMALS);
        jsonDocument["activeEnergyImported"] = roundToDecimals(meterValues.activeEnergyImported, ENERGY_DECIMALS);
        jsonDocument["activeEnergyExported"] = roundToDecimals(meterValues.activeEnergyExported, ENERGY_DECIMALS);
        jsonDocument["reactiveEnergyImported"] = roundToDecimals(meterValues.reactiveEnergyImported, ENERGY_DECIMALS);
        jsonDocument["reactiveEnergyExported"] = roundToDecimals(meterValues.reactiveEnergyExported, ENERGY_DECIMALS);
        jsonDocument["apparentEnergy"] = roundToDecimals(meterValues.apparentEnergy, ENERGY_DECIMALS);

        return true;
    }


    bool fullMeterValuesToJson(JsonDocument &jsonDocument) {
        for (uint8_t i = 0; i < globalHwProfile->totalChannelCount; i++) {
            // Here we also ensure the channel has valid measurements since we have the "duty" to pass all the correct data
            if (isChannelActive(i) && hasChannelValidMeasurements(i)) {
                ChannelData channelData(i);
                if (!getChannelData(channelData, i)) {
                    LOG_WARNING("Failed to get channel data for channel %u", i);
                    continue;
                }

                JsonObject _jsonChannel = jsonDocument.add<JsonObject>();
                _jsonChannel["index"] = i;
                _jsonChannel["label"] = JsonString(channelData.label); // Ensure the string is not a dangling pointer
                _jsonChannel["phase"] = channelData.phase;
                _jsonChannel["groupLabel"] = JsonString(channelData.groupLabel); // Ensure the string is not a dangling pointer
                _jsonChannel["role"] = channelRoleToString(channelData.role);

                SpiRamAllocator allocator;
                JsonDocument jsonData(&allocator);
                if (!singleMeterValuesToJson(jsonData, i)) {
                    LOG_WARNING("Failed to convert single meter values to JSON for channel %d", i);
                    continue;
                }
                _jsonChannel["data"] = jsonData.as<JsonObject>();
            }
        }

        if (!jsonDocument.isNull() && jsonDocument.size() > 0) return true;
        else return false;
    }

    bool getMeterValues(MeterValues &meterValues, uint8_t channelIndex) {
        if (!isChannelValid(channelIndex)) {
            LOG_WARNING("Channel index out of bounds: %lu", channelIndex);
            return false;
        }

        if (!acquireMutex(&_meterValuesMutex)) {
            LOG_ERROR("Failed to acquire meter values mutex");
            return false;
        }
        meterValues = _meterValues[channelIndex];
        releaseMutex(&_meterValuesMutex);
        return true;
    }

    // Aggregated power calculations 
    // =============================

    float getAggregatedActivePowerByRole(ChannelRole role) {
        float sum = 0.0f;

        if (!acquireMutex(&_meterValuesMutex)) {
            LOG_ERROR("Failed to acquire mutex");
        } else {
            for (uint8_t i = 0; i < globalHwProfile->totalChannelCount; i++) {
                if (isChannelActive(i) && getChannelRole(i) == role) {
                    sum += _meterValues[i].activePower;
                }
            }
            releaseMutex(&_meterValuesMutex);
        }

        return sum;
    }

    float getAggregatedReactivePowerByRole(ChannelRole role) {
        float sum = 0.0f;

        if (!acquireMutex(&_meterValuesMutex)) {
            LOG_ERROR("Failed to acquire mutex");
        } else {
            for (uint8_t i = 0; i < globalHwProfile->totalChannelCount; i++) {
                if (isChannelActive(i) && getChannelRole(i) == role) {
                    sum += _meterValues[i].reactivePower;
                }
            }
            releaseMutex(&_meterValuesMutex);
        }

        return sum;
    }

    float getAggregatedApparentPowerByRole(ChannelRole role) {
        float sum = 0.0f;

        if (!acquireMutex(&_meterValuesMutex)) {
            LOG_ERROR("Failed to acquire mutex");
        } else {
            for (uint8_t i = 0; i < globalHwProfile->totalChannelCount; i++) {
                if (isChannelActive(i) && getChannelRole(i) == role) {
                    sum += _meterValues[i].apparentPower;
                }
            }
            releaseMutex(&_meterValuesMutex);
        }

        return sum;
    }

    float getAggregatedPowerFactorByRole(ChannelRole role) {
        float sumActivePower = 0.0f;
        float sumApparentPower = 0.0f;

        if (!acquireMutex(&_meterValuesMutex)) {
            LOG_ERROR("Failed to acquire mutex");
        } else {
            for (uint8_t i = 0; i < globalHwProfile->totalChannelCount; i++) {
                if (isChannelActive(i) && getChannelRole(i) == role) {
                    sumActivePower += _meterValues[i].activePower;
                    sumApparentPower += _meterValues[i].apparentPower;
                }
            }
            releaseMutex(&_meterValuesMutex);
        }

        if (sumApparentPower == 0.0f) return 0.0f;
        else return sumActivePower / sumApparentPower;
    }

    // Aggregated energy calculations
    // ===============================

    float getAggregatedActiveEnergyImportedByRole(ChannelRole role) {
        double sum = 0.0;

        if (!acquireMutex(&_meterValuesMutex)) {
            LOG_ERROR("Failed to acquire mutex");
        } else {
            for (uint8_t i = 0; i < globalHwProfile->totalChannelCount; i++) {
                if (isChannelActive(i) && getChannelRole(i) == role) {
                    sum += _meterValues[i].activeEnergyImported;
                }
            }
            releaseMutex(&_meterValuesMutex);
        }

        return static_cast<float>(sum);
    }

    float getAggregatedActiveEnergyExportedByRole(ChannelRole role) {
        double sum = 0.0;

        if (!acquireMutex(&_meterValuesMutex)) {
            LOG_ERROR("Failed to acquire mutex");
        } else {
            for (uint8_t i = 0; i < globalHwProfile->totalChannelCount; i++) {
                if (isChannelActive(i) && getChannelRole(i) == role) {
                    sum += _meterValues[i].activeEnergyExported;
                }
            }
            releaseMutex(&_meterValuesMutex);
        }

        return static_cast<float>(sum);
    }

    float getAggregatedReactiveEnergyImportedByRole(ChannelRole role) {
        double sum = 0.0;

        if (!acquireMutex(&_meterValuesMutex)) {
            LOG_ERROR("Failed to acquire mutex");
        } else {
            for (uint8_t i = 0; i < globalHwProfile->totalChannelCount; i++) {
                if (isChannelActive(i) && getChannelRole(i) == role) {
                    sum += _meterValues[i].reactiveEnergyImported;
                }
            }
            releaseMutex(&_meterValuesMutex);
        }

        return static_cast<float>(sum);
    }

    float getAggregatedReactiveEnergyExportedByRole(ChannelRole role) {
        double sum = 0.0;

        if (!acquireMutex(&_meterValuesMutex)) {
            LOG_ERROR("Failed to acquire mutex");
        } else {
            for (uint8_t i = 0; i < globalHwProfile->totalChannelCount; i++) {
                if (isChannelActive(i) && getChannelRole(i) == role) {
                    sum += _meterValues[i].reactiveEnergyExported;
                }
            }
            releaseMutex(&_meterValuesMutex);
        }

        return static_cast<float>(sum);
    }

    float getAggregatedApparentEnergyByRole(ChannelRole role) {
        double sum = 0.0;

        if (!acquireMutex(&_meterValuesMutex)) {
            LOG_ERROR("Failed to acquire mutex");
        } else {
            for (uint8_t i = 0; i < globalHwProfile->totalChannelCount; i++) {
                if (isChannelActive(i) && getChannelRole(i) == role) {
                    sum += _meterValues[i].apparentEnergy;
                }
            }
            releaseMutex(&_meterValuesMutex);
        }

        return static_cast<float>(sum);
    }

    // Grid frequency
    // ==============

    float getV1Voltage() { return _v1Voltage; }

    float getGridFrequency() {
        // Filtered EMA once seeded; raw fallback until then (and if ZXV never fires)
        if (_gridFreqEma.seeded) return GridFrequency::frequencyHz(_gridFreqEma, _gridFreqCfg);
        return _gridFrequency;
    }

    bool getChannelIssueFacts(uint8_t channelIndex, ChannelIssueFacts &facts) {
        if (!isChannelValid(channelIndex)) return false;

        facts.evidenceReads = _factEvidenceReads[channelIndex];
        facts.clampedEvidenceReads = _factClampedEvidenceReads[channelIndex];
        facts.polarityFlipCount = _factPolarityFlipCount[channelIndex];
        return true;
    }

    // Private function implementations
    // =========================================================
    // =========================================================

    // Hardware initialization and control
    // ===================================

    static void _setHardwarePins(
        uint8_t ssPin,
        uint8_t sckPin,
        uint8_t misoPin,
        uint8_t mosiPin,
        uint8_t resetPin,
        uint8_t interruptPin
    ) {
        _ssPin = ssPin;
        _sckPin = sckPin;
        _misoPin = misoPin;
        _mosiPin = mosiPin;
        _resetPin = resetPin;
        _interruptPin = interruptPin;
        
        pinMode(_ssPin, OUTPUT);
        pinMode(_sckPin, OUTPUT);
        pinMode(_misoPin, INPUT);
        pinMode(_mosiPin, OUTPUT);
        pinMode(_resetPin, OUTPUT);
        pinMode(_interruptPin, INPUT);

        SPI.begin(_sckPin, _misoPin, _mosiPin, _ssPin);
        SPI.setFrequency(ADE7953_SPI_FREQUENCY); //  Max ADE7953 clock is 2MHz
        SPI.setDataMode(SPI_MODE0);
        SPI.setBitOrder(MSBFIRST);
        digitalWrite(_ssPin, HIGH);

        LOG_DEBUG("Successfully set hardware pins");
    }

    void _reset() {
        digitalWrite(_resetPin, LOW);
        delay(ADE7953_RESET_LOW_DURATION);
        digitalWrite(_resetPin, HIGH);
        delay(ADE7953_RESET_LOW_DURATION);

        LOG_DEBUG("Reset ADE7953");
    }

    void _setOptimumSettings()
    {
        writeRegister(UNLOCK_OPTIMUM_REGISTER, BIT_8, UNLOCK_OPTIMUM_REGISTER_VALUE);
        writeRegister(Reserved_16, BIT_16, DEFAULT_OPTIMUM_REGISTER);

        LOG_DEBUG("Optimum settings applied");
    }

    void _setDefaultParameters()
    {
        _setPgaGain(DEFAULT_PGA_REGISTER, Ade7953Channel::A, MeasurementType::VOLTAGE);
        _setPgaGain(DEFAULT_PGA_REGISTER, Ade7953Channel::A, MeasurementType::CURRENT);
        // Channel B carries the multiplexed CTs. Profiles with an input divider raise its PGA to
        // keep the net gain at 1, so the LSB scaling in _calculateLsbValues holds for both channels.
        uint8_t pgaIb = globalHwProfile->pgaIb;
        if (!HardwareLogic::pgaRegisterIsValid(pgaIb)) {
            LOG_ERROR("Invalid pgaIb %u in hardware profile, using the default PGA", pgaIb);
            pgaIb = DEFAULT_PGA_REGISTER;
        }
        _setPgaGain(pgaIb, Ade7953Channel::B, MeasurementType::CURRENT);

        writeRegister(DISNOLOAD_8, BIT_8, DEFAULT_DISNOLOAD_REGISTER);

        // To compute the no load register, we use X_NOLOAD = 65536 - DYNAMIC_RANGE / 1.4 (as per datasheet)
        // The higher the dynamic range, the lower the no load value (thus we are able to pick up smaller currents)
        int32_t xNoLoad = 65536UL - (int32_t)(DEFAULT_NOLOAD_DYNAMIC_RANGE / 1.4);

        writeRegister(AP_NOLOAD_32, BIT_32, xNoLoad);
        writeRegister(VAR_NOLOAD_32, BIT_32, xNoLoad);
        writeRegister(VA_NOLOAD_32, BIT_32, xNoLoad);

        writeRegister(LCYCMODE_8, BIT_8, DEFAULT_LCYCMODE_REGISTER);

        writeRegister(CONFIG_16, BIT_16, DEFAULT_CONFIG_REGISTER);

        LOG_DEBUG("Default parameters set");
    }

    // System management
    // =================

    void _initializeMutexes()
    {
        if (!createMutexIfNeeded(&_spiMutex)) {
            LOG_ERROR("Failed to create SPI mutex");
            return;
        }
        LOG_DEBUG("SPI mutex created successfully");

        if (!createMutexIfNeeded(&_spiOperationMutex)) {
            LOG_ERROR("Failed to create SPI operation mutex");
            deleteMutex(&_spiMutex);
            return;
        }
        LOG_DEBUG("SPI operation mutex created successfully");

        if (!createMutexIfNeeded(&_configMutex)) {
            LOG_ERROR("Failed to create config mutex");
            deleteMutex(&_spiMutex);
            deleteMutex(&_spiOperationMutex);
            return;
        }
        LOG_DEBUG("Config mutex created successfully");

        if (!createMutexIfNeeded(&_meterValuesMutex)) {
            LOG_ERROR("Failed to create meter values mutex");
            deleteMutex(&_spiMutex);
            deleteMutex(&_spiOperationMutex);
            deleteMutex(&_meterValuesMutex);
        }
        LOG_DEBUG("Meter values mutex created successfully");

        if (!createMutexIfNeeded(&_channelWriteMutex)) LOG_ERROR("Failed to create channel write mutex"); // channel writes are then refused

        if (!createMutexIfNeeded(&_channelDataMutex)) {
            LOG_ERROR("Failed to create channel data mutex");
            deleteMutex(&_spiMutex);
            deleteMutex(&_spiOperationMutex);
            deleteMutex(&_meterValuesMutex);
            deleteMutex(&_channelDataMutex);
            return;
        }
        LOG_DEBUG("Channel data mutex created successfully");

        LOG_DEBUG("All mutexes initialized successfully");
    }

    void _cleanup() {
        LOG_DEBUG("Cleaning up ADE7953 resources...");
        
        // Stop all tasks first
        _stopMeterReadingTask();
        _stopEnergySaveTask();
        _stopHourlyCsvSaveTask();
        _stopGridSamplerTask();

        // Reset failure counters during cleanup
        _resetFailureWindow();
        _criticalFailureCount = 0;
        _firstCriticalFailureTime = 0;
        
        // Save final energy data if not already saved
        LOG_DEBUG("Saving final energy data during cleanup");
        _saveEnergyComplete();

        // Waveform buffers are kept: a web handler can still be reading a completed capture while
        // the restart sequence runs (only caller), and a reboot follows.

        LOG_DEBUG("Cleaned up tasks and energy saved");
    }

    /**
     * Verifies the communication with the ADE7953 device.
     * This function reads a specific register from the device and checks if it matches the default value.
     * 
     * @return true if the communication with the ADE7953 is successful, false otherwise.
     */
    bool _verifyCommunication() {
        LOG_DEBUG("Verifying communication with Ade7953...");
        
        uint32_t attempt = 0;
        bool success = false;
        uint64_t lastMillisAttempt = 0;

        uint32_t loops = 0;
        while (attempt < ADE7953_MAX_VERIFY_COMMUNICATION_ATTEMPTS && !success && loops < MAX_LOOP_ITERATIONS) {
            loops++;
            if (millis64() - lastMillisAttempt < ADE7953_VERIFY_COMMUNICATION_INTERVAL) {
                continue;
            }

            LOG_DEBUG("Attempt (%lu/%lu) to communicate with ADE7953", attempt+1, ADE7953_MAX_VERIFY_COMMUNICATION_ATTEMPTS);
            
            _reset();
            attempt++;
            lastMillisAttempt = millis64();

            if ((readRegister(AP_NOLOAD_32, BIT_32, false)) == DEFAULT_EXPECTED_AP_NOLOAD_REGISTER) {
                LOG_DEBUG("Communication successful with ADE7953");
                return true;
            }
        }

        LOG_WARNING("Failed to communicate with ADE7953 after %lu attempts", ADE7953_MAX_VERIFY_COMMUNICATION_ATTEMPTS);
        return false;
    }

    // Interrupt handling
    // ==================

    void _setupInterrupts() {
        // Static timeout (see ADE7953_ZXTOUT_VALUE rationale) - no per-boot computation needed.
        writeRegister(ZXTOUT_16, BIT_16, ADE7953_ZXTOUT_VALUE);

        // SAGLVL and OVLVL keep the reset values, which disable them, until _updateVoltageReference
        writeRegister(SAGCYC_8, BIT_8, ADE7953_SAGCYC_VALUE);

        writeRegister(IRQENA_32, BIT_32, DEFAULT_IRQENA_REGISTER);

        // Clear any existing interrupt status
        readRegister(RSTIRQSTATA_32, BIT_32, false);
        readRegister(RSTIRQSTATB_32, BIT_32, false);

        LOG_DEBUG("ADE7953 interrupts enabled: ZXV, ZXTO (ZXTOUT=%u, ~%ums), OV, CYCEND, SAG, RESET, CRC", ADE7953_ZXTOUT_VALUE, ADE7953_ZXTOUT_TARGET_MS);
    }

    void _handleInterrupt(uint64_t linecycUnix)
    {
        // The IRQ pin is level-active-low but the ESP32 interrupt is edge-triggered,
        // so multiple bits routinely co-pend in one wake. RSTIRQSTATA clears ALL bits
        // on read: take one snapshot and service every set bit (never else-if,
        // never a second read).
        int32_t statusA = readRegister(RSTIRQSTATA_32, BIT_32, false);
        // No need to read for channel B (only channel A has the relevant information for use)
        if (_isFailedRead(statusA)) return; // Already logged. As a bit mask it would be a CYCEND and a blackout

        // ZXV first: PERIOD is overwritten every cycle, the energy registers are not
        if (statusA & (1 << IRQSTATA_ZXV_BIT)) {
            statistics.ade7953ZxInterrupts++;
            _handleZxvInterrupt();
            _trackVoltageEvent();
        }

        // ZXTO next: grid-loss precursor (no zero crossings within the configured
        // timeout), serviced ahead of routine CYCEND/RESET/CRC bookkeeping.
        if (statusA & (1 << IRQSTATA_ZXTO_BIT)) {
            statistics.ade7953ZxtoInterrupts++;
            _handleZxtoInterrupt();
            VoltageEvents::Event event;
            if (VoltageEvents::onSupplyLost(_voltageEvents, event)) _reportVoltageEvent(event);
        }

        if (statusA & (1 << IRQSTATA_SAG_BIT)) _handleVoltageThresholdInterrupt(VoltageEvents::Kind::DIP);
        if (statusA & (1 << IRQSTATA_OV_BIT)) _handleVoltageThresholdInterrupt(VoltageEvents::Kind::SWELL);

        if (statusA & (1 << IRQSTATA_CYCEND_BIT)) {
            _handleCycendInterrupt(linecycUnix);
        }

        if (statusA & (1 << IRQSTATA_RESET_BIT)) {
            _handleResetInterrupt();
        }

        if (statusA & (1 << IRQSTATA_CRC_BIT)) {
            _handleCrcChangeInterrupt();
        }

        // IRQSTATA reports every event regardless of IRQENA - enable only gates the
        // physical IRQ pin, not the status bit. Restrict the check to enabled bits.
        constexpr int32_t handledIrqMask =
            (1 << IRQSTATA_ZXV_BIT) | (1 << IRQSTATA_ZXTO_BIT) |
            (1 << IRQSTATA_OV_BIT) | (1 << IRQSTATA_CYCEND_BIT) | (1 << IRQSTATA_SAG_BIT) |
            (1 << IRQSTATA_RESET_BIT) | (1 << IRQSTATA_CRC_BIT);
        int32_t enabledStatus = statusA & DEFAULT_IRQENA_REGISTER;
        if (MeterLogic::hasUnhandledIrqBits(enabledStatus, handledIrqMask)) {
            statistics.ade7953UnhandledInterrupts++;
            int32_t unhandledBits = enabledStatus & ~handledIrqMask;
            for (uint8_t bit = 0; bit < 32 && unhandledBits != 0; bit++) {
                if (unhandledBits & (1 << bit)) {
                    LOG_WARNING("Unhandled ADE7953 interrupt status: 0x%08lX | %s", statusA, _irqstataBitName(bit));
                    unhandledBits &= ~(1 << bit);
                }
            }
        }
    }

    void _handleZxvInterrupt()
    {
        // One PERIOD read + integer EMA update; out-of-range reads are discarded inside update()
        GridFrequency::update(_gridFreqEma, _gridFreqCfg, _readPeriod());
    }

    void _attachInterruptHandler() {
        // Detach only if already attached (avoid priting error)
        if (_meterReadingTaskHandle != NULL) _detachInterruptHandler();
        attachInterrupt(digitalPinToInterrupt(_interruptPin), _isrHandler, FALLING);
    }

    void _detachInterruptHandler() {
        detachInterrupt(digitalPinToInterrupt(_interruptPin));
    }

    void _isrHandler()
    {
        BaseType_t xHigherPriorityTaskWoken = pdFALSE;
        statistics.ade7953TotalInterrupts++;
        // Nothing else here: with ZXV the IRQ fires every line cycle, so any state
        // touched here would be clobbered mid-linecyc (see _handleInterrupt).

        // Signal the task to handle the interrupt - let the task determine the cause
        if (_ade7953InterruptSemaphore != NULL) {
            xSemaphoreGiveFromISR(_ade7953InterruptSemaphore, &xHigherPriorityTaskWoken);
            if (xHigherPriorityTaskWoken == pdTRUE) portYIELD_FROM_ISR();
        }
    }

    void _handleCycendInterrupt(uint64_t linecycUnix) {
        LOG_VERBOSE("Line cycle end detected on Channel A");
        statistics.ade7953TotalHandledInterrupts++;

        // Copy before the check: setSampleTime sets _windowsToIgnore before the new length, so a reading that
        // passes the check has the length its energy was measured with
        _readingWindowHours = _windowHours;
        if (_windowsToIgnore > 0) {
            _windowsToIgnore = _windowsToIgnore - 1;
            _hasToSkipReading = true;
            return;
        }

        bool isMuxSwitched = false;
        if (_hasToSkipReading) {
            // First window after a mux switch: it spans the channel transition, so it is
            // contaminated. We simply skip it - the next CYCEND overwrites the register with a
            // clean full window on the settled channel (no reset read needed; with RSTREAD off
            // the register is non-destructive and auto-latches per window).
            LOG_VERBOSE("Skipping contaminated post-switch window for Channel B (channel %lu)", _currentChannel);
            // Normally the switch is one window old by now. When it came late, the window now opening may
            // still hold part of the previous channel: skip that one too.
            _hasToSkipReading = millis64() - _muxSwitchMillis < _sampleTime / 2;
        } else {
            // Next linecyc we skip since we changed channel
            _hasToSkipReading = true;

            // Since the data is frozen anyway, we can first retrieve the waveform, then the channel reading
            if (_captureState == CaptureState::ARMED && _currentChannel == _captureRequestedChannel) {
                LOG_DEBUG("Matched requested channel %u. Starting waveform capture via polling", _currentChannel);
                
                _captureChannel = _currentChannel;
                _captureSampleCount = 0;
                _captureStartUnixMillis = CustomTime::getUnixTimeMilliseconds();
                _captureStartMicros = micros64();
                _captureState = CaptureState::CAPTURING;
                
                // Immediately start polling for waveform samples
                _pollWaveformSamples();
            }
            
            // Process current channel (if active)
            bool readOk = true;
            if (_currentChannel != INVALID_CHANNEL) {
                readOk = _processChannelReading(_currentChannel, linecycUnix);
            }

            // Fix for issue #149: refund the WDRR deficit decremented at selection
            // time when the reading was actually discarded. Without this, a channel
            // stuck in a discard loop drifts ever-more-negative in the deficit array
            // and starves out of the scheduler. Channel 0 is not in the rotation, so
            // skip it. Matches the existing mutex-free access pattern on _channelDeficit[].
            if (!readOk && _currentChannel != INVALID_CHANNEL && _currentChannel > 0) {
                _channelDeficit[_currentChannel] += 1.0f;
            }

            // Thanks to the linecyc approach, the data in the ADE7953 is "frozen"
            // until the next linecyc interrupt is received, which allows us to switch to the
            // next channel after we've completely read what we need to read (and in any case, the
            // next reading will be purged)

            // Skip channel switching during OTA to avoid timing issues from CPU starvation
            if (!Update.isRunning()) {
                _currentChannel = _findNextActiveChannel(_currentChannel);

                // Channel 0 is the direct ADE7953 input (not routed through the mux). So it will never be chosen as actual _currentChannel value
                // For channels 1+, look up the physical mux channel via muxChannelMap
                // (logical index _currentChannel - 1 → physical Y-channel on the 74HC4067).
                if (_currentChannel != INVALID_CHANNEL) Multiplexer::setChannel(globalHwProfile->muxChannelMap[_currentChannel - 1]);
                isMuxSwitched = true;
            } else {
                LOG_DEBUG("OTA in progress, skipping channel switching to avoid timing issues");
            }
        }
        
        // Check for channel 0 waveform capture separately (channel 0 doesn't go through multiplexer rotation)
        // Channel 0 is always active and processed on every CYCEND, so we check for armed state here
        if (_captureState == CaptureState::ARMED && _captureRequestedChannel == 0) {
            LOG_DEBUG("Starting waveform capture for channel 0 via polling");
            
            _captureChannel = 0;
            _captureSampleCount = 0;
            _captureStartUnixMillis = CustomTime::getUnixTimeMilliseconds();
            _captureStartMicros = micros64();
            _captureState = CaptureState::CAPTURING;
            
            // Immediately start polling for waveform samples
            _pollWaveformSamples();
        }
        
        // Always process channel 0 as it is on a separate ADE7953 channel
        if (_processChannelReading(0, linecycUnix)) _updateVoltageReference();

        // Taken last, so a CYCEND that came meanwhile always finds a recent switch
        if (isMuxSwitched) _muxSwitchMillis = millis64();

        // Setup phase check: closes its minutes on the monotonic clock (setup must not wait for NTP)
        SetupCheck::onTick(millis64());
    }

    void _pollWaveformSamples() { // TODO: this could become something related to a websocket for real time visualization and similar
        // This function performs tight polling of instantaneous waveform registers with zero-crossing detection
        // to ensure capture of complete cycles only. We start on a positive-going voltage zero crossing and
        // stop after detecting the Nth positive-going zero crossing.
        // Called from CYCEND interrupt context - we are sure we are in a "clean" state (no multiplexer switching)
        
        Ade7953Channel ade7953Channel = (_captureChannel == 0) ? Ade7953Channel::A : Ade7953Channel::B;
        
        // State machine for zero-crossing detection
        enum class CapturePhase {
            WAIT_FOR_START_CROSSING,  // Wait for initial positive-going zero crossing
            CAPTURING,                 // Actively capturing samples
        };
        
        CapturePhase phase = CapturePhase::WAIT_FOR_START_CROSSING;
        int32_t previousVoltage = 0;
        uint8_t zeroCrossingCount = 0;
        const uint8_t targetCrossings = WAVEFORM_CYCLES_TO_CAPTURE; // Each positive crossing = 1 cycle start
        
        uint32_t loops = 0;
        uint32_t samplesBeforeStart = 0;
        
        while (loops < MAX_LOOP_ITERATIONS) {
            uint64_t currentMicros = micros64();
            loops++;
            
            // Safety timeout
            if (currentMicros - _captureStartMicros >= WAVEFORM_CAPTURE_MAX_DURATION_MICROS) {
                char captureDurHuman[DURATION_FORMAT_BUFFER_SIZE];
                DurationFormat::humanizeDuration((currentMicros - _captureStartMicros) / 1000, captureDurHuman, sizeof(captureDurHuman));
                LOG_WARNING("Waveform capture timeout after %s, captured %u samples with %u zero crossings",
                    captureDurHuman, _captureSampleCount, zeroCrossingCount);
                break;
            }
            
            // Read instantaneous voltage
            int32_t currentVoltage = _readVoltageInstantaneous();
            
            bool positiveZeroCrossing = (previousVoltage < 0 && currentVoltage >= 0);
            
            if (phase == CapturePhase::WAIT_FOR_START_CROSSING) {
                samplesBeforeStart++;
                
                if (positiveZeroCrossing) {
                    phase = CapturePhase::CAPTURING;
                    zeroCrossingCount = 1; // First crossing detected
                    _captureStartMicros = currentMicros; // Reset start time to actual capture start
                    LOG_VERBOSE("Starting capture at positive zero crossing (after %u samples)", samplesBeforeStart);
                }
                
                previousVoltage = currentVoltage;
                continue; // Don't store samples until we start
            }
            
            // CAPTURING phase - store samples
            if (_captureSampleCount < WAVEFORM_BUFFER_SIZE) {
                _voltageWaveformBuffer[_captureSampleCount] = currentVoltage;
                _currentWaveformBuffer[_captureSampleCount] = _readCurrentInstantaneous(ade7953Channel);
                _microsWaveformBuffer[_captureSampleCount] = currentMicros - _captureStartMicros;
                _captureSampleCount++;
            } else {
                LOG_WARNING("Buffer full before completing cycles, stopping");
                break;
            }
            
            // Check for additional zero crossings during capture
            if (positiveZeroCrossing) {
                zeroCrossingCount++;
                LOG_VERBOSE("Zero crossing %u detected at sample %u", zeroCrossingCount, _captureSampleCount);
                
                // Stop after capturing targetCrossings + 1 crossings
                // (start crossing + N complete cycles = N+1 crossings total)
                if (zeroCrossingCount >= targetCrossings + 1) {
                    LOG_DEBUG("Captured %u complete cycles, stopping", WAVEFORM_CYCLES_TO_CAPTURE);
                    break;
                }
            }
            
            previousVoltage = currentVoltage;
        }
        
        uint64_t totalDurationMs = (micros64() - _captureStartMicros) / 1000;
        
        _captureState = CaptureState::COMPLETE;
        char captureDurHuman[DURATION_FORMAT_BUFFER_SIZE];
        DurationFormat::humanizeDuration(totalDurationMs, captureDurHuman, sizeof(captureDurHuman));
        LOG_INFO("Waveform capture complete for channel %u: %u samples in %s with %u zero crossings",
            _captureChannel, _captureSampleCount, captureDurHuman, zeroCrossingCount);
    }

    void _handleCrcChangeInterrupt() {
        if (_hasConfigurationChanged) { // We were expecting this change, thus no need to log a warning
            _hasConfigurationChanged = false; // Reset the flag
            LOG_DEBUG("Expected configuration change detected");
        } else {
            LOG_WARNING("Unexpected configuration change detected - this may indicate a device issue");
        }
    }

    void _handleResetInterrupt() {
        // This should never happen unless a powerful power drop occurs (which would likely reset also the ESP32)
        LOG_WARNING("TO BE IMPLEMENTED: ADE7953 reset interrupt detected - reinitializing device");
    }

    // Deliberately bypasses IssueRegistry: going through it would add a task hop
    // and mutex-guarded evaluation of unrelated codes, pure latency on a path
    // racing the backup capacitor. Uses the already-cached voltage (no SPI read)
    // for the same reason.
    void _handleZxtoInterrupt() {
        uint64_t nowMs = millis64();
        bool suppressed = (_zxtoLastTriggerMs != 0) && ((nowMs - _zxtoLastTriggerMs) < ADE7953_ZXTO_SUPPRESS_MS);

        if (suppressed) {
            #ifdef ENV_DEV // Bench boards often run with no voltage input connected: keep this out of the DEBUG stream
            LOG_VERBOSE("Blackout still ongoing (suppressed, %llums since last alert, count=%llu)",
                       (unsigned long long)(nowMs - _zxtoLastTriggerMs), statistics.ade7953ZxtoInterrupts);
            #else
            LOG_DEBUG("Blackout still ongoing (suppressed, %llums since last alert, count=%llu)",
                       (unsigned long long)(nowMs - _zxtoLastTriggerMs), statistics.ade7953ZxtoInterrupts);
            #endif
            return;
        }

        _zxtoLastTriggerMs = nowMs;

        if (!globalCommunityMode) {
            AlarmEntry alarm;
            generateHexToken(alarm.eventId, sizeof(alarm.eventId));
            snprintf(alarm.type, sizeof(alarm.type), "zero_crossing_timeout");
            alarm.unixTimeMs = CustomTime::getUnixTimeMilliseconds();
            Mqtt::pushAlarm(alarm);
        }

        LOG_ERROR("Blackout detected: grid power lost (count=%llu, last known voltage=%.1fV)",
                  statistics.ade7953ZxtoInterrupts, _v1Voltage);
    }

    void _handleVoltageThresholdInterrupt(VoltageEvents::Kind kind) {
        // OV comes again on every peak. Without a reference the peak register belongs to the window that makes one
        if (_voltageEvents.isOpen || _voltageEvents.nominal == 0) return;
        _readAndResetVoltagePeak();
        const uint64_t nowMs = millis64();
        // SAG comes at the end of the half line cycle that was too low
        const uint64_t startMs = kind == VoltageEvents::Kind::DIP ? nowMs - 500 * ADE7953_SAGCYC_VALUE / _lineFrequency : nowMs;
        VoltageEvents::onInterrupt(_voltageEvents, kind, startMs, nowMs);
    }

    void _trackVoltageEvent() {
        if (!_voltageEvents.isOpen) return;
        const int32_t peak = _readAndResetVoltagePeak();
        if (_isFailedRead(peak)) return;

        VoltageEvents::Event event;
        if (VoltageEvents::onCycle(_voltageEvents, (uint32_t)peak, millis64(), event)) _reportVoltageEvent(event);
    }

    void _reportVoltageEvent(const VoltageEvents::Event& event) {
        const uint64_t nowMs = millis64();
        const bool isDip = event.kind == VoltageEvents::Kind::DIP;
        if (isDip) statistics.voltageDips++;
        else statistics.voltageSwells++;
        if (!VoltageEvents::takeLog(_voltageEventLogs, nowMs)) return;

        const uint64_t startUnixMs = CustomTime::getUnixTimeMilliseconds() - (nowMs - event.startMs);
        // Not on the alarm topic: the cloud takes any alarm near a disconnection for a loss of supply
        if (event.voltage > 0.0f) {
            LOG_INFO("Voltage %s: start %llu, duration %lu ms, about %.0f V (%.0f%% of %u V, from the waveform peak)",
                     isDip ? "dip" : "swell", startUnixMs, event.durationMs, event.voltage, 100.0f * event.voltage / event.nominal, event.nominal);
        } else {
            LOG_INFO("Voltage dip: start %llu, duration %lu ms, too short to measure (under %.0f%% of %u V, from the waveform peak)",
                     startUnixMs, event.durationMs, 100.0f * VoltageEvents::DIP_RATIO, event.nominal);
        }
    }

    void _updateVoltageReference() {
        const int32_t peak = _voltageEvents.isOpen ? 0 : _readAndResetVoltagePeak(); // While open, the register belongs to the event
        if (_isFailedRead(peak)) return;

        VoltageEvents::Thresholds thresholds;
        if (!VoltageEvents::onWindow(_voltageEvents, _v1Voltage, (uint32_t)peak, _nominalVoltage, thresholds)) return;
        writeRegister(SAGLVL_32, BIT_32, (int32_t)thresholds.dip);
        writeRegister(OVLVL_32, BIT_32, (int32_t)thresholds.swell);
        LOG_DEBUG("Voltage dip and swell thresholds set for %u V nominal", _voltageEvents.nominal);
    }

    // Tasks
    // =====

    void _startMeterReadingTask() {
        if (_meterReadingTaskHandle != NULL) {
            LOG_DEBUG("ADE7953 meter reading task is already running");
            return;
        }

        // Create interrupt semaphore if not exists
        if (_ade7953InterruptSemaphore == NULL) {
            _ade7953InterruptSemaphore = xSemaphoreCreateBinary();
            if (_ade7953InterruptSemaphore == NULL) {
                LOG_ERROR("Failed to create ADE7953 interrupt semaphore");
                return;
            }
        }

        // Attach interrupt handler
        _attachInterruptHandler();
        
        LOG_DEBUG("Starting ADE7953 meter reading task with %d bytes stack", ADE7953_METER_READING_TASK_STACK_SIZE);

        BaseType_t result = xTaskCreate(
            _meterReadingTask, 
            ADE7953_METER_READING_TASK_NAME, 
            ADE7953_METER_READING_TASK_STACK_SIZE, 
            nullptr, 
            ADE7953_METER_READING_TASK_PRIORITY, 
            &_meterReadingTaskHandle);
        
        if (result != pdPASS) {
            LOG_ERROR("Failed to create ADE7953 meter reading task");
            _meterReadingTaskHandle = NULL;
        }
    }

    void _stopMeterReadingTask() {
        // Detach interrupt handler
        _detachInterruptHandler();
        
        // Stop task gracefully using utils function
        stopTaskGracefully(&_meterReadingTaskHandle, "ADE7953 meter reading task");
        
        // Clean up semaphore
        if (_ade7953InterruptSemaphore != NULL) {
            vSemaphoreDelete(_ade7953InterruptSemaphore);
            _ade7953InterruptSemaphore = NULL;
        }
    }

    void _meterReadingTask(void *parameter)
    {
        LOG_DEBUG("ADE7953 meter reading task started");
        
        _meterReadingTaskShouldRun = true;
        
        while (_meterReadingTaskShouldRun)
        {
            TASK_HEARTBEAT(_meterReadingHeartbeat);

            // Wait for interrupt signal with timeout
            if (
                _ade7953InterruptSemaphore != NULL &&
                xSemaphoreTake(_ade7953InterruptSemaphore, pdMS_TO_TICKS(ADE7953_INTERRUPT_TIMEOUT_MS + _sampleTime)) == pdTRUE
            ) {
                // One pass here can service several coalesced ISR wakeups (binary
                // semaphore); ade7953TotalInterrupts - ade7953ServicePasses is how many were coalesced away.
                statistics.ade7953ServicePasses++;

                // Grab as quickly as possible the current unix time in milliseconds
                // that refers to the "true" time at which the data is temporarily frozen in the ADE7953
                uint64_t linecycUnix = CustomTime::getUnixTimeMilliseconds();

                // Snapshot the status register once and service every pending cause
                // (ZXV and CYCEND routinely co-pend at line rate - see _handleInterrupt)
                _handleInterrupt(linecycUnix);
            } else {
                LOG_DEBUG("No ADE7953 interrupt received within timeout, checking for stop notification");
                _recordCriticalFailure();

                // Clear any interrupt flag to ensure we don't remain stuck
                readRegister(RSTIRQSTATA_32, BIT_32, false);
            }
            
            // Check for stop notification (non-blocking) - this gives immediate shutdown response
            if (ulTaskNotifyTake(pdTRUE, 0) > 0) {
                _meterReadingTaskShouldRun = false;
                break;
            }
        }

        LOG_DEBUG("ADE7953 meter reading task stopping");
        _meterReadingTaskHandle = NULL;
        vTaskDelete(NULL);
    }

    void _startEnergySaveTask() {
        if (_energySaveTaskHandle != NULL) {
            LOG_DEBUG("ADE7953 energy save task is already running");
            return;
        }

        LOG_DEBUG("Starting ADE7953 energy save task with %d bytes stack", ADE7953_ENERGY_SAVE_TASK_STACK_SIZE);

        BaseType_t result = xTaskCreate(
            _energySaveTask,
            ADE7953_ENERGY_SAVE_TASK_NAME,
            ADE7953_ENERGY_SAVE_TASK_STACK_SIZE,
            nullptr,
            ADE7953_ENERGY_SAVE_TASK_PRIORITY,
            &_energySaveTaskHandle);

        if (result != pdPASS) {
            LOG_ERROR("Failed to create ADE7953 energy save task");
            _energySaveTaskHandle = NULL;
        }
    }

    void _stopEnergySaveTask() {
        stopTaskGracefully(&_energySaveTaskHandle, "ADE7953 energy save task");
    }

    void _energySaveTask(void* parameter) {
        LOG_DEBUG("ADE7953 energy save task started");

        _energySaveTaskShouldRun = true;
        while (_energySaveTaskShouldRun) {
            TASK_HEARTBEAT(_energySaveHeartbeat);

            for (uint8_t i = 0; i < globalHwProfile->totalChannelCount; i++) {
                if (isChannelActive(i)) _saveEnergyToPreferences(i);
            }

            // Drain pending polarity-flip persistence (queued by the meter task, which
            // hands NVS writes off to this task instead of doing them inline). Test-and-clear
            // under _channelDataMutex so a concurrent re-set from the meter task lands on the
            // *next* iteration instead of being lost between the read and the false-write.
            for (uint8_t i = 0; i < globalHwProfile->totalChannelCount; i++) {
                bool drain = false;
                if (acquireMutex(&_channelDataMutex)) {
                    if (_pendingPolaritySave[i]) {
                        _pendingPolaritySave[i] = false;
                        drain = true;
                    }
                    releaseMutex(&_channelDataMutex);
                }
                if (drain) _saveChannelDataToPreferences(i);
            }

            // A raised NTP time floor: its NVS write is shallower than the channel save above
            CustomTime::persistPendingFloor();

            // Resolve unset start-measuring timestamps: the first time the clock is
            // synced while a channel's value is still 0, set it to now. Covers a fresh channel, a
            // reset, and (once, on upgrade) an existing device that never had this field before.
            // Not gated by isChannelActive - unlike the energy-save loop above - so a disabled
            // channel never gets stuck at 0 forever.
            if (CustomTime::isTimeSynched()) {
                uint64_t nowMs = CustomTime::getUnixTimeMilliseconds();
                for (uint8_t i = 0; i < globalHwProfile->totalChannelCount; i++) {
                    bool resolve = false;
                    if (acquireMutex(&_channelDataMutex)) {
                        if (_channelData[i].startMeasuringUnixTimeMs == 0) {
                            _channelData[i].startMeasuringUnixTimeMs = nowMs;
                            resolve = true;
                        }
                        releaseMutex(&_channelDataMutex);
                    }
                    if (resolve) {
                        _saveChannelDataToPreferences(i);
                        LOG_INFO("Channel %u startMeasuringUnixTimeMs resolved from unset to %llu", i, nowMs);
                    }
                }
            }

            if (ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(SAVE_ENERGY_INTERVAL)) > 0) {
                _energySaveTaskShouldRun = false;
                break;
            }
        }

        LOG_DEBUG("ADE7953 energy save task stopping");
        _energySaveTaskHandle = NULL;
        vTaskDelete(NULL);
    }

    void _startGridSamplerTask() {
        if (_gridSamplerTaskHandle != NULL) {
            LOG_DEBUG("ADE7953 grid sampler task is already running");
            return;
        }

        LOG_DEBUG("Starting ADE7953 grid sampler task with %d bytes stack", ADE7953_GRID_SAMPLER_TASK_STACK_SIZE);

        BaseType_t result = xTaskCreate(
            _gridSamplerTask,
            ADE7953_GRID_SAMPLER_TASK_NAME,
            ADE7953_GRID_SAMPLER_TASK_STACK_SIZE,
            nullptr,
            ADE7953_GRID_SAMPLER_TASK_PRIORITY,
            &_gridSamplerTaskHandle);

        if (result != pdPASS) {
            LOG_ERROR("Failed to create ADE7953 grid sampler task");
            _gridSamplerTaskHandle = NULL;
        }
    }

    void _stopGridSamplerTask() {
        stopTaskGracefully(&_gridSamplerTaskHandle, "ADE7953 grid sampler task");
    }

    void _gridSamplerTask(void* parameter) {
        LOG_DEBUG("ADE7953 grid sampler task started");

        // Freshness gate: only emit if the EMA advanced since the last point
        uint32_t lastSeenUpdateCount = 0;

        _gridSamplerTaskShouldRun = true;
        while (_gridSamplerTaskShouldRun) {
            TASK_HEARTBEAT(_gridSamplerHeartbeat);

            // Sleep to the next absolute .000/.500 wall-clock boundary, re-derived
            // from the clock each iteration so drift never accumulates and NTP
            // steps self-heal. Points always carry the true read time.
            uint64_t now = CustomTime::getUnixTimeMilliseconds();
            uint32_t delayMs = GRID_SAMPLE_INTERVAL_MS - (uint32_t)(now % GRID_SAMPLE_INTERVAL_MS);
            if (delayMs < GRID_SAMPLE_MIN_DELAY_MS) delayMs += GRID_SAMPLE_INTERVAL_MS;

            // The aligned sleep doubles as the stop-notification wait
            if (ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(delayMs)) > 0) {
                _gridSamplerTaskShouldRun = false;
                break;
            }

            // Gates: a failed gate skips the tick, leaving a real timestamp gap
            if (!Mqtt::getSendGridData()) continue;
            if (!CustomTime::isTimeSynched()) continue;
            uint32_t updateCount = _gridFreqEma.updateCount;
            if (updateCount == lastSeenUpdateCount) continue; // EMA frozen (no ZXV since last emit)
            lastSeenUpdateCount = updateCount;

            // Cached V1 RMS voltage (at most ~_sampleTime old); aligned float
            // read is atomic, keeping the sampler off the SPI bus
            PayloadGridPoint point(
                CustomTime::getUnixTimeMilliseconds(),
                getGridFrequency(),
                _v1Voltage
            );
            Mqtt::pushGrid(point);
        }

        LOG_DEBUG("ADE7953 grid sampler task stopping");
        _gridSamplerTaskHandle = NULL;
        vTaskDelete(NULL);
    }

    void _startHourlyCsvSaveTask() {
        if (_hourlyCsvSaveTaskHandle != NULL) {
            LOG_DEBUG("ADE7953 hourly CSV save task is already running");
            return;
        }

        LOG_DEBUG("Starting ADE7953 hourly CSV save task with %d bytes stack", ADE7953_HOURLY_CSV_SAVE_TASK_STACK_SIZE);

        BaseType_t result = xTaskCreate(
            _hourlyCsvSaveTask,
            ADE7953_HOURLY_CSV_SAVE_TASK_NAME,
            ADE7953_HOURLY_CSV_SAVE_TASK_STACK_SIZE,
            nullptr,
            ADE7953_HOURLY_CSV_SAVE_TASK_PRIORITY,
            &_hourlyCsvSaveTaskHandle);

        if (result != pdPASS) {
            LOG_ERROR("Failed to create ADE7953 hourly CSV save task");
            _hourlyCsvSaveTaskHandle = NULL;
        }
    }

    void _stopHourlyCsvSaveTask() {
        stopTaskGracefully(&_hourlyCsvSaveTaskHandle, "ADE7953 hourly CSV save task");
    }

    void _hourlyCsvSaveTask(void* parameter) {
        LOG_DEBUG("ADE7953 hourly CSV save task started");

        // Wait INDEFINITELY for time sync before attempting migration as saving daily data does not 
        // make sense without correct timestamps
        while (!CustomTime::isTimeSynched()) {
            LOG_DEBUG("Waiting for time sync to continue with CSV migration on startup");
            delay(10000);
        }

        // Check again just to be sure..
        if (!CustomTime::isTimeSynched()) {
            LOG_WARNING("Time not synchronized after timeout, skipping CSV migration on startup");
        } else {
            // Step 1: Migrate existing files from /energy/ to /energy/daily/ (one-time migration for existing devices)
            migrateEnergyFilesToDailyFolder();
            
            // Step 2: Compress any uncompressed CSV files in daily folder (excluding today's)
            char dateIso[TIMESTAMP_BUFFER_SIZE];
            CustomTime::getCurrentDateIso(dateIso, sizeof(dateIso));
            char excludeFilepath[NAME_BUFFER_SIZE + sizeof(ENERGY_CSV_DAILY_PREFIX) + 1];
            snprintf(excludeFilepath, sizeof(excludeFilepath), "%s/%s", ENERGY_CSV_DAILY_PREFIX, dateIso);
            
            LOG_DEBUG("Migrating the CSV files, excluding prefix of %s", excludeFilepath);
            migrateCsvToGzip(ENERGY_CSV_DAILY_PREFIX, excludeFilepath);
            
            // Step 3: Get current date info for consolidation
            char currentYearMonth[8]; // YYYY-MM
            snprintf(currentYearMonth, sizeof(currentYearMonth), "%.7s", dateIso); // First 7 chars of YYYY-MM-DD
            char currentYear[5]; // YYYY
            snprintf(currentYear, sizeof(currentYear), "%.4s", dateIso); // First 4 chars
            
            // Step 4: Consolidate daily files from previous months (no exclusion needed - full month)
            // Collect unique months first to avoid redundant consolidation calls
            std::set<std::string> monthsToConsolidate;
            File dailyDir = LittleFS.open(ENERGY_CSV_DAILY_PREFIX);
            if (dailyDir) {
                File file = dailyDir.openNextFile();
                uint32_t loops = 0;
                while (file && loops < MAX_LOOP_ITERATIONS) {
                    loops++;
                    const char* filename = file.name();
                    // Check for files like YYYY-MM-DD.csv.gz from previous months
                    if (endsWith(filename, ".csv.gz") && strlen(filename) >= 10) {
                        char fileMonth[8];
                        snprintf(fileMonth, sizeof(fileMonth), "%.7s", filename);
                        if (strcmp(fileMonth, currentYearMonth) < 0) {
                            monthsToConsolidate.insert(std::string(fileMonth));
                        }
                    }
                    file.close();
                    file = dailyDir.openNextFile();
                }
                dailyDir.close();
            }
            for (const auto& month : monthsToConsolidate) {
                LOG_DEBUG("Consolidating daily files from previous month: %s", month.c_str());
                consolidateDailyFilesToMonthly(month.c_str(), nullptr);
            }
            
            // Step 5: Consolidate daily files from current month (excluding today)
            // This consolidates all past days of the current month into the monthly archive
            LOG_DEBUG("Consolidating current month %s daily files (excluding today %s)", currentYearMonth, dateIso);
            consolidateDailyFilesToMonthly(currentYearMonth, dateIso);
            
            // Step 6: Consolidate monthly files from previous years into yearly archives
            // Collect unique years first to avoid redundant consolidation calls
            std::set<std::string> yearsToConsolidate;
            File monthlyDir = LittleFS.open(ENERGY_CSV_MONTHLY_PREFIX);
            if (monthlyDir) {
                File file = monthlyDir.openNextFile();
                uint32_t loops = 0;
                while (file && loops < MAX_LOOP_ITERATIONS) {
                    loops++;
                    const char* filename = file.name();
                    // Check for files like YYYY-MM.csv.gz from previous years
                    if (endsWith(filename, ".csv.gz") && strlen(filename) >= 7) {
                        char fileYear[5];
                        snprintf(fileYear, sizeof(fileYear), "%.4s", filename);
                        if (strcmp(fileYear, currentYear) < 0) {
                            yearsToConsolidate.insert(std::string(fileYear));
                        }
                    }
                    file.close();
                    file = monthlyDir.openNextFile();
                }
                monthlyDir.close();
            }
            for (const auto& year : yearsToConsolidate) {
                LOG_DEBUG("Consolidating monthly files from previous year: %s", year.c_str());
                consolidateMonthlyFilesToYearly(year.c_str(), nullptr);
            }
            
            // Step 7: Consolidate monthly files from current year (excluding current month)
            // This consolidates all past months of the current year into the yearly archive
            LOG_DEBUG("Consolidating current year %s monthly files (excluding %s)", currentYear, currentYearMonth);
            consolidateMonthlyFilesToYearly(currentYear, currentYearMonth);
        }

        _hourlyCsvSaveTaskShouldRun = true;
        while (_hourlyCsvSaveTaskShouldRun) {
            TASK_HEARTBEAT(_hourlyCsvHeartbeat);

            // Calculate milliseconds until next hour using CustomTime
            uint64_t msUntilNextHour = CustomTime::getMillisecondsUntilNextHour();
            char msUntilNextHourHuman[DURATION_FORMAT_BUFFER_SIZE];
            DurationFormat::humanizeDuration(msUntilNextHour, msUntilNextHourHuman, sizeof(msUntilNextHourHuman));
            LOG_DEBUG("Waiting for %s until next hour to save the hourly energy", msUntilNextHourHuman);

            // Wait for the calculated time or stop notification
            if (ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS((uint32_t)msUntilNextHour)) > 0) { // Needs to be casted to uint32_t otherwise it will crash
                _hourlyCsvSaveTaskShouldRun = false;
                break;
            }
            
            // Only save if we're still running and within tolerance of hourly save time
            if (_hourlyCsvSaveTaskShouldRun)
            {
                if (CustomTime::isTimeSynched())
                {
                    if (CustomTime::isNowCloseToHour())
                    {
                        LOG_DEBUG("Time is close to the hour, saving hourly energy data");
                        _saveHourlyEnergyToCsv();

                        // If this save corresponds to the first hour of the new day (HH == 00),
                        // compress the previous day's CSV (yesterday) and consolidate into monthly archive.
                        if (CustomTime::isNowHourZero()) {
                            LOG_DEBUG("Timestamp is at hour 00: trigger compression and consolidation of yesterday's CSV");

                            // Create filename for yesterday's CSV file (UTC date)
                            char yesterdayIso[TIMESTAMP_BUFFER_SIZE];
                            CustomTime::getDateIsoOfNearestHour(yesterdayIso, sizeof(yesterdayIso), -1);
                            char filepath[NAME_BUFFER_SIZE + sizeof(ENERGY_CSV_DAILY_PREFIX) + 4];
                            snprintf(filepath, sizeof(filepath), "%s/%s.csv", ENERGY_CSV_DAILY_PREFIX, yesterdayIso);

                            if (compressFile(filepath)) {
                                LOG_DEBUG("Successfully compressed yesterday's CSV: %s", filepath);
                                
                                // Get today's date to exclude from consolidation
                                char todayIso[TIMESTAMP_BUFFER_SIZE];
                                CustomTime::getDateIsoOfNearestHour(todayIso, sizeof(todayIso));
                                
                                // Check if we crossed a month boundary (if today is day 01, yesterday was last day of prev month)
                                if (todayIso[8] == '0' && todayIso[9] == '1') {
                                    // Today is day 01, so yesterday was the last day of the previous month
                                    // Consolidate all daily files from the previous month (no exclusion)
                                    char prevMonth[8];
                                    snprintf(prevMonth, sizeof(prevMonth), "%.7s", yesterdayIso);
                                    LOG_DEBUG("Month boundary crossed, consolidating all daily files for %s", prevMonth);
                                    consolidateDailyFilesToMonthly(prevMonth, nullptr);
                                    
                                    // After monthly consolidation, consolidate into yearly archive (excluding current month)
                                    char currentYear[5];
                                    snprintf(currentYear, sizeof(currentYear), "%.4s", todayIso);
                                    char currentMonth[8];
                                    snprintf(currentMonth, sizeof(currentMonth), "%.7s", todayIso);
                                    
                                    // Check if we also crossed a year boundary (if today is Jan 01)
                                    if (todayIso[5] == '0' && todayIso[6] == '1') {
                                        // Today is January, so consolidate all monthly files from previous year (no exclusion)
                                        char prevYear[5];
                                        snprintf(prevYear, sizeof(prevYear), "%.4s", yesterdayIso);
                                        LOG_DEBUG("Year boundary crossed, consolidating all monthly files for %s", prevYear);
                                        consolidateMonthlyFilesToYearly(prevYear, nullptr);
                                    } else {
                                        // Same year - consolidate the previous month into the yearly archive
                                        LOG_DEBUG("Consolidating monthly files into yearly archive for %s (excluding %s)", currentYear, currentMonth);
                                        consolidateMonthlyFilesToYearly(currentYear, currentMonth);
                                    }
                                } else {
                                    // Same month - consolidate yesterday into current month's archive (excluding today)
                                    char currentMonth[8];
                                    snprintf(currentMonth, sizeof(currentMonth), "%.7s", todayIso);
                                    LOG_DEBUG("Consolidating yesterday's data into monthly archive for %s", currentMonth);
                                    consolidateDailyFilesToMonthly(currentMonth, todayIso);
                                }
                            } else {
                                LOG_ERROR("Failed to compress yesterday's CSV: %s", filepath);
                            }
                        }
                    }
                    else
                    {
                        LOG_DEBUG("Not close to the hour, skipping hourly energy save");
                    }
                }
            }
        }

        LOG_DEBUG("ADE7953 hourly CSV save task stopping");
        _hourlyCsvSaveTaskHandle = NULL;
        vTaskDelete(NULL);
    }

    // History clear task - offloads heavy file I/O from HTTP handlers
    // ==============================================================

    void _spawnHistoryClearTask(uint8_t channelIndex) {
        // Lazy-init the mutex that serializes concurrent clear operations
        if (_historyClearMutex == NULL) {
            _historyClearMutex = xSemaphoreCreateMutex();
            if (_historyClearMutex == NULL) {
                LOG_ERROR("Failed to create history clear mutex");
                return;
            }
        }

        // Allocate channel index on heap to pass to task
        uint8_t* channelIndexPtr = (uint8_t*)malloc(sizeof(uint8_t));
        if (channelIndexPtr == NULL) {
            LOG_ERROR("Failed to allocate memory for history clear task parameter");
            return;
        }
        *channelIndexPtr = channelIndex;

        BaseType_t result = xTaskCreate(
            _historyClearTask,
            ADE7953_HISTORY_CLEAR_TASK_NAME,
            ADE7953_HISTORY_CLEAR_TASK_STACK_SIZE,
            channelIndexPtr,  // Pass channel index as parameter
            ADE7953_HISTORY_CLEAR_TASK_PRIORITY,
            NULL);  // No need to track the task handle

        if (result != pdPASS) {
            LOG_ERROR("Failed to spawn history clear task");
            free(channelIndexPtr);
        } else {
            LOG_DEBUG("Spawned history clear task for %s",
                channelIndex == CLEAR_ALL_CHANNELS_SENTINEL ? "all channels" : String(channelIndex).c_str());
        }
    }

    void _clearAllHistoricalData() {
        LOG_DEBUG("Clearing all historical energy data...");
        const char* energyDirs[] = { ENERGY_CSV_DAILY_PREFIX, ENERGY_CSV_MONTHLY_PREFIX, ENERGY_CSV_YEARLY_PREFIX, ENERGY_CSV_PREFIX };
        for (const char* dirPath : energyDirs) {
            if (!LittleFS.exists(dirPath)) continue;

            File root = LittleFS.open(dirPath);
            if (!root) continue;

            File file = root.openNextFile();
            uint32_t loops = 0;
            while (file && loops < MAX_LOOP_ITERATIONS) {
                loops++;
                if (!file.isDirectory() && (strstr(file.name(), ".csv.gz") || strstr(file.name(), ".csv"))) {
                    char fullPathFile[NAME_BUFFER_SIZE];
                    snprintf(fullPathFile, sizeof(fullPathFile), "%s/%s", dirPath, file.name());
                    file.close();
                    LittleFS.remove(fullPathFile);
                    LOG_DEBUG("Removed energy CSV file: %s", fullPathFile);
                } else {
                    file.close();
                }
                file = root.openNextFile();
            }
            root.close();
        }
        LOG_INFO("Cleared all historical energy data");
    }

    void _historyClearTask(void* parameter) {
        // Retrieve channel index from parameter
        uint8_t* channelIndexPtr = (uint8_t*)parameter;
        if (channelIndexPtr == NULL) {
            LOG_ERROR("History clear task received NULL parameter");
            vTaskDelete(NULL);
            return;
        }

        uint8_t channelIndex = *channelIndexPtr;
        free(channelIndexPtr);  // Free the allocated memory

        // Serialize: GzUnpacker uses global static state (uzLibDecompressor),
        // so concurrent decompression operations will corrupt memory.
        if (xSemaphoreTake(_historyClearMutex, pdMS_TO_TICKS(60000)) != pdTRUE) {
            LOG_WARNING("History clear timed out waiting for mutex, skipping");
            vTaskDelete(NULL);
            return;
        }

        // Perform the clearing operation
        if (channelIndex == CLEAR_ALL_CHANNELS_SENTINEL) {
            _clearAllHistoricalData();
            OfflineEnergy::clear();
        } else {
            _clearChannelHistoricalData(channelIndex);
        }

        xSemaphoreGive(_historyClearMutex);
        LOG_DEBUG("History clear task completed");
        vTaskDelete(NULL);  // Task deletes itself
    }

    // Configuration management functions
    // ==================================

    void _seedConfigurationFromFactory() {
        // On provisioned devices, seed ade7953_ns from the factory namespace if ade7953_ns
        // has not been written yet. This copies factory calibration coefficients (written at
        // manufacturing) into the runtime namespace so _setConfigurationFromPreferences()
        // picks them up instead of using hardcoded defaults. User calibration changes later
        // overwrite ade7953_ns, so this seeding only happens once.
        if (globalCommunityMode) return;

        Preferences adePrefs;
        if (!adePrefs.begin(PREFERENCES_NAMESPACE_ADE7953, true)) return;

        // Try to read any value from ade7953_ns to check if it's already been seeded
        // If the value is found, it means it has already been seeded or user-calibrated
        // so we can skip seeding from factory namespace to avoid overwriting existing calibration with factory values  
        bool alreadySeeded = adePrefs.isKey(CONFIG_AV_GAIN_KEY);
        adePrefs.end();
        if (alreadySeeded) return;

        Preferences factoryPrefs;
        if (!factoryPrefs.begin(PREFERENCES_NAMESPACE_FACTORY, true)) return;

        // In theory, provisioned device should have the AV gain factory calibration value at least
        // We use it as proxy to determine if factory calibration values are present - if not, we skip
        bool hasFactoryCalibration = factoryPrefs.isKey(FACTORY_KEY_AV_GAIN);
        if (!hasFactoryCalibration) {
            factoryPrefs.end();
            LOG_WARNING("Factory calibration namespace found, but values not found, skipping ADE7953 configuration seeding");
            return;
        }

        // Read factory calibration values
        Ade7953Configuration factoryCfg;
        factoryCfg.aVGain  = factoryPrefs.getLong(FACTORY_KEY_AV_GAIN, DEFAULT_CONFIG_AV_GAIN);
        factoryCfg.aIGain  = factoryPrefs.getLong(FACTORY_KEY_AI_GAIN, DEFAULT_CONFIG_AI_GAIN);
        factoryCfg.bIGain  = factoryPrefs.getLong(FACTORY_KEY_BI_GAIN, DEFAULT_CONFIG_BI_GAIN);
        factoryCfg.aIRmsOs = factoryPrefs.getLong(FACTORY_KEY_AIRMS_OS, DEFAULT_CONFIG_AIRMS_OS);
        factoryCfg.bIRmsOs = factoryPrefs.getLong(FACTORY_KEY_BIRMS_OS, DEFAULT_CONFIG_BIRMS_OS);
        factoryCfg.aWGain  = factoryPrefs.getLong(FACTORY_KEY_AW_GAIN, DEFAULT_CONFIG_AW_GAIN);
        factoryCfg.bWGain  = factoryPrefs.getLong(FACTORY_KEY_BW_GAIN, DEFAULT_CONFIG_BW_GAIN);
        factoryCfg.aWattOs = factoryPrefs.getLong(FACTORY_KEY_AWATT_OS, DEFAULT_CONFIG_AWATT_OS);
        factoryCfg.bWattOs = factoryPrefs.getLong(FACTORY_KEY_BWATT_OS, DEFAULT_CONFIG_BWATT_OS);
        factoryCfg.aVarGain = factoryPrefs.getLong(FACTORY_KEY_AVAR_GAIN, DEFAULT_CONFIG_AVAR_GAIN);
        factoryCfg.bVarGain = factoryPrefs.getLong(FACTORY_KEY_BVAR_GAIN, DEFAULT_CONFIG_BVAR_GAIN);
        factoryCfg.aVarOs  = factoryPrefs.getLong(FACTORY_KEY_AVAR_OS, DEFAULT_CONFIG_AVAR_OS);
        factoryCfg.bVarOs  = factoryPrefs.getLong(FACTORY_KEY_BVAR_OS, DEFAULT_CONFIG_BVAR_OS);
        factoryCfg.aVaGain = factoryPrefs.getLong(FACTORY_KEY_AVA_GAIN, DEFAULT_CONFIG_AVA_GAIN);
        factoryCfg.bVaGain = factoryPrefs.getLong(FACTORY_KEY_BVA_GAIN, DEFAULT_CONFIG_BVA_GAIN);
        factoryCfg.aVaOs   = factoryPrefs.getLong(FACTORY_KEY_AVA_OS, DEFAULT_CONFIG_AVA_OS);
        factoryCfg.bVaOs   = factoryPrefs.getLong(FACTORY_KEY_BVA_OS, DEFAULT_CONFIG_BVA_OS);
        factoryCfg.phCalA  = factoryPrefs.getLong(FACTORY_KEY_PHCAL_A, DEFAULT_CONFIG_PHCAL_A);
        factoryCfg.phCalB  = factoryPrefs.getLong(FACTORY_KEY_PHCAL_B, DEFAULT_CONFIG_PHCAL_B);
        factoryPrefs.end();

        // Write to ade7953_ns so later _setConfigurationFromPreferences picks them up
        if (!adePrefs.begin(PREFERENCES_NAMESPACE_ADE7953, false)) return;
        adePrefs.putLong(CONFIG_AV_GAIN_KEY, factoryCfg.aVGain);
        adePrefs.putLong(CONFIG_AI_GAIN_KEY, factoryCfg.aIGain);
        adePrefs.putLong(CONFIG_BI_GAIN_KEY, factoryCfg.bIGain);
        adePrefs.putLong(CONFIG_AIRMS_OS_KEY, factoryCfg.aIRmsOs);
        adePrefs.putLong(CONFIG_BIRMS_OS_KEY, factoryCfg.bIRmsOs);
        adePrefs.putLong(CONFIG_AW_GAIN_KEY, factoryCfg.aWGain);
        adePrefs.putLong(CONFIG_BW_GAIN_KEY, factoryCfg.bWGain);
        adePrefs.putLong(CONFIG_AWATT_OS_KEY, factoryCfg.aWattOs);
        adePrefs.putLong(CONFIG_BWATT_OS_KEY, factoryCfg.bWattOs);
        adePrefs.putLong(CONFIG_AVAR_GAIN_KEY, factoryCfg.aVarGain);
        adePrefs.putLong(CONFIG_BVAR_GAIN_KEY, factoryCfg.bVarGain);
        adePrefs.putLong(CONFIG_AVAR_OS_KEY, factoryCfg.aVarOs);
        adePrefs.putLong(CONFIG_BVAR_OS_KEY, factoryCfg.bVarOs);
        adePrefs.putLong(CONFIG_AVA_GAIN_KEY, factoryCfg.aVaGain);
        adePrefs.putLong(CONFIG_BVA_GAIN_KEY, factoryCfg.bVaGain);
        adePrefs.putLong(CONFIG_AVA_OS_KEY, factoryCfg.aVaOs);
        adePrefs.putLong(CONFIG_BVA_OS_KEY, factoryCfg.bVaOs);
        adePrefs.putLong(CONFIG_PHCAL_A_KEY, factoryCfg.phCalA);
        adePrefs.putLong(CONFIG_PHCAL_B_KEY, factoryCfg.phCalB);
        adePrefs.end();

        LOG_INFO("Seeded ADE7953 calibration from factory namespace");
    }

    void _setConfigurationFromPreferences() {
        Preferences preferences;
        if (!preferences.begin(PREFERENCES_NAMESPACE_ADE7953, true)) { // true = read-only
            LOG_ERROR("Failed to open Preferences for ADE7953 configuration");
            // Default configuration already set in constructor, so no need to do anything
            return;
        }

        // Load configuration values (use defaults if not found)
        _configuration.aVGain = preferences.getLong(CONFIG_AV_GAIN_KEY, DEFAULT_CONFIG_AV_GAIN);
        _configuration.aIGain = preferences.getLong(CONFIG_AI_GAIN_KEY, DEFAULT_CONFIG_AI_GAIN);
        _configuration.bIGain = preferences.getLong(CONFIG_BI_GAIN_KEY, DEFAULT_CONFIG_BI_GAIN);
        _configuration.aIRmsOs = preferences.getLong(CONFIG_AIRMS_OS_KEY, DEFAULT_CONFIG_AIRMS_OS);
        _configuration.bIRmsOs = preferences.getLong(CONFIG_BIRMS_OS_KEY, DEFAULT_CONFIG_BIRMS_OS);
        _configuration.aWGain = preferences.getLong(CONFIG_AW_GAIN_KEY, DEFAULT_CONFIG_AW_GAIN);
        _configuration.bWGain = preferences.getLong(CONFIG_BW_GAIN_KEY, DEFAULT_CONFIG_BW_GAIN);
        _configuration.aWattOs = preferences.getLong(CONFIG_AWATT_OS_KEY, DEFAULT_CONFIG_AWATT_OS);
        _configuration.bWattOs = preferences.getLong(CONFIG_BWATT_OS_KEY, DEFAULT_CONFIG_BWATT_OS);
        _configuration.aVarGain = preferences.getLong(CONFIG_AVAR_GAIN_KEY, DEFAULT_CONFIG_AVAR_GAIN);
        _configuration.bVarGain = preferences.getLong(CONFIG_BVAR_GAIN_KEY, DEFAULT_CONFIG_BVAR_GAIN);
        _configuration.aVarOs = preferences.getLong(CONFIG_AVAR_OS_KEY, DEFAULT_CONFIG_AVAR_OS);
        _configuration.bVarOs = preferences.getLong(CONFIG_BVAR_OS_KEY, DEFAULT_CONFIG_BVAR_OS);
        _configuration.aVaGain = preferences.getLong(CONFIG_AVA_GAIN_KEY, DEFAULT_CONFIG_AVA_GAIN);
        _configuration.bVaGain = preferences.getLong(CONFIG_BVA_GAIN_KEY, DEFAULT_CONFIG_BVA_GAIN);
        _configuration.aVaOs = preferences.getLong(CONFIG_AVA_OS_KEY, DEFAULT_CONFIG_AVA_OS);
        _configuration.bVaOs = preferences.getLong(CONFIG_BVA_OS_KEY, DEFAULT_CONFIG_BVA_OS);
        _configuration.phCalA = preferences.getLong(CONFIG_PHCAL_A_KEY, DEFAULT_CONFIG_PHCAL_A);
        _configuration.phCalB = preferences.getLong(CONFIG_PHCAL_B_KEY, DEFAULT_CONFIG_PHCAL_B);

        preferences.end();

        // Apply the configuration
        _applyConfiguration(_configuration);

        LOG_DEBUG("Successfully set configuration from Preferences");
    }

    void _saveConfigurationToPreferences() {
        LOG_DEBUG("Saving configuration to Preferences...");

        Preferences preferences;
        if (!preferences.begin(PREFERENCES_NAMESPACE_ADE7953, false)) {
            LOG_ERROR("Failed to open Preferences for saving ADE7953 configuration");
            return;
        }

        preferences.putLong(CONFIG_AV_GAIN_KEY, _configuration.aVGain);
        preferences.putLong(CONFIG_AI_GAIN_KEY, _configuration.aIGain);
        preferences.putLong(CONFIG_BI_GAIN_KEY, _configuration.bIGain);
        preferences.putLong(CONFIG_AIRMS_OS_KEY, _configuration.aIRmsOs);
        preferences.putLong(CONFIG_BIRMS_OS_KEY, _configuration.bIRmsOs);
        preferences.putLong(CONFIG_AW_GAIN_KEY, _configuration.aWGain);
        preferences.putLong(CONFIG_BW_GAIN_KEY, _configuration.bWGain);
        preferences.putLong(CONFIG_AWATT_OS_KEY, _configuration.aWattOs);
        preferences.putLong(CONFIG_BWATT_OS_KEY, _configuration.bWattOs);
        preferences.putLong(CONFIG_AVAR_GAIN_KEY, _configuration.aVarGain);
        preferences.putLong(CONFIG_BVAR_GAIN_KEY, _configuration.bVarGain);
        preferences.putLong(CONFIG_AVAR_OS_KEY, _configuration.aVarOs);
        preferences.putLong(CONFIG_BVAR_OS_KEY, _configuration.bVarOs);
        preferences.putLong(CONFIG_AVA_GAIN_KEY, _configuration.aVaGain);
        preferences.putLong(CONFIG_BVA_GAIN_KEY, _configuration.bVaGain);
        preferences.putLong(CONFIG_AVA_OS_KEY, _configuration.aVaOs);
        preferences.putLong(CONFIG_BVA_OS_KEY, _configuration.bVaOs);
        preferences.putLong(CONFIG_PHCAL_A_KEY, _configuration.phCalA);
        preferences.putLong(CONFIG_PHCAL_B_KEY, _configuration.phCalB);

        preferences.end();

        LOG_DEBUG("Successfully saved configuration to Preferences");
    }

    void _applyConfiguration(const Ade7953Configuration &config) {
        _setGain(config.aVGain, Ade7953Channel::A, MeasurementType::VOLTAGE);
        // Channel B voltage gain should not be set as by datasheet

        _setGain(config.aIGain, Ade7953Channel::A, MeasurementType::CURRENT);
        _setGain(config.bIGain, Ade7953Channel::B, MeasurementType::CURRENT);

        _setOffset(config.aIRmsOs, Ade7953Channel::A, MeasurementType::CURRENT);
        _setOffset(config.bIRmsOs, Ade7953Channel::B, MeasurementType::CURRENT);

        _setGain(config.aWGain, Ade7953Channel::A, MeasurementType::ACTIVE_POWER);
        _setGain(config.bWGain, Ade7953Channel::B, MeasurementType::ACTIVE_POWER);

        _setOffset(config.aWattOs, Ade7953Channel::A, MeasurementType::ACTIVE_POWER);
        _setOffset(config.bWattOs, Ade7953Channel::B, MeasurementType::ACTIVE_POWER);

        _setGain(config.aVarGain, Ade7953Channel::A, MeasurementType::REACTIVE_POWER);
        _setGain(config.bVarGain, Ade7953Channel::B, MeasurementType::REACTIVE_POWER);

        _setOffset(config.aVarOs, Ade7953Channel::A, MeasurementType::REACTIVE_POWER);
        _setOffset(config.bVarOs, Ade7953Channel::B, MeasurementType::REACTIVE_POWER);

        _setGain(config.aVaGain, Ade7953Channel::A, MeasurementType::APPARENT_POWER);
        _setGain(config.bVaGain, Ade7953Channel::B, MeasurementType::APPARENT_POWER);

        _setOffset(config.aVaOs, Ade7953Channel::A, MeasurementType::APPARENT_POWER);
        _setOffset(config.bVaOs, Ade7953Channel::B, MeasurementType::APPARENT_POWER);

        _setPhaseCalibration(config.phCalA, Ade7953Channel::A);
        _setPhaseCalibration(config.phCalB, Ade7953Channel::B);

        LOG_DEBUG("Successfully applied configuration");
    }

    bool _validateJsonConfiguration(const JsonDocument &jsonDocument, bool partial) {
        if (!jsonDocument.is<JsonObjectConst>()) {
            LOG_WARNING("JSON is not an object");
            return false;
        }

        // For partial updates, we don't require all fields to be present
        if (partial) {
            // Partial validation - only validate fields that are present
            if (jsonDocument["aVGain"].is<int32_t>()) return true;
            if (jsonDocument["aIGain"].is<int32_t>()) return true;
            if (jsonDocument["bIGain"].is<int32_t>()) return true;
            if (jsonDocument["aIRmsOs"].is<int32_t>()) return true;
            if (jsonDocument["bIRmsOs"].is<int32_t>()) return true;
            if (jsonDocument["aWGain"].is<int32_t>()) return true;
            if (jsonDocument["bWGain"].is<int32_t>()) return true;
            if (jsonDocument["aWattOs"].is<int32_t>()) return true;
            if (jsonDocument["bWattOs"].is<int32_t>()) return true;
            if (jsonDocument["aVarGain"].is<int32_t>()) return true;
            if (jsonDocument["bVarGain"].is<int32_t>()) return true;
            if (jsonDocument["aVarOs"].is<int32_t>()) return true;
            if (jsonDocument["bVarOs"].is<int32_t>()) return true;
            if (jsonDocument["aVaGain"].is<int32_t>()) return true;
            if (jsonDocument["bVaGain"].is<int32_t>()) return true;
            if (jsonDocument["aVaOs"].is<int32_t>()) return true;
            if (jsonDocument["bVaOs"].is<int32_t>()) return true;
            if (jsonDocument["phCalA"].is<int32_t>()) return true;
            if (jsonDocument["phCalB"].is<int32_t>()) return true;

            return false;
        } else {
            // Full validation - all fields must be present and valid
            if (!jsonDocument["aVGain"].is<int32_t>()) { LOG_WARNING("aVGain is missing or not int32_t"); return false; }
            if (!jsonDocument["aIGain"].is<int32_t>()) { LOG_WARNING("aIGain is missing or not int32_t"); return false; }
            if (!jsonDocument["bIGain"].is<int32_t>()) { LOG_WARNING("bIGain is missing or not int32_t"); return false; }
            if (!jsonDocument["aIRmsOs"].is<int32_t>()) { LOG_WARNING("aIRmsOs is missing or not int32_t"); return false; }
            if (!jsonDocument["bIRmsOs"].is<int32_t>()) { LOG_WARNING("bIRmsOs is missing or not int32_t"); return false; }
            if (!jsonDocument["aWGain"].is<int32_t>()) { LOG_WARNING("aWGain is missing or not int32_t"); return false; }
            if (!jsonDocument["bWGain"].is<int32_t>()) { LOG_WARNING("bWGain is missing or not int32_t"); return false; }
            if (!jsonDocument["aWattOs"].is<int32_t>()) { LOG_WARNING("aWattOs is missing or not int32_t"); return false; }
            if (!jsonDocument["bWattOs"].is<int32_t>()) { LOG_WARNING("bWattOs is missing or not int32_t"); return false; }
            if (!jsonDocument["aVarGain"].is<int32_t>()) { LOG_WARNING("aVarGain is missing or not int32_t"); return false; }
            if (!jsonDocument["bVarGain"].is<int32_t>()) { LOG_WARNING("bVarGain is missing or not int32_t"); return false; }
            if (!jsonDocument["aVarOs"].is<int32_t>()) { LOG_WARNING("aVarOs is missing or not int32_t"); return false; }
            if (!jsonDocument["bVarOs"].is<int32_t>()) { LOG_WARNING("bVarOs is missing or not int32_t"); return false; }
            if (!jsonDocument["aVaGain"].is<int32_t>()) { LOG_WARNING("aVaGain is missing or not int32_t"); return false; }
            if (!jsonDocument["bVaGain"].is<int32_t>()) { LOG_WARNING("bVaGain is missing or not int32_t"); return false; }
            if (!jsonDocument["aVaOs"].is<int32_t>()) { LOG_WARNING("aVaOs is missing or not int32_t"); return false; }
            if (!jsonDocument["bVaOs"].is<int32_t>()) { LOG_WARNING("bVaOs is missing or not int32_t"); return false; }
            if (!jsonDocument["phCalA"].is<int32_t>()) { LOG_WARNING("phCalA is missing or not int32_t"); return false; }
            if (!jsonDocument["phCalB"].is<int32_t>()) { LOG_WARNING("phCalB is missing or not int32_t"); return false; }

            return true;
        }
    }

    // Channel data management functions
    // =================================

    void _setChannelDataFromPreferences(uint8_t channelIndex) {
        if (!isChannelValid(channelIndex)) {
            LOG_WARNING("Invalid channel index: %lu", channelIndex);
            return;
        }

        ChannelData channelData(channelIndex);
        Preferences preferences;
        if (!preferences.begin(PREFERENCES_NAMESPACE_CHANNELS, true)) { // true = read-only
            LOG_ERROR("Failed to open Preferences for channel data");
            // Set default channel data (boot-time restore, do not arm transient flags)
            setChannelData(channelData, channelIndex, nullptr, false);
            return;
        }

        char key[PREFERENCES_KEY_BUFFER_SIZE];
        
        // Load channel data (use defaults if not found)
        channelData.index = channelIndex;

        snprintf(key, sizeof(key), CHANNEL_ACTIVE_KEY, channelIndex);
        channelData.active = preferences.getBool(key, channelIndex == 0); // Channel 0 active by default

        snprintf(key, sizeof(key), CHANNEL_REVERSE_KEY, channelIndex);
        channelData.reverse = preferences.getBool(key, DEFAULT_CHANNEL_REVERSE);

        snprintf(key, sizeof(key), CHANNEL_LABEL_KEY, channelIndex);
        char defaultLabel[NAME_BUFFER_SIZE];
        snprintf(defaultLabel, sizeof(defaultLabel), DEFAULT_CHANNEL_LABEL_FORMAT, channelIndex);
        preferences.getString(key, channelData.label, sizeof(channelData.label));
        if (strlen(channelData.label) == 0) {
            snprintf(channelData.label, sizeof(channelData.label), "%s", defaultLabel);
        }

        snprintf(key, sizeof(key), CHANNEL_PHASE_KEY, channelIndex);
        channelData.phase = static_cast<Phase>(preferences.getUChar(key, (uint8_t)(DEFAULT_CHANNEL_PHASE)));

        snprintf(key, sizeof(key), CHANNEL_LINE_CURRENT_KEY, channelIndex);
        channelData.lineCurrent = preferences.getBool(key, false);

        // Migrate legacy highPriority key (remove old NVS entry if present)
        snprintf(key, sizeof(key), CHANNEL_HIGHPRI_KEY_LEGACY, channelIndex);
        if (preferences.isKey(key)) {
            preferences.remove(key);
            LOG_DEBUG("Removed legacy highPriority key for channel %u", channelIndex);
        }

        // CT Specification
        snprintf(key, sizeof(key), CHANNEL_CT_CURRENT_RATING_KEY, channelIndex);
        channelData.ctSpecification.currentRating = preferences.getFloat(key, DEFAULT_CT_CURRENT_RATING);

        snprintf(key, sizeof(key), CHANNEL_CT_VOLTAGE_OUTPUT_KEY, channelIndex);
        channelData.ctSpecification.voltageOutput = preferences.getFloat(key, DEFAULT_CT_VOLTAGE_OUTPUT);

        snprintf(key, sizeof(key), CHANNEL_CT_SCALING_FRACTION_KEY, channelIndex);
        channelData.ctSpecification.scalingFraction = preferences.getFloat(key, DEFAULT_CT_SCALING_FRACTION);

        // Channel grouping
        snprintf(key, sizeof(key), CHANNEL_GROUP_LABEL_KEY, channelIndex);
        char defaultGroupLabel[NAME_BUFFER_SIZE];
        snprintf(defaultGroupLabel, sizeof(defaultGroupLabel), DEFAULT_CHANNEL_GROUP_LABEL_FORMAT, 0);
        preferences.getString(key, channelData.groupLabel, sizeof(channelData.groupLabel));
        if (strlen(channelData.groupLabel) == 0) {
            snprintf(channelData.groupLabel, sizeof(channelData.groupLabel), "%s", defaultGroupLabel);
        }

        // Channel role (with migration from old bool keys)
        snprintf(key, sizeof(key), CHANNEL_ROLE_KEY, channelIndex);
        if (preferences.isKey(key)) {
            channelData.role = static_cast<ChannelRole>(preferences.getUChar(key, channelIndex == 0 ? DEFAULT_CHANNEL_0_ROLE : DEFAULT_CHANNEL_ROLE));
        } else {
            // Migration: read old bool keys and convert to enum
            // Then delete to avoid overcrowding the NVS space with legacy keys
            char oldKey[PREFERENCES_KEY_BUFFER_SIZE];
            snprintf(oldKey, sizeof(oldKey), CHANNEL_IS_GRID_KEY_LEGACY, channelIndex);
            bool wasGrid = preferences.getBool(oldKey, false);
            preferences.remove(oldKey);
            snprintf(oldKey, sizeof(oldKey), CHANNEL_IS_PRODUCTION_KEY_LEGACY, channelIndex);
            bool wasProd = preferences.getBool(oldKey, false);
            preferences.remove(oldKey);
            snprintf(oldKey, sizeof(oldKey), CHANNEL_IS_BATTERY_KEY_LEGACY, channelIndex);
            bool wasBatt = preferences.getBool(oldKey, false);
            preferences.remove(oldKey);

            if (wasGrid) channelData.role = CHANNEL_ROLE_GRID;
            else if (wasProd) channelData.role = CHANNEL_ROLE_PV;
            else if (wasBatt) channelData.role = CHANNEL_ROLE_BATTERY;
            else channelData.role = (channelIndex == 0) ? DEFAULT_CHANNEL_0_ROLE : DEFAULT_CHANNEL_ROLE;

            LOG_DEBUG("Migrated channel %u role from old bool keys: %s", channelIndex, channelRoleToString(channelData.role));
        }

        // Device-reported reset boundary. 0 default = never set.
        snprintf(key, sizeof(key), CHANNEL_START_MEASURING_KEY, channelIndex);
        channelData.startMeasuringUnixTimeMs = preferences.getULong64(key, 0);

        preferences.end();

        // armTransients=false: this is a boot-time restore, not a user/API change.
        // Without this, the inactive->active edge from default-constructed _channelData
        // would re-arm the polarity auto-detect on every boot.
        setChannelData(channelData, channelIndex, nullptr, false);

        LOG_DEBUG("Successfully set channel data from Preferences for channel %lu", channelIndex);
    }

    bool _saveChannelDataToPreferences(uint8_t channelIndex) {
        if (!isChannelValid(channelIndex)) {
            LOG_WARNING("Invalid channel index: %lu", channelIndex);
            return false;
        }

        Preferences preferences;
        if (!preferences.begin(PREFERENCES_NAMESPACE_CHANNELS, false)) { // false = read-write
            LOG_ERROR("Failed to open Preferences for saving channel data");
            return false;
        }

        char key[PREFERENCES_KEY_BUFFER_SIZE];

        ChannelData channelData(channelIndex);
        if (!getChannelData(channelData, channelIndex)) {
            LOG_WARNING("Failed to get channel data for channel %u", channelIndex);
            return false;
        }

        // Every write is checked: a line apply rolls back when one fails (Preferences returns
        // the bytes written, 0 on failure; a string writes its length, so an empty one is 0).
        bool ok = true;
        auto put = [&ok](size_t written, size_t expected) { ok = ok && written == expected; };

        // Save channel data
        snprintf(key, sizeof(key), CHANNEL_ACTIVE_KEY, channelIndex);
        put(preferences.putBool(key, channelData.active), 1);

        snprintf(key, sizeof(key), CHANNEL_REVERSE_KEY, channelIndex);
        put(preferences.putBool(key, channelData.reverse), 1);

        snprintf(key, sizeof(key), CHANNEL_LABEL_KEY, channelIndex);
        put(preferences.putString(key, channelData.label), strlen(channelData.label));

        snprintf(key, sizeof(key), CHANNEL_PHASE_KEY, channelIndex);
        put(preferences.putUChar(key, (uint8_t)(channelData.phase)), 1);

        snprintf(key, sizeof(key), CHANNEL_LINE_CURRENT_KEY, channelIndex);
        put(preferences.putBool(key, channelData.lineCurrent), 1);

        // CT Specification
        snprintf(key, sizeof(key), CHANNEL_CT_CURRENT_RATING_KEY, channelIndex);
        put(preferences.putFloat(key, channelData.ctSpecification.currentRating), sizeof(float));

        snprintf(key, sizeof(key), CHANNEL_CT_VOLTAGE_OUTPUT_KEY, channelIndex);
        put(preferences.putFloat(key, channelData.ctSpecification.voltageOutput), sizeof(float));

        snprintf(key, sizeof(key), CHANNEL_CT_SCALING_FRACTION_KEY, channelIndex);
        put(preferences.putFloat(key, channelData.ctSpecification.scalingFraction), sizeof(float));

        // Channel grouping
        snprintf(key, sizeof(key), CHANNEL_GROUP_LABEL_KEY, channelIndex);
        put(preferences.putString(key, channelData.groupLabel), strlen(channelData.groupLabel));

        // Channel role
        snprintf(key, sizeof(key), CHANNEL_ROLE_KEY, channelIndex);
        put(preferences.putUChar(key, static_cast<uint8_t>(channelData.role)), 1);

        // Device-reported reset boundary
        snprintf(key, sizeof(key), CHANNEL_START_MEASURING_KEY, channelIndex);
        put(preferences.putULong64(key, channelData.startMeasuringUnixTimeMs), sizeof(uint64_t));

        preferences.end();

        if (!ok) {
            LOG_ERROR("Failed to write channel data to Preferences for channel %lu", channelIndex);
            return false;
        }
        LOG_DEBUG("Successfully saved channel data to Preferences for channel %lu", channelIndex);
        return true;
    }

    bool _isValidPhase(uint8_t phase) {
        return (phase == PHASE_1 ||
                phase == PHASE_2 ||
                phase == PHASE_3 ||
                (phase == PHASE_SPLIT_240 && !_noNeutral)); // no split-phase leg on a supply without neutral
    }

    bool _validateStringField(const char* fieldName, const char* value, size_t maxLength) {
        if (!isStringLengthValid(value, 1, maxLength - 1)) {
            LOG_WARNING("%s length %u out of range (1-%u)", fieldName, strlen(value), maxLength - 1);
            return false;
        }
        return true;
    }

    bool _validateCtCurrentRating(float value) {
        if (!isValueInRange(value, VALIDATE_CT_CURRENT_RATING_MIN, VALIDATE_CT_CURRENT_RATING_MAX)) {
            LOG_WARNING("currentRating %.1fA out of range (%.1f-%.1f)",
                       value, VALIDATE_CT_CURRENT_RATING_MIN, VALIDATE_CT_CURRENT_RATING_MAX);
            return false;
        }
        return true;
    }

    bool _validateCtVoltageOutput(float value) {
        if (!isValueInRange(value, VALIDATE_CT_VOLTAGE_OUTPUT_MIN, VALIDATE_CT_VOLTAGE_OUTPUT_MAX)) {
            LOG_WARNING("voltageOutput %.3fV out of range (%.3f-%.3f)",
                       value, VALIDATE_CT_VOLTAGE_OUTPUT_MIN, VALIDATE_CT_VOLTAGE_OUTPUT_MAX);
            return false;
        }
        return true;
    }

    bool _validateCtScalingFraction(float value) {
        if (value < VALIDATE_CT_SCALING_FRACTION_MIN || value > VALIDATE_CT_SCALING_FRACTION_MAX) {
            LOG_WARNING("scalingFraction %.2f out of range (%.2f-%.2f)",
                       value, VALIDATE_CT_SCALING_FRACTION_MIN, VALIDATE_CT_SCALING_FRACTION_MAX);
            return false;
        }
        return true;
    }

    static void _toGroupMembers(const ChannelData *channels, ChannelGroups::Member *members) {
        for (uint8_t i = 0; i < globalHwProfile->totalChannelCount; i++) {
            members[i] = {channels[i].active, channels[i].role, channels[i].groupLabel};
        }
    }

    // Which channels of `writes` can be written: valid on their own, and keeping the group rule in the
    // configuration the whole array leads to (ChannelGroups::settle). `complete` when all of them can.
    uint32_t _settleChannelWrites(JsonArrayConst writes, bool partial, bool &complete) {
        complete = false;
        void *mem = heap_caps_malloc(sizeof(ChannelData) * MAX_CHANNEL_COUNT * 2, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!mem) {
            LOG_ERROR("Failed to allocate the channel data of a write");
            return 0;
        }
        ChannelData *live = new (mem) ChannelData[MAX_CHANNEL_COUNT * 2];
        ChannelData *wanted = live + MAX_CHANNEL_COUNT;
        const uint8_t count = globalHwProfile->totalChannelCount;

        if (!acquireMutex(&_channelDataMutex)) {
            LOG_ERROR("Failed to acquire mutex to copy the channel data");
            heap_caps_free(mem);
            return 0;
        }
        for (uint8_t i = 0; i < count; i++) wanted[i] = live[i] = _channelData[i];
        releaseMutex(&_channelDataMutex);

        uint32_t mask = 0;
        complete = true;
        for (JsonVariantConst write : writes) {
            if (!_validateChannelDataJson(write, partial)) {
                complete = false;
                continue;
            }
            const uint8_t channelIndex = write["index"].as<uint8_t>();
            channelDataFromJson(write, wanted[channelIndex], partial);
            // setChannelData drops a write that disables channel 0
            if (channelIndex == 0 && !wanted[0].active) wanted[0] = live[0];
            mask |= 1UL << channelIndex;
        }

        ChannelGroups::Member liveMembers[MAX_CHANNEL_COUNT];
        ChannelGroups::Member wantedMembers[MAX_CHANNEL_COUNT];
        _toGroupMembers(live, liveMembers);
        _toGroupMembers(wanted, wantedMembers);
        const uint32_t settled = ChannelGroups::settle(liveMembers, wantedMembers, count, mask);
        for (uint8_t i = 0; i < count; i++) {
            if (!((mask & ~settled) & (1UL << i))) continue;
            LOG_WARNING("Group '%s' role mismatch: channel %u would be %s and another active one would not",
                        wanted[i].groupLabel, i, channelRoleToString(wanted[i].role));
            complete = false;
        }
        heap_caps_free(mem);
        return settled;
    }

    // Everything is checked before anything is written, so an invalid array changes nothing.
    bool _writeChannelsOrNone(JsonArrayConst writes, bool partial, uint32_t *roleChangedMask) {
        if (_refusedWhilePassive()) return false;
        if (!acquireMutex(&_channelWriteMutex)) {
            LOG_ERROR("Failed to acquire mutex for a channel write");
            return false;
        }
        bool ok = false;
        _settleChannelWrites(writes, partial, ok);
        if (!ok) LOG_WARNING("Channel write refused, nothing was written");
        for (JsonVariantConst write : writes) {
            if (!ok) break;
            bool roleChanged = false;
            ok = _writeChannelFromJson(write, partial, &roleChanged);
            if (roleChanged && roleChangedMask) *roleChangedMask |= (1UL << write["index"].as<uint8_t>());
        }
        releaseMutex(&_channelWriteMutex);
        return ok;
    }

    bool setAllChannelDataFromJson(JsonArrayConst channels, uint32_t *roleChangedMask) {
        if (roleChangedMask) *roleChangedMask = 0;
        return _writeChannelsOrNone(channels, false, roleChangedMask);
    }

    uint32_t patchChannelDataFromJson(JsonArrayConst patches) {
        if (_refusedWhilePassive()) return 0;
        if (!acquireMutex(&_channelWriteMutex, CHANNEL_PATCH_MUTEX_TIMEOUT_MS)) {
            LOG_ERROR("Failed to acquire mutex for a channel patch");
            return 0;
        }
        bool complete = false;
        uint32_t mask = _settleChannelWrites(patches, true, complete);
        for (JsonVariantConst patch : patches) {
            const uint8_t channelIndex = patch["index"].as<uint8_t>();
            if (channelIndex >= MAX_CHANNEL_COUNT || !(mask & (1UL << channelIndex))) continue;
            if (!_writeChannelFromJson(patch, true, nullptr)) mask &= ~(1UL << channelIndex);
        }
        releaseMutex(&_channelWriteMutex);
        return mask;
    }

    bool _validateChannelDataJson(JsonVariantConst jsonDocument, bool partial) {
        if (!jsonDocument.is<JsonObjectConst>()) {
            LOG_WARNING("JSON is not an object");
            return false;
        }

        // Index is always required for channel operations
        if (!jsonDocument["index"].is<uint8_t>()) {
            LOG_WARNING("index is missing or not uint8_t");
            return false;
        }

        if (!isChannelValid(jsonDocument["index"].as<uint8_t>())) {
            LOG_WARNING("Invalid channel index: %lu", jsonDocument["index"].as<uint8_t>());
            return false;
        }

        if (partial) {
            uint8_t channelIndex = jsonDocument["index"].as<uint8_t>();
            bool hasValidField = false;

            // Validate active field (no validation needed, just a boolean)
            if (jsonDocument["active"].is<bool>()) {
                hasValidField = true;
            }

            // Validate reverse field (no validation needed, just a boolean)
            if (jsonDocument["reverse"].is<bool>()) {
                hasValidField = true;
            }

            // Label validation
            if (jsonDocument["label"].is<const char*>()) {
                const char* label = jsonDocument["label"].as<const char*>();
                if (!_validateStringField("label", label, NAME_BUFFER_SIZE)) {
                    return false;
                }
                hasValidField = true;
            }

            // Phase validation
            if (jsonDocument["phase"].is<uint8_t>()) {
                uint8_t phase = jsonDocument["phase"].as<uint8_t>();
                if (!_isValidPhase(phase)) {
                    LOG_WARNING("Invalid phase value: %u (valid: 1-4, 1-3 without neutral)", phase);
                    return false;
                }
                hasValidField = true;
            }

            if (jsonDocument["lineCurrent"].is<bool>()) {
                hasValidField = true;
            }

            // Nor may a write reactivate a leftover split-phase channel
            const bool active = jsonDocument["active"].is<bool>() ? jsonDocument["active"].as<bool>() : _channelData[channelIndex].active;
            const uint8_t phase = jsonDocument["phase"].is<uint8_t>() ? jsonDocument["phase"].as<uint8_t>() : _channelData[channelIndex].phase;
            if (_noNeutral && active && phase == PHASE_SPLIT_240) {
                LOG_WARNING("Channel %u cannot be active at split-phase 240 V on a supply without neutral", channelIndex);
                return false;
            }

            // CT Specification validation with ranges
            if (jsonDocument["ctSpecification"].is<JsonObjectConst>()) {
                if (jsonDocument["ctSpecification"]["currentRating"].is<float>()) {
                    float val = jsonDocument["ctSpecification"]["currentRating"].as<float>();
                    if (!_validateCtCurrentRating(val)) return false;
                    hasValidField = true;
                }
                if (jsonDocument["ctSpecification"]["voltageOutput"].is<float>()) {
                    float val = jsonDocument["ctSpecification"]["voltageOutput"].as<float>();
                    if (!_validateCtVoltageOutput(val)) return false;
                    hasValidField = true;
                }
                if (jsonDocument["ctSpecification"]["scalingFraction"].is<float>()) {
                    float val = jsonDocument["ctSpecification"]["scalingFraction"].as<float>();
                    if (!_validateCtScalingFraction(val)) return false;
                    hasValidField = true;
                }
            }

            // GroupLabel validation
            if (jsonDocument["groupLabel"].is<const char*>()) {
                const char* groupLabel = jsonDocument["groupLabel"].as<const char*>();
                if (!_validateStringField("groupLabel", groupLabel, NAME_BUFFER_SIZE)) {
                    return false;
                }
                hasValidField = true;
            }

            // Channel role validation
            if (jsonDocument["role"].is<const char*>()) {
                if (!isValidChannelRoleString(jsonDocument["role"].as<const char*>())) {
                    LOG_WARNING("Invalid role value: %s", jsonDocument["role"].as<const char*>());
                    return false;
                }
                hasValidField = true;
            }

            // Device-reported reset boundary validation. Rejects the whole partial update on an
            // implausible value, consistent with every other field above - a standalone realign
            // request (just index + this field) must count as a valid field on its own, otherwise
            // it silently fails the "no valid fields found" check below.
            if (jsonDocument["startMeasuringUnixTimeMs"].is<uint64_t>()) {
                uint64_t val = jsonDocument["startMeasuringUnixTimeMs"].as<uint64_t>();
                if (!ShadowLogic::isPlausibleStartMeasuringUnixTimeMs(val)) {
                    LOG_WARNING("Invalid startMeasuringUnixTimeMs value: %llu", val);
                    return false;
                }
                hasValidField = true;
            }

            if (!hasValidField) {
                LOG_WARNING("No valid fields found for partial update");
                return false;
            }
            return true;
        } else {
            // Full validation - all fields must be present and valid
            if (!jsonDocument["active"].is<bool>()) {
                LOG_WARNING("active is missing or not bool");
                return false;
            }
            if (!jsonDocument["reverse"].is<bool>()) {
                LOG_WARNING("reverse is missing or not bool");
                return false;
            }

            // Label validation with length check
            if (!jsonDocument["label"].is<const char*>()) {
                LOG_WARNING("label is missing or not string");
                return false;
            }
            const char* label = jsonDocument["label"].as<const char*>();
            if (!_validateStringField("label", label, NAME_BUFFER_SIZE)) {
                return false;
            }

            // Phase validation with enum check
            if (!jsonDocument["phase"].is<uint8_t>()) {
                LOG_WARNING("phase is missing or not uint8_t");
                return false;
            }
            uint8_t phase = jsonDocument["phase"].as<uint8_t>();
            if (!_isValidPhase(phase)) {
                LOG_WARNING("Invalid phase value: %u (valid: 1-4, 1-3 without neutral)", phase);
                return false;
            }

            // CT Specification validation with ranges
            if (!jsonDocument["ctSpecification"].is<JsonObjectConst>()) {
                LOG_WARNING("ctSpecification is missing or not object");
                return false;
            }

            if (!jsonDocument["ctSpecification"]["currentRating"].is<float>()) {
                LOG_WARNING("ctSpecification.currentRating is missing or not float");
                return false;
            }
            float currentRating = jsonDocument["ctSpecification"]["currentRating"].as<float>();
            if (!_validateCtCurrentRating(currentRating)) {
                return false;
            }

            if (!jsonDocument["ctSpecification"]["voltageOutput"].is<float>()) {
                LOG_WARNING("ctSpecification.voltageOutput is missing or not float");
                return false;
            }
            float voltageOutput = jsonDocument["ctSpecification"]["voltageOutput"].as<float>();
            if (!_validateCtVoltageOutput(voltageOutput)) {
                return false;
            }

            if (!jsonDocument["ctSpecification"]["scalingFraction"].is<float>()) {
                LOG_WARNING("ctSpecification.scalingFraction is missing or not float");
                return false;
            }
            float scalingFraction = jsonDocument["ctSpecification"]["scalingFraction"].as<float>();
            if (!_validateCtScalingFraction(scalingFraction)) {
                return false;
            }

            // GroupLabel validation with length check
            if (!jsonDocument["groupLabel"].is<const char*>()) {
                LOG_WARNING("groupLabel is not string");
                return false;
            }
            const char* groupLabel = jsonDocument["groupLabel"].as<const char*>();
            if (!_validateStringField("groupLabel", groupLabel, NAME_BUFFER_SIZE)) {
                return false;
            }

            // Channel role validation
            if (!jsonDocument["role"].is<const char*>()) {
                LOG_WARNING("role is not string");
                return false;
            }
            if (!isValidChannelRoleString(jsonDocument["role"].as<const char*>())) {
                LOG_WARNING("Invalid role value: %s", jsonDocument["role"].as<const char*>());
                return false;
            }

            return true; // All fields validated successfully
        }
    }

    void _updateChannelData(uint8_t channelIndex) {
        if (!isChannelValid(channelIndex)) {
            LOG_WARNING("Invalid channel index: %lu", channelIndex);
            return;
        }

        if (!acquireMutex(&_channelDataMutex)) { // We need to explicitly acquire the mutex since the _calculateLsbValues function modifies the pointer passed to it
            LOG_ERROR("Failed to acquire mutex for channel data");
            return;
        }
        _calculateLsbValues(_channelData[channelIndex].ctSpecification);
        releaseMutex(&_channelDataMutex);

        LOG_DEBUG("Successfully updated channel data for channel %lu", channelIndex);
    }

    void _calculateLsbValues(CtSpecification &ctSpec) {        
        // General helping values
        // The datasheet provides the absolute maximum input voltage for the ADE7953, 
        // but for convenience we will do all the calculations based on the RMS values
        float maximumAdcChannelInputRms = MAXIMUM_ADC_CHANNEL_INPUT / sqrt(2.0f); // Constant value of 0.3535534

        // Current constant calculation
        // ----------------------------
        // We know that at full scale inputs (thus feeding MAXIMUM_ADC_CHANNEL_INPUT to the current channel),
        // the ADE7953 will output a full scale value of FULL_SCALE_LSB_FOR_RMS_VALUES.
        // The usable voltage for the current is related to the CT voltage output, which is typically 333mV for a 30A CT.
        // This value can be exceeded with caution (for instance, using 100A 1V output CTs, given a load that never exceeds
        // 30A).
        float usableFractionAdcChannelInputRms = ctSpec.voltageOutput / maximumAdcChannelInputRms;
        // We need the usable voltage to calculate the usable LSB because if the voltage output is lower than the maximum ADC input,
        // we will have less LSB to work with, and thus we need to scale everything down. Previously we miscompute this
        // by dividing by usableFractionAdcChannelInputRms instead of multiplying. We must always ensure the usableLsbRms is less than or equal to 
        // FULL_SCALE_LSB_FOR_RMS_VALUES, since we cannot have more resolution than the maximum allowed by the ADC. If this happens (like with the)
        // above mentioned 100A 1V output CTs, we will log a warning and proceed with the calculation, but the user should be aware that they are risk
        // of saturating the ADC if the CT voltage output exceeds the maximum ADC input.
        float usableLsbRms = FULL_SCALE_LSB_FOR_RMS_VALUES * usableFractionAdcChannelInputRms;
        if (usableLsbRms > FULL_SCALE_LSB_FOR_RMS_VALUES) {
            LOG_WARNING("Usable LSB for RMS values (%.0f) exceeds full scale LSB (%ld). Ensure the CT voltage output is within limits.", usableLsbRms, FULL_SCALE_LSB_FOR_RMS_VALUES);
        }
        // Finally, we can calculate the LSB for the current channel by dividing the current rating (in A RMS) by the usable LSB,
        // remembering to include the scaling fraction.
        ctSpec.aLsb = ctSpec.currentRating / usableLsbRms * (1 + ctSpec.scalingFraction);

        // Energy constant calculation
        // ---------------------------
        // This is more tricky since we need to consider the full scale current and voltage ratings
        // First, we compute the possible full scale current RMS, which is based on the theoretical maximum ADC input at the current channel
        // but with out CT (so most likely with 30A/333mV it will be > 30A). This makes sense because we are not using the full scale (only 333mV RMS/353mV RMS)
        // so the maximum theoretical full scale current is sligthly higher. The same principle applies to the voltage
        float fullScaleCurrentRms = ctSpec.currentRating / usableFractionAdcChannelInputRms;
        // Then we compute the full scale voltage RMS, which is the maximum ADC input RMS scaled by the voltage divider ratio.
        float voltageDivideRatio = 1 / (globalHwProfile->voltageDividerR2 / (globalHwProfile->voltageDividerR1 + globalHwProfile->voltageDividerR2));
        float fullScaleVoltageRms = maximumAdcChannelInputRms * voltageDivideRatio;
        // The full scale power is simply the product of the full scale current and voltage RMS values (assuming cos phi = 1 for simplicity).
        float fullScalePower = fullScaleCurrentRms * fullScaleVoltageRms;
        // The amount of time it passes in one tick is needed to compute the (miniscule) energy that is accumulated in one tick.
        float deltaHoursOneTick = (1.0f / ENERGY_ACCUMULATION_FREQUENCY) / 3600.0f;
        // Finally, we can compute the LSB for energy in watt-hours by multiplying the full scale power (in W) by the time delta (in hours)
        float wattHourPerLsb = fullScalePower * deltaHoursOneTick;

        // The scaling is the same for all channels, remembering to add the scaling fraction.
        ctSpec.whLsb = wattHourPerLsb * (1 + ctSpec.scalingFraction);
        ctSpec.varhLsb = wattHourPerLsb * (1 + ctSpec.scalingFraction);
        ctSpec.vahLsb = wattHourPerLsb * (1 + ctSpec.scalingFraction);

        LOG_VERBOSE(
            "LSB values for %.1f A, %.3f V, scaling %.3f | A per LSB: %.10f, Wh per LSB: %.10f",
            ctSpec.currentRating,
            ctSpec.voltageOutput,
            ctSpec.scalingFraction,
            ctSpec.aLsb,
            ctSpec.whLsb
        );
    }

    // Energy
    // ======

    void _setEnergyFromPreferences(uint8_t channelIndex) {
        Preferences preferences;
        if (!preferences.begin(PREFERENCES_NAMESPACE_ENERGY, true)) {
            LOG_ERROR("Failed to open preferences for reading");
            return;
        }

        char key[PREFERENCES_KEY_BUFFER_SIZE];
        
        // Only place in which we read the energy from preferences, and set the _energyValues initially

        if (!acquireMutex(&_meterValuesMutex)) {
            LOG_ERROR("Failed to acquire mutex for energy values");
            return;
        }

        // Migration: Try to read as double first (new format), if not found try reading as float (old format)
        // This ensures backward compatibility when upgrading from float to double storage
        bool needsMigration = false;

        snprintf(key, sizeof(key), ENERGY_ACTIVE_IMP_KEY, channelIndex);
        // This may trigger getBytes(): not enough space in buffer: 4 < 8, but we will handle that by checking the returned value
        double doubleValue = preferences.getDouble(key, -1.0); // Use -1.0 as sentinel (energy can't be negative)
        float floatValue = preferences.getFloat(key, -1.0f);
        LOG_DEBUG("Ch %d activeEnergyImported: getDouble=%.4f, getFloat=%.4f", channelIndex, doubleValue, floatValue);
        if (doubleValue >= 0.0) {
            // Found as double (new format)
            _meterValues[channelIndex].activeEnergyImported = doubleValue;
        } else if (floatValue >= 0.0f) {
            // Found as float (old format) - migrate
            _meterValues[channelIndex].activeEnergyImported = static_cast<double>(floatValue);
            needsMigration = true;
            LOG_DEBUG("Ch %d activeEnergyImported migrating from float %.4f to double", channelIndex, floatValue);
        } else {
            // Not found at all - use 0.0
            _meterValues[channelIndex].activeEnergyImported = 0.0;
        }
        _energyValues[channelIndex].activeEnergyImported = _meterValues[channelIndex].activeEnergyImported;

        snprintf(key, sizeof(key), ENERGY_ACTIVE_EXP_KEY, channelIndex);
        doubleValue = preferences.getDouble(key, -1.0);
        floatValue = preferences.getFloat(key, -1.0f);
        LOG_DEBUG("Ch %d activeEnergyExported: getDouble=%.4f, getFloat=%.4f", channelIndex, doubleValue, floatValue);
        if (doubleValue >= 0.0) {
            _meterValues[channelIndex].activeEnergyExported = doubleValue;
        } else if (floatValue >= 0.0f) {
            _meterValues[channelIndex].activeEnergyExported = static_cast<double>(floatValue);
            needsMigration = true;
            LOG_DEBUG("Ch %d activeEnergyExported migrating from float %.4f to double", channelIndex, floatValue);
        } else {
            _meterValues[channelIndex].activeEnergyExported = 0.0;
        }
        _energyValues[channelIndex].activeEnergyExported = _meterValues[channelIndex].activeEnergyExported;

        snprintf(key, sizeof(key), ENERGY_REACTIVE_IMP_KEY, channelIndex);
        doubleValue = preferences.getDouble(key, -1.0);
        floatValue = preferences.getFloat(key, -1.0f);
        LOG_DEBUG("Ch %d reactiveEnergyImported: getDouble=%.4f, getFloat=%.4f", channelIndex, doubleValue, floatValue);
        if (doubleValue >= 0.0) {
            _meterValues[channelIndex].reactiveEnergyImported = doubleValue;
        } else if (floatValue >= 0.0f) {
            _meterValues[channelIndex].reactiveEnergyImported = static_cast<double>(floatValue);
            needsMigration = true;
            LOG_DEBUG("Ch %d reactiveEnergyImported migrating from float %.4f to double", channelIndex, floatValue);
        } else {
            _meterValues[channelIndex].reactiveEnergyImported = 0.0;
        }
        _energyValues[channelIndex].reactiveEnergyImported = _meterValues[channelIndex].reactiveEnergyImported;

        snprintf(key, sizeof(key), ENERGY_REACTIVE_EXP_KEY, channelIndex);
        doubleValue = preferences.getDouble(key, -1.0);
        floatValue = preferences.getFloat(key, -1.0f);
        LOG_DEBUG("Ch %d reactiveEnergyExported: getDouble=%.4f, getFloat=%.4f", channelIndex, doubleValue, floatValue);
        if (doubleValue >= 0.0) {
            _meterValues[channelIndex].reactiveEnergyExported = doubleValue;
        } else if (floatValue >= 0.0f) {
            _meterValues[channelIndex].reactiveEnergyExported = static_cast<double>(floatValue);
            needsMigration = true;
            LOG_DEBUG("Ch %d reactiveEnergyExported migrating from float %.4f to double", channelIndex, floatValue);
        } else {
            _meterValues[channelIndex].reactiveEnergyExported = 0.0;
        }
        _energyValues[channelIndex].reactiveEnergyExported = _meterValues[channelIndex].reactiveEnergyExported;

        snprintf(key, sizeof(key), ENERGY_APPARENT_KEY, channelIndex);
        doubleValue = preferences.getDouble(key, -1.0);
        floatValue = preferences.getFloat(key, -1.0f);
        LOG_DEBUG("Ch %d apparentEnergy: getDouble=%.4f, getFloat=%.4f", channelIndex, doubleValue, floatValue);
        if (doubleValue >= 0.0) {
            _meterValues[channelIndex].apparentEnergy = doubleValue;
        } else if (floatValue >= 0.0f) {
            _meterValues[channelIndex].apparentEnergy = static_cast<double>(floatValue);
            needsMigration = true;
            LOG_DEBUG("Ch %d apparentEnergy migrating from float %.4f to double", channelIndex, floatValue);
        } else {
            _meterValues[channelIndex].apparentEnergy = 0.0;
        }
        _energyValues[channelIndex].apparentEnergy = _meterValues[channelIndex].apparentEnergy;

        releaseMutex(&_meterValuesMutex);

        preferences.end();

        if (needsMigration) {
            LOG_INFO("Migrated energy values from float to double for channel %lu", channelIndex);
        }

        _saveEnergyToPreferences(channelIndex, true); // Ensure we have the initial values saved always (and complete migration if needed)

        LOG_DEBUG("Successfully read energy from preferences for channel %lu", channelIndex);
    }

    void _saveEnergyToPreferences(uint8_t channelIndex, bool forceSave) {
        Preferences preferences;
        preferences.begin(PREFERENCES_NAMESPACE_ENERGY, false);

        char key[PREFERENCES_KEY_BUFFER_SIZE];

        MeterValues meterValues;
        if (!getMeterValues(meterValues, channelIndex)) {
            LOG_WARNING("Failed to get meter values for channel %d. Skipping energy save", channelIndex);
            return;
        }

        // Hereafter we optimize the flash writes by only saving if the value has changed significantly
        // Meter values are the real-time values, while energy values are the last saved values
        if ((meterValues.activeEnergyImported - _energyValues[channelIndex].activeEnergyImported > ENERGY_SAVE_THRESHOLD) || forceSave) {
            snprintf(key, sizeof(key), ENERGY_ACTIVE_IMP_KEY, channelIndex);
            preferences.putDouble(key, meterValues.activeEnergyImported);
            _energyValues[channelIndex].activeEnergyImported = meterValues.activeEnergyImported;
        }

        if ((meterValues.activeEnergyExported - _energyValues[channelIndex].activeEnergyExported > ENERGY_SAVE_THRESHOLD) || forceSave) {
            snprintf(key, sizeof(key), ENERGY_ACTIVE_EXP_KEY, channelIndex);
            preferences.putDouble(key, meterValues.activeEnergyExported);
            _energyValues[channelIndex].activeEnergyExported = meterValues.activeEnergyExported;
        }

        if ((meterValues.reactiveEnergyImported - _energyValues[channelIndex].reactiveEnergyImported > ENERGY_SAVE_THRESHOLD) || forceSave) {
            snprintf(key, sizeof(key), ENERGY_REACTIVE_IMP_KEY, channelIndex);
            preferences.putDouble(key, meterValues.reactiveEnergyImported);
            _energyValues[channelIndex].reactiveEnergyImported = meterValues.reactiveEnergyImported;
        }

        if ((meterValues.reactiveEnergyExported - _energyValues[channelIndex].reactiveEnergyExported > ENERGY_SAVE_THRESHOLD) || forceSave) {
            snprintf(key, sizeof(key), ENERGY_REACTIVE_EXP_KEY, channelIndex);
            preferences.putDouble(key, meterValues.reactiveEnergyExported);
            _energyValues[channelIndex].reactiveEnergyExported = meterValues.reactiveEnergyExported;
        }

        if ((meterValues.apparentEnergy - _energyValues[channelIndex].apparentEnergy > ENERGY_SAVE_THRESHOLD) || forceSave) {
            snprintf(key, sizeof(key), ENERGY_APPARENT_KEY, channelIndex);
            preferences.putDouble(key, meterValues.apparentEnergy);
            _energyValues[channelIndex].apparentEnergy = meterValues.apparentEnergy;
        }

        preferences.end();
        LOG_DEBUG("Successfully saved energy to preferences for channel %lu", channelIndex);
    }

    void _saveHourlyEnergyToCsv() {
        LOG_DEBUG("Saving hourly energy to CSV...");

        // Ensure time is synchronized before saving
        if (!CustomTime::isTimeSynched()) {
            LOG_INFO("Time not synchronized, skipping energy CSV save");
            return;
        }
        
        // Create UTC timestamp in ISO format (rounded to the hour)
        char timestampRoundedHour[TIMESTAMP_ISO_BUFFER_SIZE];
        CustomTime::getTimestampIsoRoundedToHour(timestampRoundedHour, sizeof(timestampRoundedHour));
        
        // The file of the stamped hour: a save a moment before 00:00Z belongs to the new day
        char filename[NAME_BUFFER_SIZE];
        CustomTime::getDateIsoOfNearestHour(filename, sizeof(filename));

        char filepath[NAME_BUFFER_SIZE + sizeof(ENERGY_CSV_DAILY_PREFIX) + 4]; // Added space for prefix plus "/.csv"
        snprintf(filepath, sizeof(filepath), "%s/%s.csv", ENERGY_CSV_DAILY_PREFIX, filename);
        
        // Ensure the energy directories exist (LittleFS requires explicit directory creation)
        if (!LittleFS.exists(ENERGY_CSV_PREFIX)) {
            if (!LittleFS.mkdir(ENERGY_CSV_PREFIX)) {
                LOG_ERROR("Failed to create energy directory %s", ENERGY_CSV_PREFIX);
                return;
            }
            LOG_DEBUG("Created energy directory %s", ENERGY_CSV_PREFIX);
        }
        if (!LittleFS.exists(ENERGY_CSV_DAILY_PREFIX)) {
            if (!LittleFS.mkdir(ENERGY_CSV_DAILY_PREFIX)) {
                LOG_ERROR("Failed to create daily energy directory %s", ENERGY_CSV_DAILY_PREFIX);
                return;
            }
            LOG_DEBUG("Created daily energy directory %s", ENERGY_CSV_DAILY_PREFIX);
        }
        
        // Check if file exists to determine if we need to write header
        bool fileExists = LittleFS.exists(filepath);

        // Open file in appropriate mode
        File file = LittleFS.open(filepath, FILE_APPEND);
        if (!file) {
            LOG_ERROR("Failed to open CSV file %s for writing", filepath);
            return;
        }        
        
        // Write header if this is a new file
        if (!fileExists) {
            file.println(DAILY_ENERGY_CSV_HEADER);
            LOG_DEBUG("Created new CSV file %s with header", filename);
        }
        
        // Write data for each active channel
        for (uint8_t i = 0; i < globalHwProfile->totalChannelCount; i++) {
            if (isChannelActive(i)) {
                LOG_VERBOSE("Saving hourly energy data for channel %d: %s", i, _channelData[i].label);

                MeterValues meterValues;
                if (!getMeterValues(meterValues, i)) {
                    LOG_WARNING("Failed to get meter values for channel %d. Skipping hourly energy save", i);
                    continue;
                }

                // Only save data if (absolute) energy values are above threshold
                if (
                    meterValues.activeEnergyImported > ENERGY_SAVE_THRESHOLD ||
                    meterValues.activeEnergyExported > ENERGY_SAVE_THRESHOLD
                ) {
                    file.print(timestampRoundedHour);
                    file.print(",");
                    file.print(i);
                    file.print(",");
                    file.print(meterValues.activeEnergyImported, DAILY_ENERGY_CSV_DIGITS);
                    file.print(",");
                    file.print(meterValues.activeEnergyExported, DAILY_ENERGY_CSV_DIGITS);
                    file.println();
                } else {
                    LOG_DEBUG("Skipping saving hourly energy data for channel %d: %s (values below threshold)", i, _channelData[i].label);
                }
            }
        }
        
        file.close();
        LOG_DEBUG("Successfully saved hourly energy data to %s", filename);
    }

    void _saveEnergyComplete() {
        for (uint8_t i = 0; i < globalHwProfile->totalChannelCount; i++) {
            if (isChannelActive(i)) _saveEnergyToPreferences(i, true); // Force save to ensure all values are saved
        }
        if (CustomTime::isNowCloseToHour()) _saveHourlyEnergyToCsv(); // If we are not close to the hour, we avoid saving since we will save at the hour anyway on the next reboot

        LOG_DEBUG("Successfully saved complete energy data");
    }


    // Meter reading and processing
    // ============================

    /*
    Every channel is read from the ADE7953 energy registers (AENERGY, RENERGY,
    APENERGY). In line cycle accumulation mode they latch one whole window
    (_windowHours, an integer number of half line cycles) at each CYCEND and hold
    it until the next, so a reading integrates a fixed window instead of sampling
    live registers, harmonics included. Power is energy / _windowHours, PF is P/S
    with the sign of Q (positive = inductive, datasheet "Sign of Reactive Power
    Calculation"), current is S/V. The window after a mux switch spans the
    transition and is skipped, so channel 0 reads every 200 ms and the others
    need 400 ms each.

    The chip's no-load feature zeroes idle energies, and every value is validated
    against the limits of the hardware. S is deliberately not compared with IRMS:
    the energy averages the window and IRMS follows the load, so they disagree
    whenever a load switches inside it.

    The only voltage input (V1) sits on the configured voltage phase
    (getVoltagePhase), the line of the device's own L wire. Every channel,
    channel 0 included, is integrated against V1; one whose CT is on another
    line of a three-phase supply gives P1 + jQ1 = V1 * I^*. Assuming
    V_k = V1 * e^{j*alpha}, its own powers are
        S_k = e^{j*alpha} * (P1 + jQ1),  alpha = calculatePhaseShiftDeg(voltagePhase, phase)
    i.e. PhaseUtils::toChannelFrame applied to the latched energy pair, with S and
    current unchanged. Assumptions:
    - |V2| = |V3| = |V1| and exact 120 deg spacing (a magnitude error shows up
      1:1 in P, an angle error grows as the PF drops),
    - a correct phase setting (a wrong one stays as visible as before: a
      resistive load reads |PF| ~ 0.5),
    - BVARGAIN == BWGAIN, and for an off-phase channel 0 AVARGAIN == AWGAIN and a
      right PHCALA, since Q1 now feeds P: a Q-path gain error e shows up as
      ~0.75 * e on a resistive off-phase load.
    Compared with the ANGLE method it replaces (V1 * IRMS * cos of the live,
    single zero-crossing ANGLE register), off-phase channels get the same latched
    window and the per-window energy direction as an on-phase one, a true PF (P/S)
    instead of a displacement cosine, and harmonic current no longer inflates P
    (against a sine V1 it carries no active power, while Irms * cos(displacement)
    counted it).

    Split-phase 240V channels are 180 deg from V1: only a sign (reverse) plus a 2x
    voltage multiplier, because V1 is a single 120V leg.

    Supply without neutral: see PhaseUtils::channelReference.
    */

    /*
    Read all the meter values from the ADE7953.
    A detailed explanation of the inner workings and assumptions
    can be found in the function itself.

    @param channel The channel to read the values from. Returns
    false if the data reading is not ready yet or valid.
    */
    bool _readMeterValues(uint8_t channelIndex, uint64_t linecycUnixTimeMillis) {
        // Sample the clock and copy lastMillis under the mutex every lastMillis writer holds
        // while it samples millis64() (activation baseline, energy resets): lastMillis can then
        // never be ahead of millisRead, which would underflow deltaMillis into ~2^64 ms of
        // energy. The copy also keeps the 64-bit load from tearing on the 32-bit ESP32.
        if (!acquireMutex(&_meterValuesMutex)) {
            LOG_ERROR("Failed to acquire mutex for meter values");
            _recordFailure(FailureCause::MUTEX, channelIndex);
            return false;
        }
        uint64_t millisRead = millis64();
        uint64_t lastMillis = _meterValues[channelIndex].lastMillis;
        releaseMutex(&_meterValuesMutex);
        uint64_t deltaMillis = lastMillis != 0 ? millisRead - lastMillis : 0; // First read only sets the base (channel 0 is never baselined; it would book P x uptime)

        ChannelData channelData(channelIndex);
        if (!getChannelData(channelData, channelIndex)) {
            LOG_WARNING("Failed to get channel data for channel %u", channelIndex);
            _recordFailure(FailureCause::CHANNEL_DATA, channelIndex);
            return false;
        }

        // Deferred voltage phase re-arm: the unsynced flag is a fast path, re-tested under the mutex
        if (_voltagePhaseRearmPending && acquireMutex(&_channelDataMutex)) {
            bool rearmedNow = false;
            uint8_t rearmed = 0;
            if (_voltagePhaseRearmPending) {
                rearmed = _rearmPolarityOnVoltagePhaseChangeLocked();
                _voltagePhaseRearmPending = false;
                rearmedNow = true;
            }
            releaseMutex(&_channelDataMutex);
            if (rearmedNow) LOG_INFO("Deferred CT polarity re-arm after the voltage phase change done on %u channels", static_cast<unsigned>(rearmed));
        }

        // We cannot put an higher limit here because if the channel happened to be disabled, then
        // enabled again, this would result in an infinite error.
        if (lastMillis != 0 && deltaMillis == 0) {
            LOG_WARNING(
                "%s (%lu): delta millis (%llu) is invalid. Discarding reading", 
                channelData.label, channelIndex, deltaMillis
            );
            _recordFailure(FailureCause::DELTA_MILLIS, channelIndex);
            return false;
        }

        Ade7953Channel ade7953Channel = (channelIndex == 0) ? Ade7953Channel::A : Ade7953Channel::B;

        float voltage = 0.0f;
        float v1 = 0.0f;  // channel 0 only: published as _v1Voltage once this reading is committed
        float current = 0.0f;
        float activePower = 0.0f;
        float reactivePower = 0.0f;
        float apparentPower = 0.0f;
        float powerFactor = 0.0f;
        float activeEnergy = 0.0f;
        float reactiveEnergy = 0.0f;
        float apparentEnergy = 0.0f;

        // Loaded once so one reading never mixes two values
        const Phase voltagePhase = _voltagePhase;
        const bool noNeutral = _noNeutral;

        // Noise floors scale with the CT: a fixed threshold suited to a 30 A clamp is far
        // below the offset noise of a 100 A one (and too strict for a small one), so both
        // thresholds are fractions of the channel's CT rating.
        float minCurrentThreePhaseNoLoad = channelData.ctSpecification.currentRating * MINIMUM_CURRENT_RATIO_THREE_PHASE_NO_LOAD;
        float minCurrentValidation = channelData.ctSpecification.currentRating * MINIMUM_CURRENT_RATIO_VALIDATION;   // validation discard: a reading invalid at this current is a real failure
        float minCurrentConducting  = channelData.ctSpecification.currentRating * MINIMUM_CURRENT_RATIO_CONDUCTING;  // polarity-vote / WDRR-boost gate: lower, catches small real loads

        const PhaseUtils::VoltageReference reference = PhaseUtils::channelReference(channelData.phase, noNeutral, channelData.lineCurrent);
        // Channel 0 included, when its CT is on another line
        const bool isRotated = PhaseUtils::isOffPhase(voltagePhase, channelData.phase) || reference.rotationDeg != 0.0f;
        const float voltageMultiplier = reference.scale;

        // No double-read guard needed anymore: with read-with-reset disabled (LCYCMODE
        // RSTREAD=0, see DEFAULT_LCYCMODE_REGISTER), the energy registers are non-destructive
        // and hold the last full latched window until the next CYCEND, so a second read within
        // a window returns the same correct value instead of 0. The old _interruptHandledChannel
        // flags existed solely to suppress that reset-induced zero and are now obsolete.
        const int32_t activeEnergyLsb = _readActiveEnergy(ade7953Channel);
        const int32_t reactiveEnergyLsb = _readReactiveEnergy(ade7953Channel);
        const int32_t apparentEnergyLsb = _readApparentEnergy(ade7953Channel);
        const int32_t currentRmsLsb = _readCurrentRms(ade7953Channel);
        const int32_t voltageRmsLsb = channelIndex == 0 ? _readVoltageRms() : 0;
        // Already logged by readRegister. Used as a number it is a huge negative one, which the checks
        // below take for no current: the channel would publish 0.
        if (_isFailedRead(activeEnergyLsb) || _isFailedRead(reactiveEnergyLsb) || _isFailedRead(apparentEnergyLsb) ||
            _isFailedRead(currentRmsLsb) || _isFailedRead(voltageRmsLsb)) return false;

        float rawActiveEnergy = float(activeEnergyLsb) * channelData.ctSpecification.whLsb * voltageMultiplier;
        float rawReactiveEnergy = float(reactiveEnergyLsb) * channelData.ctSpecification.varhLsb * voltageMultiplier;
        apparentEnergy = float(apparentEnergyLsb) * channelData.ctSpecification.vahLsb * voltageMultiplier;
        if (reference.rotationDeg != 0.0f) {
            const PhaseUtils::ActiveReactive turned = PhaseUtils::rotateDeg(rawActiveEnergy, rawReactiveEnergy, reference.rotationDeg);
            rawActiveEnergy = turned.active;
            rawReactiveEnergy = turned.reactive;
        }

        // Reverse, and for an off-phase channel the rotation into its own line, applied to
        // the energy pair itself (the rotation is linear): the powers derived below follow,
        // and the import/export accumulators take their direction from this window.
        PhaseUtils::ActiveReactive energies = PhaseUtils::toChannelFrame(
            rawActiveEnergy, rawReactiveEnergy, channelData.reverse, voltagePhase, channelData.phase
        );
        activeEnergy = energies.active;
        reactiveEnergy = energies.reactive;

        // Since the voltage measurement is only one in any case, it makes sense to just re-use the same value
        // as channel 0 (sampled just before) instead of reading it again. It will be at worst _sampleTime old.
        if (channelIndex == 0) {
            // V1 is the voltage every channel is integrated against and the device voltage:
            // stored unscaled, so a split-phase 240 V circuit on channel 0 doubles only its own readings.
            v1 = float(voltageRmsLsb) * _voltPerLsb;
            voltage = v1 * voltageMultiplier;

            // Update grid frequency during channel 0 reading
            float newGridFrequency = _readGridFrequency();
            if (_validateGridFrequency(newGridFrequency)) _gridFrequency = newGridFrequency;
        } else {
            voltage = _v1Voltage * voltageMultiplier;
        }

        // Use the window length instead of deltaMillis: the energy registers cover exactly that window (whole half line cycles),
        // so the power does not depend on how late the ESP32 reads them
        const float windowHours = _readingWindowHours;
        activePower = windowHours > 0.0f ? activeEnergy / windowHours : 0.0f; // W
        reactivePower = windowHours > 0.0f ? reactiveEnergy / windowHours : 0.0f; // VAR
        apparentPower = windowHours > 0.0f ? apparentEnergy / windowHours : 0.0f; // VA
        // Known, not corrected on purpose: a small load on the mux, read right after a much bigger one, gets
        // VA, VAh and current too high and PF too low (e.g. 22 VA instead of 10 after 2000). The chip filters
        // the squared current, and the square root magnifies the little that the previous channel leaves in
        // the filter after the purge window. W and var have no square root, so they are fine, except that the
        // low PF can make the check below zero a very small load. The gain is not worth the risk, and the easy
        // fixes are traps:
        // - A second purge window costs a third of the muxed readings.
        // - V x IRMS at the end of the window is wrong if the load switches inside the window. It must not
        //   feed the PF check below: a channel with no load could publish about 1 W.

        // It is faster and more consistent to compute the values rather than reading them from the ADE7953
        if (apparentPower == 0.0f) powerFactor = 0.0f; // Avoid division by zero
        else powerFactor = activePower / apparentPower * (reactivePower >= 0.0f ? 1.0f : -1.0f); // Apply sign as by datasheet (page 38)

        current = voltage > 0.0f ? apparentPower / voltage : 0.0f; // VA = V * A => A = VA / V | Always positive as apparent power is always positive

        const float currentRms = float(currentRmsLsb) * channelData.ctSpecification.aLsb;

        // Setup phase check evidence: the raw pair against V1 (after channelReference), before reverse, rotation, the
        // off-phase no-load gate, the PF zeroing and the load/PV clamp, all of which depend on
        // the configured phase. Only consumed while the setup check window is open.
        // Held here and handed over once the reading is committed (end of this function), so a
        // reading discarded later never counts and its gap is not booked twice.
        const float phaseCheckActive = windowHours > 0.0f ? rawActiveEnergy / windowHours : 0.0f;
        const float phaseCheckReactive = windowHours > 0.0f ? rawReactiveEnergy / windowHours : 0.0f;
        const float phaseCheckCurrent = currentRms;

        // Synthetic no-load for the whole off-phase reading. The chip gates P1 and Q1
        // independently against V1, so after the rotation neither gate maps onto this
        // line's own P or Q; a sub-threshold current is offset noise. Zeroing the
        // energies too keeps the published contract "nonzero values are reliable" (the
        // web UI relies on it) and books nothing in the accumulators.
        if (isRotated && currentRms < minCurrentThreePhaseNoLoad) {
            current = 0.0f;
            activePower = 0.0f;
            reactivePower = 0.0f;
            apparentPower = 0.0f;
            powerFactor = 0.0f;
            activeEnergy = 0.0f;
            reactiveEnergy = 0.0f;
            apparentEnergy = 0.0f;
        }

        apparentPower = abs(apparentPower); // Apparent power must be positive

        // If the power factor is below a certain threshold, assume everything is 0 to avoid weird readings sinc
        // in any case reading reliable values at such low power factor is not possible with CTs.
        if (abs(powerFactor) < MINIMUM_POWER_FACTOR) {
            LOG_VERBOSE(
                "%s (%d): Power factor %.3f is below %.3f, setting all values to 0",
                channelData.label, 
                channelIndex, 
                powerFactor,
                MINIMUM_POWER_FACTOR
            );
            current = 0.0f;
            activePower = 0.0f;
            reactivePower = 0.0f;
            apparentPower = 0.0f;
            powerFactor = 0.0f;
            activeEnergy = 0.0f;
            reactiveEnergy = 0.0f;
            apparentEnergy = 0.0f;
        }

        // Sometimes the power factor is very close to 1 but above 1. If so, clamp it to 1 as the measure is still valid
        if (abs(powerFactor) > VALIDATE_POWER_FACTOR_MAX && abs(powerFactor) < MAXIMUM_POWER_FACTOR_CLAMP) {
            LOG_VERBOSE(
                "%s (%d): Power factor %.3f (in absolute terms) is above %.3f (but below %.3f), clamping it", 
                channelData.label, 
                channelIndex, 
                powerFactor,
                VALIDATE_POWER_FACTOR_MAX,
                MAXIMUM_POWER_FACTOR_CLAMP
            );
            powerFactor = (powerFactor > 0) ? VALIDATE_POWER_FACTOR_MAX : VALIDATE_POWER_FACTOR_MIN; // Keep the sign of the power factor
            activePower = apparentPower * (activePower > 0 ? 1.0f : -1.0f); // Recompute active power based on the clamped power factor, keeping the sign of the original active power
            reactivePower = 0.0f; // Small approximation leaving out distorted power, but since the PF is 1.0, it makes sense
        }    
        
        if (
            !_validateVoltage(voltage) || 
            !_validateCurrent(current) || 
            !_validatePower(activePower) || 
            !_validatePower(reactivePower) || 
            !_validatePower(apparentPower) || 
            !_validatePowerFactor(powerFactor)
        ) {
            if (current >= minCurrentValidation) {
                // If the measurement is invalid AND we have enough current flowing (thus we should be reading correct values), then discard the reading
                LOG_WARNING("%s (%d): Invalid reading (%.1fV, %.1fW, %.3fA, %.1fVAr, %.1fVA, %.3f)", channelData.label, channelIndex, voltage, activePower, current, reactivePower, apparentPower, powerFactor);
                _recordFailure(FailureCause::INVALID_READING, channelIndex);
                return false;
            } else {
                // If the current is too low, we can assume the readings are not reliable and just set everything to 0
                LOG_DEBUG(
                    "%s (%d): Invalid reading with low current (%.3fA), setting all values to 0 to avoid invalid reading", 
                    channelData.label, 
                    channelIndex, 
                    current
                );
                current = 0.0f;
                activePower = 0.0f;
                reactivePower = 0.0f;
                apparentPower = 0.0f;
                powerFactor = 0.0f;
                activeEnergy = 0.0f;
                reactiveEnergy = 0.0f;
                apparentEnergy = 0.0f;
            }

        }

        // CT-reversal detection. While a channel is armed (set on activation / role
        // change without a manual reverse - see setChannelData) AND conducting, feed
        // each reading to the net sign-vote detector (MeterLogic::updatePolarity).
        // Only conducting samples carry sign information, so a no-load armed channel
        // simply waits: it is never disarmed and (the boost being conduction-gated in
        // _recalculateWeights) never starves its peers, so a CT clipped on a circuit
        // that is off at install time is still checked the moment load first flows.
        // Magnitude is irrelevant - only sign consistency matters - so a steady -4 W
        // reversed CT is caught like a -4 kW one. A decisive run of reversed votes
        // flips the persisted reverse flag once (and we negate this reading so it is
        // stored with the corrected sign); a decisive run of forward votes confirms
        // the CT. Hold _channelDataMutex for the test-and-update so a concurrent
        // setChannelData arm/disarm is neither lost nor double-fired. (The unsynced
        // _pendingPolarityCheck pre-check is an atomic-bool fast path; it is re-tested
        // under the mutex before any state change.)
        // Current-gate "conducting" with MINIMUM_CURRENT_RATIO_CONDUCTING (lower than the
        // old MINIMUM_CURRENT_RATIO_VALIDATION) so small real loads (~2 W on a 30 A CT)
        // still earn votes and the WDRR boost, while ADE7953 offset noise at near-zero
        // current (consistent-sign but well below the gate) cannot vote a false reversal
        // or hog the scheduler on an unclamped role (grid/battery). The same signal drives
        // _lastConducting below, so the vote and the boost always agree.
        bool conducting = MeterLogic::isConductingReading(
            activePower, current, minCurrentConducting);

        // During the setup phase check on a three-phase install the sign vote waits: a wrong
        // phase reads negative, and a flip would turn it into a plausible 60-degree error the
        // check can no longer see. The arm and its counters are kept for after setup.
        const bool polarityHeld = _polarityHeld(channelData.role);
        if (_channelData[channelIndex]._pendingPolarityCheck && conducting && !polarityHeld) {
            bool flipped = false;
            bool newReverse = false;
            if (acquireMutex(&_channelDataMutex)) {
                if (_channelData[channelIndex]._pendingPolarityCheck) {
                    MeterLogic::PolarityState state{
                        true, // armed (guarded above and re-checked here)
                        _polarityVoteCount[channelIndex],
                        _polarityConductingReads[channelIndex]
                    };
                    MeterLogic::PolarityConfig cfg{
                        POLARITY_DETECT_VOTE_THRESHOLD,
                        POLARITY_DETECT_MAX_CONDUCTING_READS,
                        minCurrentConducting
                    };
                    MeterLogic::PolarityResult res = MeterLogic::updatePolarity(state, activePower, current, cfg);
                    _polarityVoteCount[channelIndex] = res.state.voteCount;
                    _polarityConductingReads[channelIndex] = res.state.conductingReads;
                    _channelData[channelIndex]._pendingPolarityCheck = res.state.armed;
                    if (res.action == MeterLogic::PolarityAction::Flip) {
                        _channelData[channelIndex].reverse = !_channelData[channelIndex].reverse;
                        _pendingPolaritySave[channelIndex] = true;
                        if (channelIndex > 0) _channelData[channelIndex]._pendingPriorityRead = true;
                        flipped = true;
                        newReverse = _channelData[channelIndex].reverse;
                    }
                }
                releaseMutex(&_channelDataMutex);
            }
            if (flipped) {
                // Record the flip fact for the issue registry (single-writer volatile)
                _factPolarityFlipCount[channelIndex] = _factPolarityFlipCount[channelIndex] + 1;

                // This reading was computed with the pre-flip sign; negate the signed
                // quantities so it stores consistently with the new reverse flag
                // (apparent power and current stay positive).
                activePower = -activePower;
                reactivePower = -reactivePower;
                activeEnergy = -activeEnergy;
                reactiveEnergy = -reactiveEnergy;
                powerFactor = -powerFactor;
                LOG_INFO(
                    "%s (%u): CT reversal detected (P now %.1fW, role=%s); reverse flag now %d",
                    channelData.label, channelIndex, activePower,
                    channelRoleToString(channelData.role), newReverse
                );
            }
        }

        // Record whether this reading is conducting (computed above, current-gated)
        // BEFORE the clamp below zeroes a reversed load/PV. The WDRR boost for an armed
        // channel keys off this (not the stored power), so a reversed load/PV - stored
        // as 0 but really drawing power - still gets sampled rapidly and resolves its
        // orientation in ~1 s, while a near-zero-current offset reading earns no boost.
        _lastConducting[channelIndex] = conducting;

        // Polarity-mismatch evidence: conducting, or sub-gate with |P| above the
        // offset-noise floor - a persistent -2.5 W at 24 mA is a real reversed load,
        // while idle-channel noise stays below the floor and carries no evidence.
        // Only feeds the user-facing issue; the auto-flip detector stays current-gated.
        bool mismatchEvidence = conducting || fabsf(activePower) >= MISMATCH_EVIDENCE_MIN_POWER_W;
        if (mismatchEvidence) _factEvidenceReads[channelIndex] = _factEvidenceReads[channelIndex] + 1;

        // Clamp negative active power to zero for load and PV channels. With the phase
        // configured correctly a load/PV should not be net-negative; a residual negative
        // is PV inverter standby or sub-detection noise. Clamp (do NOT discard) so the
        // data cadence is preserved - a genuinely reversed CT is corrected by the
        // reversal detector above, not by dropping readings (which created silent gaps).
        if (MeterLogic::shouldClampNegative(activePower, channelData.role)) {
            // An evidence reading that gets clamped is polarity-mismatch evidence for
            // the issue registry (reverse flag and physical CT orientation disagree)
            // Not while the setup check holds flips: a wrong phase reads negative too, and the
            // phase check (not a reverse-flag mismatch) is the diagnosis there.
            if (mismatchEvidence && !polarityHeld) _factClampedEvidenceReads[channelIndex] = _factClampedEvidenceReads[channelIndex] + 1;
            LOG_DEBUG(
                "%s (%d): clamping negative reading (%.1fW) to 0 (role=%s)",
                channelData.label,
                channelIndex,
                activePower,
                channelRoleToString(channelData.role)
            );
            activePower = 0.0f;
            reactivePower = 0.0f;
            apparentPower = 0.0f;
            current = 0.0f;
            powerFactor = 0.0f;
            activeEnergy = 0.0f;
            reactiveEnergy = 0.0f;
            apparentEnergy = 0.0f;
        }
        
        // Enough checks, now we can set the values
        if (!acquireMutex(&_meterValuesMutex)) {
            LOG_ERROR("Failed to acquire mutex for meter values");
            _recordFailure(FailureCause::MUTEX, channelIndex);
            return false;
        }

        // An energy reset can rebase lastMillis while this read is in flight. The rebase is newer
        // than this read's window, so book nothing and let the next read book from the new base:
        // pre-reset time never lands in the zeroed counters.
        uint64_t currentBase = _meterValues[channelIndex].lastMillis;
        if (currentBase != lastMillis) deltaMillis = 0;

        _meterValues[channelIndex].voltage = voltage;
        if (channelIndex == 0) _v1Voltage = v1;  // a discarded V1 read never reaches the other channels
        _meterValues[channelIndex].current = current;
        _meterValues[channelIndex].activePower = activePower;
        _meterValues[channelIndex].reactivePower = reactivePower;
        _meterValues[channelIndex].apparentPower = apparentPower;
        _meterValues[channelIndex].powerFactor = powerFactor;

        
        // Leverage the no-load feature of the ADE7953 to discard the noise
        // As such, when the energy read by the ADE7953 in the given linecycle is below
        // a certain threshold (set during setup), the read value is 0
        // In this way, we can avoid worrying about setting up thresholds (which are always specific to one case)
        // and instead use this feature to really discard zero-power readings.
        // Energy integrates power over the ACTUAL elapsed time (deltaMillis), not the fixed
        // window length. This self-corrects any repeated read now that reads are non-destructive
        // (RSTREAD off): two reads of one window add P*~200ms then P*~5ms ~= one true window, so a
        // double-service does not double-count energy (it only yields a duplicate power sample).
        if (activeEnergy > 0) { // Increment imported
            // NOTE: The line below is the reason the energy variables are double: with float, we cannot sum numbers like 96901.9688 + 0.0054
            // thus on low powers (and high energy values) the increments would be lost
            _meterValues[channelIndex].activeEnergyImported += MeterLogic::energyIncrementWh(_meterValues[channelIndex].activePower, deltaMillis);
        } else if (activeEnergy < 0) { // Increment exported
            _meterValues[channelIndex].activeEnergyExported += MeterLogic::energyIncrementWh(_meterValues[channelIndex].activePower, deltaMillis);
        } else { // No load active energy detected
            LOG_VERBOSE(
                "%s (%d): No load active energy reading. Setting active power and power factor to 0",
                channelData.label,
                channelIndex
            );
            _meterValues[channelIndex].activePower = 0.0f;
            _meterValues[channelIndex].powerFactor = 0.0f;
        }

        if (reactiveEnergy > 0) { // Increment imported reactive energy
            _meterValues[channelIndex].reactiveEnergyImported += MeterLogic::energyIncrementWh(_meterValues[channelIndex].reactivePower, deltaMillis); // VArh
        } else if (reactiveEnergy < 0) { // Increment exported reactive energy
            _meterValues[channelIndex].reactiveEnergyExported += MeterLogic::energyIncrementWh(_meterValues[channelIndex].reactivePower, deltaMillis); // VArh
        } else { // No load reactive energy detected
            LOG_VERBOSE(
                "%s (%d): No load reactive energy reading. Setting reactive power to 0",
                channelData.label,
                channelIndex
            );
            _meterValues[channelIndex].reactivePower = 0.0f;
        }

        if (apparentEnergy != 0) {
            _meterValues[channelIndex].apparentEnergy += MeterLogic::energyIncrementWh(_meterValues[channelIndex].apparentPower, deltaMillis); // VAh
        } else {
            LOG_VERBOSE(
                "%s (%d): No load apparent energy reading. Setting apparent power and current to 0",
                channelData.label,
                channelIndex
            );
            _meterValues[channelIndex].current = 0.0f;
            _meterValues[channelIndex].apparentPower = 0.0f;
        }

        // TODO: add here, after everything has been validated, the computation of the mean values over the last X values (with a simple exponential filter alpha = 0.3 - 0.5). Allowing for automations, led lights, with more smoothness compared to raw values

        // Update dynamic scheduling: track power variability and recalculate channel weights
        _updateVariability(channelIndex, _meterValues[channelIndex].activePower);
        _recalculateWeights();

        // We actually set the timestamp of the channel (used for the energy calculations)
        // only if we actually reached the end. Otherwise it would mean the point had to be
        // discarded, and the next successful read books the whole gap. Apart from the
        // activation baseline and the energy resets this is the only writer of lastMillis.
        statistics.ade7953ReadingCount++;
        if (millisRead > currentBase) _meterValues[channelIndex].lastMillis = millisRead;
        _meterValues[channelIndex].lastUnixTimeMilliseconds = linecycUnixTimeMillis;
        releaseMutex(&_meterValuesMutex);
        SetupCheck::onReading(channelIndex, phaseCheckActive, phaseCheckReactive, deltaMillis, phaseCheckCurrent);
        return true;
    }

    bool _processChannelReading(uint8_t channelIndex, uint64_t linecycUnix) {
        if (!_readMeterValues(channelIndex, linecycUnix)) return false;
        _addMeterDataToPayload(channelIndex);
        _printMeterValues(channelIndex);

        return true;
    }

    void _addMeterDataToPayload(uint8_t channelIndex) {
        if (globalCommunityMode) return;

        LOG_VERBOSE("Adding meter data to payload for channel %u", channelIndex);

        MeterValues meterValues;
        if (!getMeterValues(meterValues, channelIndex)) {
            LOG_WARNING("Failed to get meter values for channel %d. Skipping payload addition", channelIndex);
            return;
        }

        if (!CustomTime::isUnixTimeValid(meterValues.lastUnixTimeMilliseconds)) {
            LOG_VERBOSE("Channel %d has invalid Unix time. Skipping payload addition", channelIndex);
            return;
        }

        Mqtt::pushMeter(
            PayloadMeter(
                channelIndex,
                meterValues.lastUnixTimeMilliseconds,
                meterValues.activePower,
                meterValues.powerFactor
            )
        );
    }

    // ADE7953 register writing functions
    // ==================================

    void _setLinecyc(uint32_t linecyc) {
        int32_t constrainedLinecyc = min(max(linecyc, ADE7953_MIN_LINECYC), ADE7953_MAX_LINECYC);
        writeRegister(LINECYC_16, BIT_16, constrainedLinecyc);
        LOG_DEBUG("Linecyc set to %d", constrainedLinecyc);
    }

    void _setPgaGain(int32_t pgaGain, Ade7953Channel ade7953Channel, MeasurementType measurementType) {
        if (ade7953Channel == Ade7953Channel::A) {
            switch (measurementType) {
                case MeasurementType::VOLTAGE:
                    writeRegister(PGA_V_8, BIT_8, pgaGain);
                    break;
                case MeasurementType::CURRENT:
                    writeRegister(PGA_IA_8, BIT_8, pgaGain);
                    break;
                default:
                    LOG_ERROR("Invalid measurement type %s for channel A", MEASUREMENT_TYPE_TO_STRING(measurementType));
                    return;
            }
        } else {
            switch (measurementType) {
                case MeasurementType::VOLTAGE:
                    writeRegister(PGA_V_8, BIT_8, pgaGain);
                    break;
                case MeasurementType::CURRENT:
                    writeRegister(PGA_IB_8, BIT_8, pgaGain);
                    break;
                default:
                    LOG_ERROR("Invalid measurement type %s for channel B", MEASUREMENT_TYPE_TO_STRING(measurementType));
                    return;
            }
        }

        LOG_DEBUG("Set PGA gain to %ld on channel %s for measurement type %s", pgaGain, ADE7953_CHANNEL_TO_STRING(ade7953Channel), MEASUREMENT_TYPE_TO_STRING(measurementType));
    }

    void _setPhaseCalibration(int32_t phaseCalibration, Ade7953Channel channel) {
        if (channel == Ade7953Channel::A) writeRegister(PHCALA_16, BIT_16, phaseCalibration);
        else writeRegister(PHCALB_16, BIT_16, phaseCalibration);
        LOG_DEBUG("Phase calibration set to %ld on channel %s", phaseCalibration, ADE7953_CHANNEL_TO_STRING(channel));
    }

    void _setGain(int32_t gain, Ade7953Channel channel, MeasurementType measurementType) {
        if (channel == Ade7953Channel::A) {
            switch (measurementType) {
                case MeasurementType::VOLTAGE:
                    writeRegister(AVGAIN_32, BIT_32, gain);
                    break;
                case MeasurementType::CURRENT:
                    writeRegister(AIGAIN_32, BIT_32, gain);
                    break;
                case MeasurementType::ACTIVE_POWER:
                    writeRegister(AWGAIN_32, BIT_32, gain);
                    break;
                case MeasurementType::REACTIVE_POWER:
                    writeRegister(AVARGAIN_32, BIT_32, gain);
                    break;
                case MeasurementType::APPARENT_POWER:
                    writeRegister(AVAGAIN_32, BIT_32, gain);
                    break;
                default:
                    LOG_ERROR("Invalid measurement type %s for channel A", MEASUREMENT_TYPE_TO_STRING(measurementType));
                    return;
            }
        } else {
            switch (measurementType) {
                case MeasurementType::VOLTAGE:
                    writeRegister(AVGAIN_32, BIT_32, gain);
                    break;
                case MeasurementType::CURRENT:
                    writeRegister(BIGAIN_32, BIT_32, gain);
                    break;
                case MeasurementType::ACTIVE_POWER:
                    writeRegister(BWGAIN_32, BIT_32, gain);
                    break;
                case MeasurementType::REACTIVE_POWER:
                    writeRegister(BVARGAIN_32, BIT_32, gain);
                    break;
                case MeasurementType::APPARENT_POWER:
                    writeRegister(BVAGAIN_32, BIT_32, gain);
                    break;
                default:
                    LOG_ERROR("Invalid measurement type %s for channel B", MEASUREMENT_TYPE_TO_STRING(measurementType));
                    return;
            }
        }

        LOG_DEBUG("Set gain to %ld on channel %s for measurement type %s", gain, ADE7953_CHANNEL_TO_STRING(channel), MEASUREMENT_TYPE_TO_STRING(measurementType));
    }

    void _setOffset(int32_t offset, Ade7953Channel ade7953Channel, MeasurementType measurementType) {
        if (ade7953Channel == Ade7953Channel::A) {
            switch (measurementType) {
                case MeasurementType::VOLTAGE:
                    writeRegister(VRMSOS_32, BIT_32, offset);
                    break;
                case MeasurementType::CURRENT:
                    writeRegister(AIRMSOS_32, BIT_32, offset);
                    break;
                case MeasurementType::ACTIVE_POWER:
                    writeRegister(AWATTOS_32, BIT_32, offset);
                    break;
                case MeasurementType::REACTIVE_POWER:
                    writeRegister(AVAROS_32, BIT_32, offset);
                    break;
                case MeasurementType::APPARENT_POWER:
                    writeRegister(AVAOS_32, BIT_32, offset);
                    break;
                default:
                    LOG_ERROR("Invalid measurement type %s for channel A", MEASUREMENT_TYPE_TO_STRING(measurementType));
                    return;
            }
        } else {
            switch (measurementType) {
                case MeasurementType::VOLTAGE:
                    writeRegister(VRMSOS_32, BIT_32, offset);
                    break;
                case MeasurementType::CURRENT:
                    writeRegister(BIRMSOS_32, BIT_32, offset);
                    break;
                case MeasurementType::ACTIVE_POWER:
                    writeRegister(BWATTOS_32, BIT_32, offset);
                    break;
                case MeasurementType::REACTIVE_POWER:
                    writeRegister(BVAROS_32, BIT_32, offset);
                    break;
                case MeasurementType::APPARENT_POWER:
                    writeRegister(BVAOS_32, BIT_32, offset);
                    break;
                default:
                    LOG_ERROR("Invalid measurement type %s for channel B", MEASUREMENT_TYPE_TO_STRING(measurementType));
                    return;
            }
        }

        LOG_DEBUG("Set offset to %ld on channel %s for measurement type %s", offset, ADE7953_CHANNEL_TO_STRING(ade7953Channel), MEASUREMENT_TYPE_TO_STRING(measurementType));
    }

    // Sample time management
    // ======================

    void _setSampleTimeFromPreferences() {
        Preferences preferences;
        if (!preferences.begin(PREFERENCES_NAMESPACE_ADE7953, true)) {
            LOG_ERROR("Failed to open Preferences for loading sample time");
            // Not saved: the stored value may be fine, only unreadable now
            _sampleTime = DEFAULT_SAMPLE_TIME;
            _updateSampleTime();
            return;
        }
        uint64_t sampleTime = preferences.getULong64(CONFIG_SAMPLE_TIME_KEY, DEFAULT_SAMPLE_TIME);
        preferences.end();
        
        // Older firmware stored values that are now refused, and without a sample time every power reads 0
        if (!setSampleTime(sampleTime)) setSampleTime(DEFAULT_SAMPLE_TIME);

        char sampleTimeHuman[DURATION_FORMAT_BUFFER_SIZE];
        DurationFormat::humanizeDuration(_sampleTime, sampleTimeHuman, sizeof(sampleTimeHuman));
        LOG_DEBUG("Loaded sample time %s from preferences", sampleTimeHuman);
    }

    void _saveSampleTimeToPreferences() {
        Preferences preferences;
        if (!preferences.begin(PREFERENCES_NAMESPACE_ADE7953, false)) {
            LOG_ERROR("Failed to open Preferences for saving sample time");
            return;
        }
        preferences.putULong64(CONFIG_SAMPLE_TIME_KEY, _sampleTime);
        preferences.end();

        char sampleTimeHuman[DURATION_FORMAT_BUFFER_SIZE];
        DurationFormat::humanizeDuration(_sampleTime, sampleTimeHuman, sizeof(sampleTimeHuman));
        LOG_DEBUG("Saved sample time %s to preferences", sampleTimeHuman);
    }

    // Voltage phase management
    // ========================

    /*
    Boot load, run once after the channels and before the meter task. A missing key
    (first boot on this firmware, or after a factory reset) is written once with
    channel 0's phase as loaded, the base older firmware took from channel 0, so the
    upgrade changes no reading. A valid stored key always wins afterwards: it is never
    re-derived from channel 0, also after a downgrade and re-upgrade (a restore of a
    backup without it removes it first, see restoreNvsFromJson). The value is assigned
    directly, never through setVoltagePhase, so a boot never re-arms CT polarity
    detection (as armTransients=false for channels).
    */
    void _setVoltagePhaseFromPreferences() {
        const Phase channel0Phase = _channelData[0].phase; // may be split-phase 240 V: resolveVoltagePhase then falls back to PHASE_1; meter task not started yet

        Preferences preferences;
        const bool opened = preferences.begin(PREFERENCES_NAMESPACE_ADE7953, false);
        const PreferenceType storedType = opened ? preferences.getType(CONFIG_VOLTAGE_PHASE_KEY) : PT_INVALID;
        const uint32_t storedValue = (storedType == PT_U8) ? preferences.getUChar(CONFIG_VOLTAGE_PHASE_KEY, 0) : 0;

        const PhaseUtils::StoredVoltagePhase state = PhaseUtils::classifyStoredVoltagePhase(
            opened, storedType != PT_INVALID, storedType == PT_U8, storedValue
        );
        _voltagePhase = PhaseUtils::resolveVoltagePhase(state, storedValue, channel0Phase);
        _voltagePhasePersisted = (state == PhaseUtils::StoredVoltagePhase::Valid);
        _noNeutral = opened && preferences.getBool(CONFIG_NO_NEUTRAL_KEY, false);
        const unsigned voltagePhase = static_cast<unsigned>(_voltagePhase);

        switch (state) {
            case PhaseUtils::StoredVoltagePhase::Valid:
                LOG_DEBUG("Loaded voltage phase %u (no neutral %d) from preferences", voltagePhase, static_cast<bool>(_noNeutral));
                break;
            case PhaseUtils::StoredVoltagePhase::Absent:
                LOG_INFO("Voltage phase migrated from channel 0: %u", voltagePhase);
                break;
            case PhaseUtils::StoredVoltagePhase::Invalid:
                LOG_WARNING(
                    "Stored voltage phase is not a u8 in 1-3 (type %d, value %lu), replacing it with %u from channel 0",
                    static_cast<int>(storedType), static_cast<unsigned long>(storedValue), voltagePhase
                );
                preferences.remove(CONFIG_VOLTAGE_PHASE_KEY); // putUChar would leave a key of another NVS type in place
                break;
            case PhaseUtils::StoredVoltagePhase::Unavailable:
                LOG_ERROR("Failed to open Preferences for the voltage phase, using %u from channel 0 for this boot without storing it", voltagePhase);
                break;
        }
        if (opened) preferences.end();

        if (state == PhaseUtils::StoredVoltagePhase::Absent || state == PhaseUtils::StoredVoltagePhase::Invalid) {
            _saveVoltagePhaseToPreferences(_voltagePhase, _noNeutral);
        }
        _voltagePhaseLoaded = true;
    }

    // Persists both values and records that NVS holds them. The caller holds _configMutex, or is the boot load.
    bool _saveVoltagePhaseToPreferences(Phase voltagePhase, bool noNeutral) {
        Preferences preferences;
        if (!preferences.begin(PREFERENCES_NAMESPACE_ADE7953, false)) {
            LOG_ERROR("Failed to open Preferences for saving the voltage phase");
            return false;
        }
        bool stored = preferences.putUChar(CONFIG_VOLTAGE_PHASE_KEY, static_cast<uint8_t>(voltagePhase)) == sizeof(uint8_t);
        stored = stored && preferences.putBool(CONFIG_NO_NEUTRAL_KEY, noNeutral) == sizeof(bool);
        preferences.end();

        if (!stored) {
            LOG_ERROR("Failed to store the voltage phase %u (no neutral %d)", static_cast<unsigned>(voltagePhase), noNeutral);
            return false;
        }
        _voltagePhasePersisted = true;
        LOG_DEBUG("Saved voltage phase %u (no neutral %d) to preferences", static_cast<unsigned>(voltagePhase), noNeutral);
        return true;
    }

    // Nominal voltage management
    // ==========================

    void _setNominalVoltageFromPreferences() {
        Preferences preferences;
        if (!preferences.begin(PREFERENCES_NAMESPACE_ADE7953, true)) {
            LOG_ERROR("Failed to open Preferences for loading the nominal voltage, using automatic");
            return;
        }
        const uint16_t nominalVoltage = preferences.getUShort(CONFIG_NOMINAL_VOLTAGE_KEY, VoltageEvents::NOMINAL_AUTOMATIC);
        preferences.end();
        _nominalVoltageLoaded = true;

        if (!VoltageEvents::isValidNominal(nominalVoltage)) {
            LOG_WARNING("Stored nominal voltage %u V is not valid, using automatic", nominalVoltage);
            return;
        }
        _nominalVoltage = nominalVoltage;
        LOG_DEBUG("Loaded nominal voltage %u V from preferences (0 is automatic)", nominalVoltage);
    }

    bool _saveNominalVoltageToPreferences(uint16_t nominalVoltage) {
        Preferences preferences;
        if (!preferences.begin(PREFERENCES_NAMESPACE_ADE7953, false)) {
            LOG_ERROR("Failed to open Preferences for saving the nominal voltage");
            return false;
        }
        const bool stored = preferences.putUShort(CONFIG_NOMINAL_VOLTAGE_KEY, nominalVoltage) == sizeof(uint16_t);
        preferences.end();
        if (!stored) LOG_ERROR("Failed to store the nominal voltage %u V", nominalVoltage);
        return stored;
    }

    // The caller holds _channelDataMutex.
    bool _hasActiveSplitChannelLocked() {
        for (uint8_t i = 0; i < globalHwProfile->totalChannelCount; i++) {
            if (_channelData[i].active && _channelData[i].phase == PHASE_SPLIT_240) return true;
        }
        return false;
    }

    // Arms (or disarms) CT polarity detection from a clean vote count and asks for a priority
    // read of a multiplexed channel. The caller holds _channelDataMutex.
    void _armPolarityLocked(uint8_t channelIndex, bool pending) {
        _channelData[channelIndex]._pendingPolarityCheck = pending;
        _polarityVoteCount[channelIndex] = 0;
        _polarityConductingReads[channelIndex] = 0;
        if (channelIndex > 0) _channelData[channelIndex]._pendingPriorityRead = true;
    }

    // Re-arms CT polarity detection on every channel a voltage phase change rotates (see
    // PhaseUtils::rearmOnVoltagePhaseChange). The caller holds _channelDataMutex. Returns the
    // number of channels re-armed.
    uint8_t _rearmPolarityOnVoltagePhaseChangeLocked() {
        uint8_t rearmed = 0;
        for (uint8_t i = 0; i < globalHwProfile->totalChannelCount; i++) {
            if (!PhaseUtils::rearmOnVoltagePhaseChange(_channelData[i].active, _channelData[i].phase)) continue;
            _armPolarityLocked(i, true);
            rearmed++;
        }
        if (rearmed > 0) _recalculateWeights(); // the armed boost feeds the WDRR weights
        return rearmed;
    }

    void _updateSampleTime() {
        float gridFrequency = _readGridFrequency();
        _lineFrequency = DEFAULT_FALLBACK_FREQUENCY;

        if (
            _validateGridFrequency(gridFrequency) &&
            fabs(gridFrequency - 60.0f) < 2.0f // Absolute difference less than 2 Hz
        ) {
            _lineFrequency = 60; // If valid frequency and close to 60 Hz, set to 60 Hz
        }

        // _setLinecyc clamps silently, which would make _windowHours wrong
        static_assert(MINIMUM_SAMPLE_TIME * 50 * 2 / 1000 >= ADE7953_MIN_LINECYC, "Minimum sample time below the LINECYC limit");
        static_assert(MAXIMUM_SAMPLE_TIME * 60 * 2 / 1000 <= ADE7953_MAX_LINECYC, "Maximum sample time above the LINECYC limit");
        const uint32_t halfCycles = MeterLogic::sampleTimeToHalfCycles(_sampleTime, _lineFrequency);
        _setLinecyc(halfCycles);
        _windowHours = MeterLogic::halfCyclesToHours(halfCycles, _lineFrequency);

        char sampleTimeHuman[DURATION_FORMAT_BUFFER_SIZE];
        DurationFormat::humanizeDuration(_sampleTime, sampleTimeHuman, sizeof(sampleTimeHuman));
        LOG_DEBUG("Successfully updated sample time to %s (%lu half line cycles) with grid frequency %u Hz", sampleTimeHuman, halfCycles, _lineFrequency);
    }

    // ADE7953 register reading functions
    // ==================================

    int32_t _readCurrentInstantaneous(Ade7953Channel ade7953Channel) {
        if (ade7953Channel == Ade7953Channel::A) return readRegister(IA_32, BIT_32, true, false); // Since these instantaneous values need to be quick, we don't verify the reading
        else return readRegister(IB_32, BIT_32, true, false); // Since these instantaneous values need to be quick, we don't verify the reading
    }

    int32_t _readVoltageInstantaneous() {
        return readRegister(V_32, BIT_32, true, false); // Since these instantaneous values need to be quick, we don't verify the reading
    }

    int32_t _readAndResetVoltagePeak() {
        return readRegister(RSTVPEAK_32, BIT_32, false);
    }

    bool _isFailedRead(int32_t value) {
        return value == static_cast<int32_t>(INVALID_SPI_READ_WRITE);
    }

    int32_t _readCurrentRms(Ade7953Channel ade7953Channel) {
        if (ade7953Channel == Ade7953Channel::A) return readRegister(IRMSA_32, BIT_32, false);
        else return readRegister(IRMSB_32, BIT_32, false);
    }

    int32_t _readVoltageRms() {
        return readRegister(VRMS_32, BIT_32, false);
    }

    int32_t _readActiveEnergy(Ade7953Channel ade7953Channel) {
        if (ade7953Channel == Ade7953Channel::A) return readRegister(AENERGYA_32, BIT_32, true);
        else return readRegister(AENERGYB_32, BIT_32, true);
    }

    int32_t _readReactiveEnergy(Ade7953Channel ade7953Channel) {
        if (ade7953Channel == Ade7953Channel::A) return readRegister(RENERGYA_32, BIT_32, true);
        else return readRegister(RENERGYB_32, BIT_32, true);
    }

    int32_t _readApparentEnergy(Ade7953Channel ade7953Channel) {
        if (ade7953Channel == Ade7953Channel::A) return readRegister(APENERGYA_32, BIT_32, true);
        else return readRegister(APENERGYB_32, BIT_32, true);
    }


    int32_t _readPeriod() {
        return readRegister(PERIOD_16, BIT_16, false);
    }

    float _readGridFrequency() {
        // Single unfiltered read; shares the Eq.36 conversion with the EMA readout
        float frequency = GridFrequency::rawFrequencyHz(_gridFreqCfg, _readPeriod());
        return frequency > 0.0f ? frequency : float(DEFAULT_FALLBACK_FREQUENCY);
    }

    // Verification and validation functions
    // =====================================

    void _resetFailureWindow() {
        _failureCount = 0;
        _firstFailureTime = 0;
        portENTER_CRITICAL(&_failureDiagMux);
        memset(_failureCauseCount, 0, sizeof(_failureCauseCount));
        memset(_failureChannelCount, 0, sizeof(_failureChannelCount));
        portEXIT_CRITICAL(&_failureDiagMux);
    }

    void _recordFailure(FailureCause cause, uint8_t channelIndex) {

        LOG_DEBUG("Recording failure for ADE7953 communication (%s)", FAILURE_CAUSE_NAMES[static_cast<uint8_t>(cause)]);

        if (_failureCount == 0) {
            _firstFailureTime = millis64();
            _readingCountAtFirstFailure = statistics.ade7953ReadingCount;
        }

        portENTER_CRITICAL(&_failureDiagMux);
        _failureCauseCount[static_cast<uint8_t>(cause)]++;
        if (channelIndex < MAX_CHANNEL_COUNT) _failureChannelCount[channelIndex]++;
        portEXIT_CRITICAL(&_failureDiagMux);

        _failureCount++;
        statistics.ade7953ReadingCountFailure++;
        _checkForTooManyFailures();
    }

    void _checkForTooManyFailures() {
        
        if (millis64() - _firstFailureTime > ADE7953_FAILURE_RESET_TIMEOUT_MS && _failureCount > 0) {
            char failureDurHuman[DURATION_FORMAT_BUFFER_SIZE];
            DurationFormat::humanizeDuration(millis64() - _firstFailureTime, failureDurHuman, sizeof(failureDurHuman));
            LOG_DEBUG("Failure timeout exceeded (%s). Resetting failure count (reached %d)", failureDurHuman, _failureCount);
            
            _resetFailureWindow();

            return;
        }

        if (_failureCount >= ADE7953_MAX_FAILURES_BEFORE_RESTART) {

            // Snapshot the breakdown under the lock, format outside it
            uint32_t causes[static_cast<uint8_t>(FailureCause::COUNT)];
            uint32_t topChannelCount = 0;
            uint8_t topChannel = FAILURE_CHANNEL_NONE;
            portENTER_CRITICAL(&_failureDiagMux);
            memcpy(causes, _failureCauseCount, sizeof(causes));
            const uint8_t channelLimit = globalHwProfile->totalChannelCount < MAX_CHANNEL_COUNT ? globalHwProfile->totalChannelCount : MAX_CHANNEL_COUNT;
            for (uint8_t i = 0; i < channelLimit; i++) {
                if (_failureChannelCount[i] > topChannelCount) {
                    topChannelCount = _failureChannelCount[i];
                    topChannel = i;
                }
            }
            portEXIT_CRITICAL(&_failureDiagMux);

            const uint64_t acceptedReadings = statistics.ade7953ReadingCount - _readingCountAtFirstFailure;

            char breakdown[128] = "";
            size_t used = 0;
            for (uint8_t c = 0; c < static_cast<uint8_t>(FailureCause::COUNT) && used < sizeof(breakdown); c++) {
                if (causes[c] == 0) continue;
                const int written = snprintf(breakdown + used, sizeof(breakdown) - used, "%s%s=%lu", used ? " " : "", FAILURE_CAUSE_NAMES[c], (unsigned long)causes[c]);
                if (written < 0 || (size_t)written >= sizeof(breakdown) - used) break;
                used += written;
            }

            char topInfo[64] = "";
            if (topChannel != FAILURE_CHANNEL_NONE) {
                // Label read without the channel mutex (restart is imminent, a torn label is harmless)
                snprintf(topInfo, sizeof(topInfo), "; top channel %u '%s' %lu", topChannel, _channelData[topChannel].label, (unsigned long)topChannelCount);
            }

            LOG_FATAL("Too many failures (%lu in %llu s, %llu readings accepted) in ADE7953 communication or readings: %s%s. Resetting device",
                (unsigned long)_failureCount, (millis64() - _firstFailureTime) / 1000, acceptedReadings, used ? breakdown : "no cause recorded", topInfo);
            setRestartSystem("Too many failures in ADE7953 communication or readings");

            // Reset the failure count and first failure time to avoid infinite loop of setting the restart
            _resetFailureWindow();
        }
    }

    void _recordCriticalFailure() {
        LOG_DEBUG("Recording critical failure for ADE7953 missed interrupt. Current RMS values: %ld voltage, %ld current (ch A) - %ld current (ch B)", 
            _readVoltageRms(), 
            _readCurrentRms(Ade7953Channel::A),
            _readCurrentRms(Ade7953Channel::B)
        );

        if (_criticalFailureCount == 0) _firstCriticalFailureTime = millis64();

        _criticalFailureCount++;
        _checkForTooManyCriticalFailures();
    }

    void _checkForTooManyCriticalFailures() {
        if (millis64() - _firstCriticalFailureTime > ADE7953_CRITICAL_FAILURE_RESET_TIMEOUT_MS && _criticalFailureCount > 0) {
            char critFailDurHuman[DURATION_FORMAT_BUFFER_SIZE];
            DurationFormat::humanizeDuration(millis64() - _firstCriticalFailureTime, critFailDurHuman, sizeof(critFailDurHuman));
            LOG_DEBUG("Critical failure timeout exceeded (%s). Resetting critical failure count (reached %lu)",
                critFailDurHuman, _criticalFailureCount);
            
            _criticalFailureCount = 0;
            _firstCriticalFailureTime = 0;
            
            return;
        }

        // Progressive warning system
        const uint32_t warningThreshold = ADE7953_MAX_CRITICAL_FAILURES_BEFORE_REBOOT / 2;
        const uint32_t almostThreshold = ADE7953_MAX_CRITICAL_FAILURES_BEFORE_REBOOT - 5;
        if (_criticalFailureCount == warningThreshold) { // Not >= since we want to log this only once
            LOG_WARNING("Critical failures reaching concerning level (%lu/%lu) - missed ADE7953 interrupts", 
                _criticalFailureCount, ADE7953_MAX_CRITICAL_FAILURES_BEFORE_REBOOT);
        } else if (_criticalFailureCount == almostThreshold) { // Not >= since we want to log this only once
            LOG_WARNING("Critical failures approaching reboot threshold (%lu/%lu) - system stability at risk", 
                _criticalFailureCount, ADE7953_MAX_CRITICAL_FAILURES_BEFORE_REBOOT);
        }

        if (_criticalFailureCount >= ADE7953_MAX_CRITICAL_FAILURES_BEFORE_REBOOT) {
            LOG_FATAL("Too many critical failures (%lu) - missed ADE7953 interrupts. Rebooting device for recovery", _criticalFailureCount);
            setRestartSystem("Too many missed ADE7953 interrupts - system recovery required");

            // Reset the critical failure count and first failure time to avoid infinite loop of setting the restart
            _criticalFailureCount = 0;
            _firstCriticalFailureTime = 0;
        }
    }

    bool _verifyLastSpiCommunication(uint16_t expectedAddress, uint8_t expectedBits, int32_t expectedData, bool signedData, bool wasWrite) 
    {
        // To verify
        int32_t lastAddress = readRegister(LAST_ADD_16, BIT_16, false, false);
        if (lastAddress != expectedAddress) {
            LOG_WARNING(
                "Last address %ld (0x%04lX) (write: %d) does not match expected %ld (0x%04lX). Expected data %ld (0x%04lX)", 
                lastAddress, lastAddress, 
                wasWrite, 
                expectedAddress, expectedAddress, 
                expectedData, expectedData);
            return false;
        }
        
        int32_t lastOp = readRegister(LAST_OP_8, BIT_8, false, false);
        if (wasWrite && lastOp != LAST_OP_WRITE_VALUE) {
            LOG_WARNING("Last operation was not a write (expected %d, got %ld)", LAST_OP_WRITE_VALUE, lastOp);
            return false;
        } else if (!wasWrite && lastOp != LAST_OP_READ_VALUE) {
            LOG_WARNING("Last operation was not a read (expected %d, got %ld)", LAST_OP_READ_VALUE, lastOp);
            return false;
        }    
        
        // Select the appropriate LAST_RWDATA register based on the bit size
        uint16_t dataRegister;
        uint8_t dataRegisterBits;
        
        if (expectedBits == BIT_8) {
            dataRegister = LAST_RWDATA_8;
            dataRegisterBits = BIT_8;
        } else if (expectedBits == BIT_16) {
            dataRegister = LAST_RWDATA_16;
            dataRegisterBits = BIT_16;
        } else if (expectedBits == BIT_24) {
            dataRegister = LAST_RWDATA_24;
            dataRegisterBits = BIT_24;
        } else { // 32 bits or any other value defaults to 32-bit register
            dataRegister = LAST_RWDATA_32;
            dataRegisterBits = BIT_32;
        }
        
        int32_t lastData = readRegister(dataRegister, dataRegisterBits, signedData, false);
        if (lastData != expectedData) {
            LOG_WARNING("Last data %ld does not match expected %ld", lastData, expectedData);
            return false;
        }

        LOG_VERBOSE("Last communication verified successfully (register: 0x%04lX)", dataRegister);
        return true;
    }

    // LOG_DEBUG in these validate functions since while the value may be out of boundaries, there could be a reason
    // (e.g. low currents) that make the error handled. So the actual LOG_WARNING or similar will be handled one level up
    bool _validateVoltage(float value) {
        if (!isValueInRange(value, VALIDATE_VOLTAGE_MIN, VALIDATE_VOLTAGE_MAX)) {
            LOG_DEBUG("Voltage %.1f V out of range (%.1f - %.1f V)", value, VALIDATE_VOLTAGE_MIN, VALIDATE_VOLTAGE_MAX);
            return false;
        }
        return true;
    }

    bool _validateCurrent(float value) {
        if (!isValueInRange(value, VALIDATE_CURRENT_MIN, VALIDATE_CURRENT_MAX)) {
            LOG_DEBUG("Current %.3f A out of range (%.3f - %.3f A)", value, VALIDATE_CURRENT_MIN, VALIDATE_CURRENT_MAX);
            return false;
        }
        return true;
    }

    bool _validatePower(float value) {
        if (!isValueInRange(value, VALIDATE_POWER_MIN, VALIDATE_POWER_MAX)) {
            LOG_DEBUG("Power %.1f W out of range (%.1f - %.1f W)", value, VALIDATE_POWER_MIN, VALIDATE_POWER_MAX);
            return false;
        }
        return true;
    }

    bool _validatePowerFactor(float value) {
        if (!isValueInRange(value, VALIDATE_POWER_FACTOR_MIN, VALIDATE_POWER_FACTOR_MAX)) {
            LOG_DEBUG("Power factor %.3f out of range (%.3f - %.3f)", value, VALIDATE_POWER_FACTOR_MIN, VALIDATE_POWER_FACTOR_MAX);
            return false;
        }
        return true;
    }

    bool _validateGridFrequency(float value) {
        if (!isValueInRange(value, VALIDATE_GRID_FREQUENCY_MIN, VALIDATE_GRID_FREQUENCY_MAX)) {
            LOG_DEBUG("Grid frequency %.1f Hz out of range (%.1f - %.1f Hz)", value, VALIDATE_GRID_FREQUENCY_MIN, VALIDATE_GRID_FREQUENCY_MAX);
            return false;
        }
        return true;
    }

    // Utility functions
    // =================

    /**
     * Update the power variability tracker for a channel using exponential moving average.
     * Called after each successful meter reading to track how much the power is changing.
     */
    static void _updateVariability(uint8_t channelIndex, float newActivePower) {
        if (channelIndex >= globalHwProfile->totalChannelCount) return;
        
        // Skip variability computation on the very first reading (prevActivePower is 0 from init)
        // to avoid inflating the variability score with the initial power value
        if (_prevActivePower[channelIndex] == 0.0f && _powerVariability[channelIndex] == 0.0f) {
            _prevActivePower[channelIndex] = newActivePower;
            return;
        }

        float delta = fabsf(newActivePower - _prevActivePower[channelIndex]);
        _powerVariability[channelIndex] = VARIABILITY_EMA_ALPHA * delta + (1.0f - VARIABILITY_EMA_ALPHA) * _powerVariability[channelIndex];
        _prevActivePower[channelIndex] = newActivePower;
    }

    /**
     * Recalculate dynamic weights for all channels based on power magnitude and variability.
     * Uses a Weighted Deficit Round-Robin (WDRR) approach:
     * - Power share: channels with higher absolute power get more sampling
     * - Variability: channels with rapidly changing power get more sampling
     * - Minimum base: every active channel gets a minimum weight to prevent starvation
     */
    static void _recalculateWeights() {
        const uint8_t count = globalHwProfile->totalChannelCount;

        // Gather the per-channel inputs for the pure WDRR weight computation
        // (MeterLogic::computeWeights handles the power/variability shares, the
        // grid/battery multiplier, the conduction-gated polarity boost, and the
        // NaN guards). Reads of _meterValues / _powerVariability here are unlocked,
        // matching the original meter-task access pattern.
        MeterLogic::ChannelWeightInput inputs[MAX_CHANNEL_COUNT] = {};
        for (uint8_t i = 0; i < count; i++) {
            inputs[i].active = _channelData[i].active;
            inputs[i].activePower = _meterValues[i].activePower;
            inputs[i].variability = _powerVariability[i];
            // A held arm (setup phase check on a three-phase install) gets no boost: it cannot vote.
            inputs[i].armed = _channelData[i]._pendingPolarityCheck && !_polarityHeld(_channelData[i].role);
            inputs[i].role = _channelData[i].role;
            inputs[i].conducting = _lastConducting[i];
        }

        const MeterLogic::WeightConfig cfg{
            WEIGHT_POWER_SHARE, WEIGHT_VARIABILITY, WEIGHT_MIN_BASE,
            WEIGHT_ARMED_BOOST, WEIGHT_ROLE_PRIORITY_MULT
        };

        // startIndex = 1: channel 0 is read separately, outside the rotation
        // (computeWeights zeroes its weight for us).
        MeterLogic::computeWeights(inputs, count, 1, cfg, _channelWeight);
    }

    /**
     * Find the next active channel to read using Weighted Deficit Round-Robin (WDRR).
     *
     * Each channel accumulates a deficit proportional to its weight on every call.
     * The channel with the highest deficit is selected, and its deficit is decremented.
     * This naturally ensures higher-weight channels are read more frequently while
     * every active channel is eventually serviced (no starvation thanks to the fact that)
     * the deficit accumulates over time even for low-weight channels, so for "infinite"
     * time, its weight will eventually surpass the one of hight priority channel
     */
    uint8_t _findNextActiveChannel(uint8_t currentChannel) {
        (void)currentChannel; // No longer needed for state tracking

        const uint8_t count = globalHwProfile->totalChannelCount;

        // Snapshot the active flags once (atomic bool reads, unlocked - matches the
        // original access pattern) and reuse them for every WDRR step below.
        bool active[MAX_CHANNEL_COUNT] = {};
        for (uint8_t i = 0; i < count; i++) active[i] = _channelData[i].active;

        // Starvation watchdog (fix for issue #149): hard upper bound on the time
        // between successful reads for any active mux channel (throttling in
        // MeterLogic::pickStarvedChannel). Reset the pick's deficit so it does not
        // immediately re-win the argmax. lastMillis is deliberately left alone: it is
        // the energy-integration base (issue #253).
        // Hold _meterValuesMutex around the 64-bit reads + write: a 32-bit ESP32
        // cannot atomically store a uint64_t, so a concurrent setChannelData
        // baseline write could otherwise be torn-read here.
        uint8_t starvedChannel = INVALID_CHANNEL;
        uint64_t starvedGap = 0;
        if (acquireMutex(&_meterValuesMutex)) {
            uint64_t nowMillis = millis64(); // under the mutex, so no lastMillis written before it is ahead of it
            uint64_t lastMs[MAX_CHANNEL_COUNT] = {};
            for (uint8_t i = 0; i < count; i++) lastMs[i] = _meterValues[i].lastMillis;
            starvedChannel = MeterLogic::pickStarvedChannel(lastMs, _lastForcedPickMillis, active, count, 1, nowMillis, CHANNEL_MAX_GAP_MS);
            if (starvedChannel != INVALID_CHANNEL) starvedGap = nowMillis - lastMs[starvedChannel];
            releaseMutex(&_meterValuesMutex);
        }
        if (starvedChannel != INVALID_CHANNEL) {
            // Can happen with high-power channels alongside static 0 W ones, so it is
            // not an error per se (hence DEBUG level).
            char starvedGapHuman[DURATION_FORMAT_BUFFER_SIZE];
            DurationFormat::humanizeDuration(starvedGap, starvedGapHuman, sizeof(starvedGapHuman));
            LOG_DEBUG(
                "%s (%u): scheduler starvation, %s since last read; force-picking",
                _channelData[starvedChannel].label, starvedChannel, starvedGapHuman
            );
            _channelDeficit[starvedChannel] = 0.0f;
            return starvedChannel;
        }

        // Gain phase: add each active channel's weight to its deficit (NaN-guarded
        // and symmetrically clamped). Done BEFORE the priority-claim loop so a
        // channel taking the priority slot still has its deficit advanced this round
        // (fix for issue #149 - the priority branch used to return early and skip the
        // gain phase, leaving the claiming channel one round behind).
        MeterLogic::wdrrAccumulate(_channelWeight, _channelDeficit, active, count, 1, MAX_CHANNEL_DEFICIT_BOUND);

        // One-shot priority override: a freshly activated channel jumps the WDRR queue
        // for exactly one read so the user gets immediate data (and so the polarity
        // check runs without waiting for a normal slot). Take _channelDataMutex for
        // the test-and-clear so a concurrent re-arm cannot be lost. Priority pick is a
        // freebie: no deficit decrement, since the channel has not consumed a slot.
        for (uint8_t i = 1; i < count; i++) {
            if (!_channelData[i].active) continue; // live read (a channel may have just activated)
            bool claim = false;
            if (acquireMutex(&_channelDataMutex)) {
                if (_channelData[i]._pendingPriorityRead) {
                    _channelData[i]._pendingPriorityRead = false;
                    claim = true;
                }
                releaseMutex(&_channelDataMutex);
            }
            if (claim) return i;
        }

        // Pick the highest-deficit active channel, with a round-robin tie-break so
        // that equal deficits (e.g. a fleet of idle channels) rotate instead of the
        // lowest index monopolising the scheduler. Decrements the winner and advances
        // _wdrrCursor.
        return MeterLogic::wdrrPick(_channelDeficit, active, count, 1, &_wdrrCursor);
    }

    const char* _irqstataBitName(uint32_t bit) {
        switch (bit) {
            case IRQSTATA_AEHFA_BIT:       return "AEHFA";
            case IRQSTATA_VAREHFA_BIT:     return "VAREHFA";
            case IRQSTATA_VAEHFA_BIT:      return "VAEHFA";
            case IRQSTATA_AEOFA_BIT:       return "AEOFA";
            case IRQSTATA_VAREOFA_BIT:     return "VAREOFA";
            case IRQSTATA_VAEOFA_BIT:      return "VAEOFA";
            case IRQSTATA_AP_NOLOADA_BIT:  return "AP_NOLOADA";
            case IRQSTATA_VAR_NOLOADA_BIT: return "VAR_NOLOADA";
            case IRQSTATA_VA_NOLOADA_BIT:  return "VA_NOLOADA";
            case IRQSTATA_APSIGN_A_BIT:    return "APSIGN_A";
            case IRQSTATA_VARSIGN_A_BIT:   return "VARSIGN_A";
            case IRQSTATA_ZXTO_IA_BIT:     return "ZXTO_IA";
            case IRQSTATA_ZXIA_BIT:        return "ZXIA";
            case IRQSTATA_OIA_BIT:         return "OIA";
            case IRQSTATA_ZXTO_BIT:        return "ZXTO";
            case IRQSTATA_ZXV_BIT:         return "ZXV";
            case IRQSTATA_OV_BIT:          return "OV";
            case IRQSTATA_WSMP_BIT:        return "WSMP";
            case IRQSTATA_CYCEND_BIT:      return "CYCEND";
            case IRQSTATA_SAG_BIT:         return "SAG";
            case IRQSTATA_RESET_BIT:       return "RESET";
            case IRQSTATA_CRC_BIT:         return "CRC";
            default:                       return "UNKNOWN";
        }
    }

    void _printMeterValues(uint8_t channelIndex) {
        MeterValues meterValues;
        ChannelData channelData(channelIndex);
        
        if (!getMeterValues(meterValues, channelIndex) ||
            !getChannelData(channelData, channelIndex)) 
        {
            return;
        }

        LOG_DEBUG(
            "%s (%u): %.1f V | %.3f A || %.1f W | %.1f VAR | %.1f VA | %.1f%% || %.3f Wh <- | %.3f Wh -> | %.3f VARh <- | %.3f VARh -> | %.3f VAh", 
            channelData.label,
            channelData.index,
            meterValues.voltage,
            meterValues.current,
            meterValues.activePower,
            meterValues.reactivePower,
            meterValues.apparentPower,
            meterValues.powerFactor * 100.0f,
            meterValues.activeEnergyImported,
            meterValues.activeEnergyExported,
            meterValues.reactiveEnergyImported,
            meterValues.reactiveEnergyExported,
            meterValues.apparentEnergy
        );
    }

    TaskInfo getMeterReadingTaskInfo()
    {
        return getTaskInfoSafely(_meterReadingTaskHandle, ADE7953_METER_READING_TASK_STACK_SIZE, &_meterReadingHeartbeat);
    }

    TaskInfo getEnergySaveTaskInfo()
    {
        return getTaskInfoSafely(_energySaveTaskHandle, ADE7953_ENERGY_SAVE_TASK_STACK_SIZE, &_energySaveHeartbeat);
    }

    TaskInfo getHourlyCsvTaskInfo()
    {
        return getTaskInfoSafely(_hourlyCsvSaveTaskHandle, ADE7953_HOURLY_CSV_SAVE_TASK_STACK_SIZE, &_hourlyCsvHeartbeat);
    }

    TaskInfo getGridSamplerTaskInfo()
    {
        return getTaskInfoSafely(_gridSamplerTaskHandle, ADE7953_GRID_SAMPLER_TASK_STACK_SIZE, &_gridSamplerHeartbeat);
    }

    // Waveform capture API
    // ====================

    bool startWaveformCapture(uint8_t channelIndex) {
        if (!isChannelActive(channelIndex)) {
            LOG_WARNING("Invalid channel index for waveform capture: %u", channelIndex);
            return false;
        }

        // Check if buffers were allocated successfully at startup
        if (_captureState == CaptureState::ERROR) {
            LOG_ERROR("Cannot start capture, buffer allocation failed at startup");
            return false;
        }

        // Check if another capture is already in progress or armed
        if (_captureState != CaptureState::IDLE && _captureState != CaptureState::COMPLETE) {
            LOG_WARNING("Cannot start capture, another capture is already in progress (state: %u)", static_cast<uint8_t>(_captureState));
            return false;
        }

        _captureRequestedChannel = channelIndex;
        _captureState = CaptureState::ARMED;
        LOG_DEBUG("Waveform capture armed for channel %u", channelIndex);
        return true;
    }

    uint8_t getWaveformCaptureChannel() {
        return _captureChannel;
    }

    CaptureState getWaveformCaptureStatus() {
        return _captureState;
    }

    uint16_t getWaveformCaptureData(int32_t* vBuffer, int32_t* iBuffer, uint64_t* microsBuffer, uint16_t bufferSize) {
        if (!vBuffer || !iBuffer || !microsBuffer) {
            LOG_ERROR("Invalid buffer pointers provided to getWaveformCaptureData");
            return 0;
        }

        if (_captureState != CaptureState::COMPLETE) {
            return 0; // No data ready
        }

        if (_captureRequestedChannel == INVALID_CHANNEL || _captureChannel == INVALID_CHANNEL) {
            LOG_ERROR("Invalid capture channel state (requested: %u, captured: %u)", _captureRequestedChannel, _captureChannel);
            return 0;
        }

        uint16_t samplesToCopy = (bufferSize < _captureSampleCount) ? bufferSize : _captureSampleCount;
        memcpy(vBuffer, _voltageWaveformBuffer, samplesToCopy * sizeof(int32_t));
        memcpy(iBuffer, _currentWaveformBuffer, samplesToCopy * sizeof(int32_t));
        memcpy(microsBuffer, _microsWaveformBuffer, samplesToCopy * sizeof(uint64_t));

        // Reset state to allow for a new capture
        _captureState = CaptureState::IDLE;
        _captureRequestedChannel = INVALID_CHANNEL;
        _captureChannel = INVALID_CHANNEL;

        LOG_DEBUG("Retrieved %u waveform samples", samplesToCopy);
        return samplesToCopy;
    }

    bool getWaveformCaptureAsJson(JsonDocument& jsonDocument) {
        if (_captureState != CaptureState::COMPLETE) {
            LOG_DEBUG("No waveform data ready for JSON serialization (state: %u)", static_cast<uint8_t>(_captureState));
            return false;
        }

        if (_captureRequestedChannel == INVALID_CHANNEL || _captureChannel == INVALID_CHANNEL) {
            LOG_ERROR("Invalid capture channel state for JSON serialization (requested: %u, captured: %u)", _captureRequestedChannel, _captureChannel);
            return false;
        }

        // Add metadata to the root object
        jsonDocument["channelIndex"] = _captureChannel;
        jsonDocument["sampleCount"] = _captureSampleCount;
        jsonDocument["captureStartUnixMillis"] = _captureStartUnixMillis;
        jsonDocument["captureStartMicros"] = _captureStartMicros;
        
        // Add phase information
        const Phase voltagePhase = getVoltagePhase();
        const bool noNeutral = _noNeutral;
        Phase currentPhase = _channelData[_captureChannel].phase;
        const float phaseShift = PhaseUtils::channelShiftDeg(voltagePhase, currentPhase) +
            PhaseUtils::channelReference(currentPhase, noNeutral, _channelData[_captureChannel].lineCurrent).rotationDeg;

        jsonDocument["voltagePhase"] = static_cast<uint32_t>(voltagePhase);
        jsonDocument["currentPhase"] = static_cast<uint32_t>(currentPhase);
        jsonDocument["phaseShiftDegrees"] = roundToDecimals(phaseShift, 0);

        // Create JSON arrays for voltage, current, and microseconds (only scaled values)
        JsonArray voltageArray = jsonDocument["voltage"].to<JsonArray>();
        JsonArray currentArray = jsonDocument["current"].to<JsonArray>();
        JsonArray microsArray = jsonDocument["microsDelta"].to<JsonArray>();
        
        // Populate the arrays with scaled values only (leaner JSON)
        for (uint16_t i = 0; i < _captureSampleCount; i++) {
            voltageArray.add(roundToDecimals(float(_voltageWaveformBuffer[i]) * _voltPerLsbInstantaneous, VOLTAGE_DECIMALS));
            // HACK: computing the actual value needed for the real current instantaneous values is long. Times 2 is close enough
            currentArray.add(roundToDecimals(float(_currentWaveformBuffer[i]) * _channelData[_captureChannel].ctSpecification.aLsb * 2 * (_channelData[_captureChannel].reverse ? -1.0f : 1.0f), CURRENT_DECIMALS));
            microsArray.add(_microsWaveformBuffer[i]);
        }
        
        LOG_DEBUG("Serialized %u waveform samples to JSON for channel %u and cleared data", _captureSampleCount, _captureChannel);
        
        // Data has been "consumed" by serializing it. Reset for the next capture.
        _captureState = CaptureState::IDLE;
        _captureRequestedChannel = INVALID_CHANNEL;
        _captureChannel = INVALID_CHANNEL;

        return true;
    }
}