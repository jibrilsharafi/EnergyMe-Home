// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2025 Jibril Sharafi

#include "customwifi.h"

#include <atomic>
#include "custometh.h"
#include "customnet.h"
#include "taskprofiler.h"

namespace CustomWifi
{
  static TaskHeartbeat _heartbeat;

  // WiFi connection task variables
  static TaskHandle_t _wifiTaskHandle = NULL;
  
  // Counters
  static uint64_t _lastReconnectAttempt = 0;
  static int32_t _reconnectAttempts = 0; // Increased every disconnection, reset on stable (few minutes) connection
  // Deadline replacing the old blocking delay() after a disconnect: the task must stay
  // responsive during the grace window. 0 means disarmed.
  static uint64_t _disconnectDeadlineMs = 0;
  // The notify wait is shortened while a deadline is armed, so "wait timed out" no longer
  // implies "a full periodic interval elapsed". Gate the periodic check on its own clock.
  static uint64_t _lastPeriodicCheckMs = 0;
  static uint64_t _lastWifiConnectedMillis = 0; // Timestamp when WiFi was last fully connected (for lwIP stabilization)
  static IPAddress _lastMdnsIp; // Last IP for which mDNS was initialized; used to skip rebuild when IP unchanged
  static bool _mdnsInitialized = false;

  // WiFi event notification BITS for task communication. This target's FreeRTOS build sets
  // CONFIG_FREERTOS_TASK_NOTIFICATION_ARRAY_ENTRIES to 1, so there is exactly one 32-bit
  // notification word per task - no second index to hand any event class its own channel.
  // Bits are combined with eSetBits, which OR-accumulates concurrent notifications into
  // that one word, and are all drained together on the next wait. The previous scheme used
  // small sequential values with eSetValueWithOverwrite, where a later event silently
  // replaced an earlier one still waiting to be read: an AP_STADISCONNECTED landing before
  // the task drained a pending GOT_IP could discard it outright, stranding the device in
  // STA_CONNECTING with a working IP address that nothing ever acted on.
  static const uint32_t WIFI_EVENT_SHUTDOWN = (1UL << 0);
  static const uint32_t WIFI_EVENT_CONNECTED = (1UL << 1);
  static const uint32_t WIFI_EVENT_GOT_IP = (1UL << 2);
  static const uint32_t WIFI_EVENT_DISCONNECTED = (1UL << 3);
  static const uint32_t WIFI_EVENT_FORCE_RECONNECT = (1UL << 4);
  static const uint32_t WIFI_EVENT_NEW_CREDENTIALS = (1UL << 5);
  static const uint32_t WIFI_EVENT_AP_START = (1UL << 6);
  static const uint32_t WIFI_EVENT_AP_STACONNECTED = (1UL << 7);
  static const uint32_t WIFI_EVENT_AP_STADISCONNECTED = (1UL << 8);
  static const uint32_t WIFI_EVENT_CREDENTIALS_CLEARED = (1UL << 9);
  // Debug-only: an ARDUINO_EVENT_* this task does not otherwise act on. Best-effort by
  // design, same as the value it replaces - _lastUnknownWifiEvent is a plain overwrite, so a
  // second unknown event before the bit is drained just replaces which one gets logged.
  static const uint32_t WIFI_EVENT_UNKNOWN = (1UL << 10);
  static volatile int32_t _lastUnknownWifiEvent = -1;
  // Pure wake-up: the wired interface changed, so _serviceApLifecycle() (top of the loop)
  // must re-evaluate the AP and the network LED now, not at the next periodic tick.
  static const uint32_t WIFI_EVENT_WIRED_CHANGED = (1UL << 11);
  static const uint32_t WIFI_EVENT_AP_STOP = (1UL << 12); // Log-only: the SoftAP went down
  // startScan() found an association attempt in flight: cancel it and pause retries so the
  // scan can run (see WifiProvisioning::isScanHoldActive).
  static const uint32_t WIFI_EVENT_SCAN_REQUEST = (1UL << 13);
  // Another module borrowed the network LED layer (the web OTA's purple blink) and gave it
  // back: re-assert what this task shows there.
  static const uint32_t WIFI_EVENT_LED_REFRESH = (1UL << 14);

  // Task state management
  static bool _taskShouldRun = false;
  static bool _eventsEnabled = false;
  
  static char _pendingSSID[WIFI_SSID_BUFFER_SIZE] = {0};
  static char _pendingPassword[WIFI_PASSWORD_BUFFER_SIZE] = {0};
  static bool _hasPendingCredentials = false;

  // Static-IP configuration submitted with the credentials (setup page advanced
  // section). Saved and applied by the WiFi task only after the credential write
  // succeeds, so a rejected write cannot leave a half-provisioned network config.
  static WifiConfiguration _pendingNetworkConfig;
  static bool _hasPendingNetworkConfig = false;
  static const char *_pendingRestartReason = nullptr;

  // Guards the credential + network-config handoff between the web-server task and
  // the WiFi task. A second submission is rejected while one is still queued.
  static SemaphoreHandle_t _pendingCredentialsMutex = nullptr;

  // Outcome of the last credential write. setCredentials() returns the moment the request
  // is queued, so the HTTP response is sent before the write is even attempted; the status
  // endpoint reports this so a failed store is visible instead of silently discarded.
  // Lock-free single-word read, same discipline as _publishedState.
  static volatile bool _lastCredentialWriteFailed = false;

  // Diagnostic info for fallback portal. _lastAttemptedSSID is written by the WiFi task;
  // _lastDisconnectReason/SSID/BSSID/RSSI are written from the arduino_events task inside
  // _onWiFiEventWithInfo, which forbids logging or anything else that might block - so a
  // spinlock, not a semaphore, guards the char buffers here. Both are read from whichever
  // task serves the diagnostics endpoint. Unguarded, a reader landing mid-write on
  // either buffer could see a torn mix of the old and new string. Only copies run under it:
  // never an esp_wifi_* call, which can block on the driver's API mutex (#295).
  static portMUX_TYPE _disconnectDiagMux = portMUX_INITIALIZER_UNLOCKED;
  static char _lastAttemptedSSID[WIFI_SSID_BUFFER_SIZE] = {0};
  static uint8_t _lastDisconnectReason = 0;
  static char _lastDisconnectSSID[WIFI_SSID_BUFFER_SIZE] = {0};
  static char _lastDisconnectBSSID[MAC_ADDRESS_BUFFER_SIZE] = {0};
  static int8_t _lastDisconnectRSSI = 0;

  // Network configuration (static IP)
  static WifiConfiguration _configuration;
  static SemaphoreHandle_t _configMutex = nullptr;

  // Serializes the responder rebuild: the WiFi task calls _setupMdns on GOT_IP and
  // the eth task calls it via ensureMdnsStarted - a dual-connected Pro boot can do
  // both at once, and MDNS.end()/begin() interleaved from two tasks is a crash.
  // Created in begin(), before either task exists: creating it lazily at the first
  // call would race exactly the two callers it is there to separate.
  static SemaphoreHandle_t _mdnsMutex = NULL;

  // Provisioning state machine (pure logic in lib/wifi_provisioning, unit-tested there).
  // Owned by the WiFi task: only the task mutates _provisioning.
  static WifiProvisioning::Context _provisioning;
  // Lock-free snapshot of _provisioning.state for readers on other tasks. The Phase 4
  // auth filter runs on the AsyncTCP task for every request and must not take a mutex,
  // so the task publishes the state here after every transition. A uint8_t-backed enum
  // is written atomically on this target; readers only ever compare it for equality.
  static volatile WifiProvisioning::State _publishedState = WifiProvisioning::State::STA_CONNECTING;

  // STA connect attempt in flight. 0 means no attempt is being timed. The timeout is
  // extended after a power reset so a household blip, which also reboots the router,
  // does not count failures and raise a SoftAP while the router is still booting (D11).
  static uint64_t _connectDeadlineMs = 0;
  static uint32_t _connectTimeoutMs = 0;

  // SoftAP + captive DNS state. Only the WiFi task touches these.
  static DNSServer _dnsServer;
  static bool _dnsRunning = false;
  static bool _apRaised = false;
  // Written from the AsyncTCP task by startScan(), read there too. The WiFi task never touches
  // it, so the only writer is the request path and no synchronisation is needed for it alone.
  static uint64_t _lastScanStartedMs = 0;
  // A scan that is waiting for the WiFi task to pause its retries, 0 when none. AsyncTCP only,
  // same as _lastScanStartedMs.
  static uint64_t _scanRequestedAtMs = 0;
  // Start of the retry pause granted to a scan request, 0 when none. WiFi task only.
  static uint64_t _scanHoldStartedAtMs = 0;

  // Host-order snapshot of the SoftAP address, 0 when no AP is up. Published here so the
  // auth carve-out filter can compare against it without calling WiFi.softAPIP(), which is an
  // esp_netif_get_ip_info() call and runs on the AsyncTCP task for every request to every path.
  // Host order rather than the raw IPAddress dword for the reason _toHostOrder() documents.
  // A uint32_t is written atomically on this target and readers only compare it for equality.
  static volatile uint32_t _apAddressHostOrder = 0;
  static volatile uint8_t _apCidr = 0; // Written before _apAddressHostOrder is published

  // DNS servers the station brought (lease or static config), as raw IPAddress dwords. lwIP
  // keeps ONE resolver list for every netif, so WiFi.STA.dnsIP() reads whatever the last lease
  // on ANY interface wrote; custometh puts these back when WiFi carries the traffic.
  // Single-word stores, read lock-free from the eth task.
  static volatile uint32_t _staDns[2] = {0, 0};

  // Private helper functions
  static void _onWiFiEvent(WiFiEvent_t event);
  static void _onWiFiEventWithInfo(WiFiEvent_t event, WiFiEventInfo_t info);
  static const char* _getDisconnectReasonString(uint8_t reason);
  static void _wifiConnectionTask(void *parameter);
  static void _startStaAttempt();
  static void _serviceConnectDeadline();
  static void _serviceScanHold();
  static void _serviceApLifecycle();
  static void _reconcileApWithState();
  static bool _raiseAp();
  static void _tearDownAp();
  static void _serviceDns(bool ethServiceable);
  static void _readStoredSsid(char *out, size_t outSize);
  static void _handleSuccessfulConnection();
  static bool _setupMdns();
  static bool _setupMdnsLocked();
  static void _cleanup();
  static void _startWifiTask();
  static void _stopWifiTask();
  static bool _testConnectivity();
  static void _forceReconnectInternal();
  static void _serviceDisconnectDeadline();
  static void _countFailedAttempt(const char *what);
  // Outage log state (see _countFailedAttempt()). WiFi task only.
  static uint64_t _outageStartedMs = 0; // Link lost or first failed attempt, 0 while online
  static uint64_t _lastOutageSummaryMs = 0;
  static uint64_t _outageSummaryIntervalMs = WIFI_OUTAGE_SUMMARY_INTERVAL_MS; // Doubles per summary
  static void _resetOutageLog();
  static uint32_t _outageFailedAttempts = 0;
  static bool _attemptRefused = false; // The attempt in flight was refused to start
  static bool _hasStoredCredentials();
  static bool _hasCredentialsWorthRetrying();
  static void _feedProvisioning(WifiProvisioning::Event event);
  static bool _isPowerReset();
  static void _resolveApPassword(char* out, size_t outSize);
  static uint32_t _toHostOrder(const IPAddress &address);
  static IPAddress _fromHostOrder(uint32_t value);
  static bool _applyApSelectionPolicy(wifi_config_t &config);
  static bool _ensureStoredApSelectionPolicy();
  // Telemetry state, shared by the WiFi and eth tasks (both request it) and the one-shot
  // telemetry task, guarded by _telemetryMux
  static portMUX_TYPE _telemetryMux = portMUX_INITIALIZER_UNLOCKED;
  static bool _telemetrySent = false; // Ensures telemetry is sent only once per boot
  static bool _telemetryTaskRunning = false;
  static uint8_t _telemetryAttempts = 0;
  static uint64_t _telemetryLastAttemptMs = 0;
  static void _telemetryTask(void* parameter);
  static bool _sendOpenSourceTelemetryBlocking();
  static bool _powerResetGraceUsed = false; // The extended post-power-cut timeout is for the first attempt only

  // Network configuration helpers
  static void _loadConfiguration();
  static void _saveConfigurationToPreferences(const WifiConfiguration &config);
  static void _applyNetworkConfiguration();
  static bool _validateJsonConfiguration(JsonDocument &jsonDocument, bool partial);
  static bool _validateConfiguration(const WifiConfiguration &config);
  static bool _configuredSubnet(const char *ip, const char *subnet, WifiProvisioning::Subnet &out);
  static void _serviceStaticIpHealth(bool internetReachable);
  static uint8_t _getStaticBootFails();
  static void _setStaticBootFails(uint8_t count);
  // Static-IP health state, reset each boot. _staticIpApplied: the static IP was actually applied
  // (not skipped by the backstop). _staticBackstopCleared: the boot-fail counter has been cleared
  // this boot. _staticRecoveryResolved: DHCP auto-recovery has confirmed internet or already fired.
  static bool _staticIpApplied = false;
  static bool _staticBackstopCleared = false;
  static bool _staticRecoveryResolved = false;
  static uint8_t _staticInternetFailStreak = 0;

  bool begin()
  {
    if (_wifiTaskHandle != NULL)
    {
      LOG_DEBUG("WiFi task is already running");
      return true;
    }

    LOG_DEBUG("Starting WiFi...");

    // This has to be before everything else to ensure the hostname is actually set
    char hostname[WIFI_HOSTNAME_BUFFER_SIZE];
    snprintf(hostname, sizeof(hostname), "%s-%.*s", WIFI_HOSTNAME_PREFIX, WIFI_HOSTNAME_DEVICE_ID_LENGTH, DEVICE_ID);
    WiFi.setHostname(hostname); // Allow for easier identification in the router/network client list

    // This loop owns the connect path, so Arduino must not also drive one. With
    // auto-reconnect on, STAClass re-calls esp_wifi_connect() the instant a disconnect
    // arrives, and ESP-IDF then refuses esp_wifi_set_config() with "sta is connecting,
    // cannot set config". On hardware that meant a device which could not associate could
    // not be given new credentials either: 12 consecutive submissions were accepted by the
    // API and discarded by the driver. It also made every _startStaAttempt() a no-op whose
    // 10 s deadline expired into a failure that never actually ran.
    WiFi.setAutoReconnect(false);
    WiFi.persistent(true);
    
    // APSTA from boot rather than switching modes later: adding or removing the AP bit
    // leaves the STA interface untouched (WiFiGenericClass::mode only enables/disables an
    // interface whose bit actually changed), but creating the AP netif once here keeps the
    // raise path to a single softAP() call.
    WiFi.mode(WIFI_AP_STA);

    // Mode alone DOES broadcast. persistent(true) above leaves ESP-IDF's storage on FLASH,
    // so esp_wifi_set_mode(APSTA) restores whatever SoftAP config was last written to NVS
    // and starts beaconing it immediately - on the default 192.168.4.1, because the netif
    // addressing is not part of that config. Observed on hardware: a device sitting in
    // STA_ONLY on the LAN reported apServing true with apIp 192.168.4.1 and served its web
    // interface there, with _raiseAp() never having run.
    //
    // That is not cosmetic. _apAddressHostOrder stays 0 for an AP nobody raised, so
    // isApAddress() is false for requests arriving on it: the Modbus TCP block and the
    // authentication carve-out both key off that test and both read the rogue AP as if it
    // were the LAN. It also pins apServing true forever, which makes CustomNet::isNetworkServiceable()
    // unconditionally true and stops the health check from ever restarting a dead device.
    //
    // Clear it before anything can associate. This also erases the stale NVS copy, so a
    // device that has been running the old behaviour stops resurrecting it every boot.
    WiFi.softAPdisconnect(true);
    WiFi.setSleep(false); // Disable WiFi sleep to prevent handshake timeouts

    // Load persisted network configuration, applying defaults and writing them back to
    // NVS on first boot (migration). Then apply the static IP before the connection
    // attempt so it takes effect for the initial join.
    _loadConfiguration();
    _applyNetworkConfiguration();

    // Register every WiFi event handler once, here, before any event can be posted.
    // NetworkEvents never defines NETWORK_EVENTS_MUTEX, so _cbEventList is a plain
    // std::vector mutated without a lock while the arduino_events task iterates it.
    // Registering later (mid-connection) can reallocate the vector under that
    // iteration, which is a use-after-free and the most plausible cause of the
    // crash previously worked around by delaying registration.
    //
    // Registration is not the same as delivery: _onWiFiEvent gates on _eventsEnabled,
    // which stays false until the initial connection completes. Enabling it here too
    // would let a bit land in the notification word before anything is ready to act on
    // it, for the first xTaskNotifyWait to consume as stale.
    WiFi.onEvent(_onWiFiEventWithInfo);
    WiFi.onEvent(_onWiFiEvent);

    if (!createMutexIfNeeded(&_mdnsMutex)) return false;
    if (!createMutexIfNeeded(&_pendingCredentialsMutex)) return false;

    // Start WiFi connection task
    _startWifiTask();
    
    return _wifiTaskHandle != NULL;
  }

  void stop()
  {
    _stopWifiTask();

    // Disconnect WiFi and clean up
    if (WiFi.isConnected())
    {
      LOG_DEBUG("Disconnecting WiFi...");
      WiFi.disconnect(true);
      delay(1000); // Allow time for disconnection
      _cleanup();
    }
  }

  bool isFullyConnected(bool requireInternet) // NOTE: as this can be quite "heavy", use it only where actually needed 
  {
    // Check if WiFi is connected and has an IP address (it can happen that WiFi is connected but no IP assigned)
    if (!WiFi.isConnected() || WiFi.localIP() == IPAddress(0, 0, 0, 0)) return false;

    // Ensure lwIP network stack has had time to stabilize after connection
    // This prevents DNS/UDP crashes when services try to connect too quickly
    if (_lastWifiConnectedMillis > 0 && (millis64() - _lastWifiConnectedMillis) < WIFI_LWIP_STABILIZATION_DELAY) return false;

    if (requireInternet) return _testConnectivity();
    return true;
  }

  bool isApServing()
  {
    return WiFi.AP.started() && WiFi.softAPIP() != IPAddress(0, 0, 0, 0);
  }

  bool isApAddress(const IPAddress &address)
  {
    uint32_t apAddress = _apAddressHostOrder;
    if (apAddress == 0) return false; // No AP up: nothing can match
    return _toHostOrder(address) == apAddress;
  }

  bool isApConnection(const IPAddress &localAddress, const IPAddress &remoteAddress)
  {
    return WifiProvisioning::isApPeer(_toHostOrder(localAddress), _toHostOrder(remoteAddress),
                                      _apAddressHostOrder, _apCidr);
  }

  WifiProvisioning::State getProvisioningState()
  {
    return _publishedState;
  }

  // Network scan for the provisioning UI.
  //
  // Async on purpose: WiFi.scanNetworks() blocking would stall the WiFi task for seconds,
  // which is what this whole rework exists to avoid. Results are cached so a polling UI
  // does not restart a scan on every request - and, more importantly, so a scan is never
  // started while one is already running.
  //
  // Every start, read and free of the scan result buffer happens on the AsyncTCP task, which
  // is single threaded. That is what makes the buffer safe to touch without a mutex, and it
  // is why the buffer is NOT freed from the WiFi task on AP teardown: that would race a
  // getScanResultsAsJson() mid-iteration over results the driver had just freed.
  // Set around the gateway's raw scan: a provisioning scan started meanwhile could
  // have Arduino's SCAN_DONE handler take (and free) the gateway's records.
  static std::atomic<bool> _gatewayScanActive{false};

  bool startScan()
  {
    if (WiFi.scanComplete() == WIFI_SCAN_RUNNING) return true; // Already in flight
    if (_gatewayScanActive) return false;                      // Radio busy for a gateway scan; the client polls again

    // Never scan while an association attempt is in flight: esp_wifi_scan_start returns
    // ESP_ERR_WIFI_STATE during connect, and on some paths it aborts the attempt.
    // _connectDeadlineMs belongs to the WiFi task and is read here, on the AsyncTCP task,
    // without synchronisation. A uint64_t is two stores on this 32-bit core, so the read can
    // tear, but only the zero/nonzero distinction is used and both tearing outcomes are
    // already handled: a spurious nonzero refuses one scan, and a spurious zero lets a scan
    // through that the driver then rejects with ESP_ERR_WIFI_STATE.
    //
    // Refusing is not enough on its own: a device retrying credentials that cannot work
    // starts the next attempt the moment the last one times out, so the radio is never
    // free and every scan was refused. Ask the WiFi task to cancel the attempt and pause
    // retries; the client's next poll then finds the radio free.
    if (_connectDeadlineMs != 0) {
      // An expired stamp belongs to a client that stopped polling: this is a new request
      // and gets its own full window, not an immediate give-up.
      if (_scanRequestedAtMs == 0 || millis64() - _scanRequestedAtMs >= WIFI_PROVISIONING_SCAN_HOLD_MIN_MS) {
        LOG_DEBUG("Scan requested during an association attempt - pausing retries");
        _scanRequestedAtMs = millis64();
      }
      if (_wifiTaskHandle != NULL) xTaskNotify(_wifiTaskHandle, WIFI_EVENT_SCAN_REQUEST, eSetBits);
      return false;
    }

    int16_t result = WiFi.scanNetworks(true /* async */, true /* show hidden */,
                                       false /* passive */, WIFI_SCAN_MS_PER_CHANNEL);
    if (result == WIFI_SCAN_FAILED) {
      LOG_WARNING("Failed to start WiFi scan");
      return false;
    }

    _scanRequestedAtMs = 0;
    _lastScanStartedMs = millis64();
    return true;
  }

  void getScanResultsAsJson(JsonDocument &jsonDocument, bool forceRescan)
  {
    int16_t count = WiFi.scanComplete();

    if (count == WIFI_SCAN_RUNNING) {
      jsonDocument["status"] = "running";
      jsonDocument["networks"].to<JsonArray>();
      return;
    }

    // A scan waiting for the retry pause: keep the client polling and start it as soon as
    // the radio is free. Past the hold minimum the pause is not coming, so give up.
    if (_scanRequestedAtMs != 0) {
      if (startScan() || millis64() - _scanRequestedAtMs < WIFI_PROVISIONING_SCAN_HOLD_MIN_MS) {
        jsonDocument["status"] = "running";
        jsonDocument["networks"].to<JsonArray>();
        return;
      }
      _scanRequestedAtMs = 0;
      jsonDocument["status"] = "unavailable";
      jsonDocument["networks"].to<JsonArray>();
      return;
    }

    if (count == WIFI_SCAN_FAILED) {
      // No scan has ever completed, or the last one failed. Kick one off so the next poll
      // has something, and tell the client to come back. A refused start that queued a
      // retry pause is still a scan on its way.
      bool started = startScan();
      jsonDocument["status"] = (started || _scanRequestedAtMs != 0) ? "running" : "unavailable";
      jsonDocument["networks"].to<JsonArray>();
      return;
    }

    // A completed set is served from cache, which is what stops a polling client restarting a
    // scan on every request. Two things override that.
    //
    // `forceRescan` is the user pressing "Scan again". Without it that button re-renders the
    // same cached list and never touches the radio, which is exactly the moment a user is
    // pressing it because the network they want is missing.
    //
    // The TTL is about heap, not freshness: a completed set is a calloc() of _scanCount
    // wifi_ap_record_t (WiFiScan.cpp:126), so it lands in internal RAM and a dense apartment
    // block makes it several kilobytes, and nothing frees it until another scan starts, which
    // on a device that provisioned successfully is never.
    bool stale = (millis64() - _lastScanStartedMs) > WIFI_SCAN_RESULTS_TTL_MS;

    if (forceRescan || stale) {
      // scanNetworks() calls scanDelete() itself before it starts (WiFiScan.cpp:77), so
      // starting the scan is what retires the old buffer. Deliberately NOT freeing first: a
      // rescan that cannot start right now would otherwise throw away a list the user is
      // still looking at.
      bool started = startScan();
      if (started || _scanRequestedAtMs != 0) {
        jsonDocument["status"] = "running";
        jsonDocument["networks"].to<JsonArray>();
        return;
      }

      if (stale) {
        // Nothing is going to refresh this set and the driver holds it in internal RAM, so
        // give the heap back even though it costs the client one empty poll. Freeing here, on
        // the AsyncTCP task, is what keeps the buffer single threaded (see startScan).
        WiFi.scanDelete();
        jsonDocument["status"] = "unavailable";
        jsonDocument["networks"].to<JsonArray>();
        return;
      }

      // Forced but the scan could not start: serve the cached set rather than nothing.
    }

    jsonDocument["status"] = "complete";
    jsonDocument["ageMs"] = millis64() - _lastScanStartedMs;

    JsonArray networks = jsonDocument["networks"].to<JsonArray>();
    for (int16_t i = 0; i < count && i < WIFI_SCAN_MAX_RESULTS; i++) {
      JsonObject network = networks.add<JsonObject>();
      network["ssid"] = WiFi.SSID(i);
      network["rssi"] = WiFi.RSSI(i);
      network["channel"] = WiFi.channel(i);
      network["secure"] = WiFi.encryptionType(i) != WIFI_AUTH_OPEN;
    }
  }

  // Raw IDF scan for the LAN gateway, separate from the provisioning scan above: Arduino's
  // scan buffer belongs to the AsyncTCP task, and Arduino's SCAN_DONE handler ignores a scan
  // it did not start (no WIFI_SCANNING_BIT), so it never takes these records. The driver
  // holds the AP list in internal RAM until it is read, which happens right here.
  GatewayScanResult scanForGateway(uint8_t channel, bool showHidden, wifi_ap_record_t *records, uint16_t cap,
                                   uint16_t *count, uint16_t *found)
  {
    *count = 0;
    *found = 0;
    wifi_mode_t mode = WIFI_MODE_NULL;
    if (esp_wifi_get_mode(&mode) != ESP_OK || (mode & WIFI_MODE_STA) == 0 || WiFi.AP.started()) {
      return GatewayScanResult::UNAVAILABLE;
    }
    // Same unsynchronised zero/nonzero read as startScan(): a torn value refuses one scan
    // or lets the driver refuse it with ESP_ERR_WIFI_STATE.
    if (_connectDeadlineMs != 0 || WiFi.scanComplete() == WIFI_SCAN_RUNNING) return GatewayScanResult::BUSY;

    wifi_scan_config_t config = {};
    config.channel = channel;
    config.show_hidden = showHidden;
    config.scan_type = WIFI_SCAN_TYPE_ACTIVE;
    config.scan_time.active.min = WIFI_GATEWAY_SCAN_MIN_MS_PER_CHANNEL;
    config.scan_time.active.max = WIFI_SCAN_MS_PER_CHANNEL;
    config.home_chan_dwell_time = WIFI_GATEWAY_SCAN_HOME_DWELL_MS;
    _gatewayScanActive = true;
    esp_err_t err = esp_wifi_scan_start(&config, true);
    _gatewayScanActive = false;
    if (err == ESP_ERR_WIFI_NOT_INIT || err == ESP_ERR_WIFI_NOT_STARTED) return GatewayScanResult::UNAVAILABLE;
    if (err == ESP_ERR_WIFI_STATE) return GatewayScanResult::BUSY;
    if (err != ESP_OK) {
      LOG_WARNING("Gateway WiFi scan failed: %s", esp_err_to_name(err));
      esp_wifi_clear_ap_list();
      return GatewayScanResult::FAILED;
    }

    esp_wifi_scan_get_ap_num(found);
    uint16_t n = cap;
    err = esp_wifi_scan_get_ap_records(&n, records); // frees the driver's whole list
    if (err != ESP_OK) {
      esp_wifi_clear_ap_list();
      return err == ESP_ERR_NO_MEM ? GatewayScanResult::NO_MEMORY : GatewayScanResult::FAILED;
    }
    *count = n;
    return GatewayScanResult::OK;
  }

  void getStoredSsid(char* out, size_t outSize)
  {
    if (out == nullptr || outSize == 0) return;
    _readStoredSsid(out, outSize);
  }

  bool lastCredentialWriteFailed()
  {
    return _lastCredentialWriteFailed;
  }

  void getDisconnectDiagnosticsAsJson(JsonDocument &jsonDocument)
  {
    // Snapshot under the spinlock into local, fixed-size buffers - fast and bounded, so
    // holding a critical section for it is safe. Building the JsonDocument itself can
    // allocate, which must not happen while the section is held.
    char attemptedSsid[WIFI_SSID_BUFFER_SIZE];
    uint8_t reason;
    char disconnectSsid[WIFI_SSID_BUFFER_SIZE];
    char disconnectBssid[MAC_ADDRESS_BUFFER_SIZE];
    int8_t rssi;

    taskENTER_CRITICAL(&_disconnectDiagMux);
    memcpy(attemptedSsid, _lastAttemptedSSID, sizeof(attemptedSsid));
    reason = _lastDisconnectReason;
    memcpy(disconnectSsid, _lastDisconnectSSID, sizeof(disconnectSsid));
    memcpy(disconnectBssid, _lastDisconnectBSSID, sizeof(disconnectBssid));
    rssi = _lastDisconnectRSSI;
    taskEXIT_CRITICAL(&_disconnectDiagMux);

    jsonDocument["lastAttemptedSsid"] = attemptedSsid;
    jsonDocument["reasonCode"] = reason;
    jsonDocument["reason"] = _getDisconnectReasonString(reason);
    jsonDocument["disconnectSsid"] = disconnectSsid;
    jsonDocument["disconnectBssid"] = disconnectBssid;
    jsonDocument["disconnectRssi"] = rssi;
    jsonDocument["retryAttempts"] = _reconnectAttempts;
  }

  bool testConnectivity()
  {
    return _testConnectivity();
  }

  void getStaDnsServers(IPAddress &dns1, IPAddress &dns2)
  {
    dns1 = IPAddress(_staDns[0]);
    dns2 = IPAddress(_staDns[1]);
  }

  void notifyWiredStateChanged()
  {
    if (_wifiTaskHandle != NULL) xTaskNotify(_wifiTaskHandle, WIFI_EVENT_WIRED_CHANGED, eSetBits);
  }

  void forceReconnect()
  {
    if (_wifiTaskHandle != NULL) {
      LOG_WARNING("Forcing WiFi reconnection...");
      xTaskNotify(_wifiTaskHandle, WIFI_EVENT_FORCE_RECONNECT, eSetBits);
    } else {
      LOG_WARNING("Cannot force reconnect - WiFi task not running");
    }
  }

  static void _onWiFiEvent(WiFiEvent_t event)
  {
    // Safety check - only process events if we're supposed to be running
    if (!_eventsEnabled || !_taskShouldRun) {
      return;
    }

    // Additional safety check for task handle validity
    if (_wifiTaskHandle == NULL) {
      return;
    }

    // Here we cannot do ANYTHING to avoid issues. Only notify the task,
    // which will handle all operations in a safe context.
    switch (event)
    {
    case ARDUINO_EVENT_WIFI_STA_START:
      // Station started - no action needed
      break;

    case ARDUINO_EVENT_WIFI_STA_CONNECTED:
      // Defer logging to task
      xTaskNotify(_wifiTaskHandle, WIFI_EVENT_CONNECTED, eSetBits);
      break;

    case ARDUINO_EVENT_WIFI_STA_GOT_IP:
      // Defer all operations to task - avoid any function calls that might log
      xTaskNotify(_wifiTaskHandle, WIFI_EVENT_GOT_IP, eSetBits);
      break;

    case ARDUINO_EVENT_WIFI_STA_DISCONNECTED:
      // Notify task to handle fallback if needed
      xTaskNotify(_wifiTaskHandle, WIFI_EVENT_DISCONNECTED, eSetBits);
      break;

    case ARDUINO_EVENT_WIFI_STA_AUTHMODE_CHANGE:
      // Auth mode changed - no immediate action needed
      break;

    // SoftAP events. Notify-only like the rest; the task decides what they mean.
    // ARDUINO_EVENT_WIFI_AP_PROBEREQRECVED is deliberately left masked - it fires per
    // probe request and would flood the notification path.
    case ARDUINO_EVENT_WIFI_AP_START:
      xTaskNotify(_wifiTaskHandle, WIFI_EVENT_AP_START, eSetBits);
      break;

    case ARDUINO_EVENT_WIFI_AP_STOP:
      xTaskNotify(_wifiTaskHandle, WIFI_EVENT_AP_STOP, eSetBits);
      break;

    // WiFi.onEvent() is the shared Network dispatcher on core 3.x, so Ethernet events
    // arrive here too. custometh owns them; they are not "unknown WiFi events".
    case ARDUINO_EVENT_ETH_START:
    case ARDUINO_EVENT_ETH_STOP:
    case ARDUINO_EVENT_ETH_CONNECTED:
    case ARDUINO_EVENT_ETH_DISCONNECTED:
    case ARDUINO_EVENT_ETH_GOT_IP:
    case ARDUINO_EVENT_ETH_LOST_IP:
    case ARDUINO_EVENT_ETH_GOT_IP6:
      break;

    case ARDUINO_EVENT_WIFI_AP_STACONNECTED:
      xTaskNotify(_wifiTaskHandle, WIFI_EVENT_AP_STACONNECTED, eSetBits);
      break;

    case ARDUINO_EVENT_WIFI_AP_STADISCONNECTED:
      xTaskNotify(_wifiTaskHandle, WIFI_EVENT_AP_STADISCONNECTED, eSetBits);
      break;

    default:
      // Forward unknown events to task for logging/debugging. Best-effort: a plain
      // overwrite of _lastUnknownWifiEvent, same fidelity as before this was a bit.
      _lastUnknownWifiEvent = (int32_t)event;
      xTaskNotify(_wifiTaskHandle, WIFI_EVENT_UNKNOWN, eSetBits);
      break;
    }
  }

  // Captures the disconnect reason so the UI can explain a failed association. Registered
  // in begin(), before the first connect attempt, so an initial failure is captured too.
  static void _onWiFiEventWithInfo(WiFiEvent_t event, WiFiEventInfo_t info)
  {
    // DO NOT USE ANY LOGGING HERE to avoid weird crashes (this is a callback.. I don't know why but it seems unsafe)
    if (event == ARDUINO_EVENT_WIFI_STA_GOT_IP && !_staticIpApplied) {
      // The station's lease has just written the resolver list: take its servers before a
      // lease on the wire replaces them. A static config filled the cache itself.
      _staDns[0] = lwipDnsServer(0);
      _staDns[1] = lwipDnsServer(1);
    }

    if (event == ARDUINO_EVENT_WIFI_STA_DISCONNECTED) {
      // A spinlock, not a semaphore: taskENTER_CRITICAL never blocks or logs, so it is safe
      // in this context, and the section below is a handful of fixed-size snprintf calls -
      // bounded and fast, nothing that allocates or waits.
      taskENTER_CRITICAL(&_disconnectDiagMux);
      _lastDisconnectReason = info.wifi_sta_disconnected.reason;
      _lastDisconnectRSSI = info.wifi_sta_disconnected.rssi;
      snprintf(_lastDisconnectSSID, sizeof(_lastDisconnectSSID), "%s", info.wifi_sta_disconnected.ssid);
      snprintf((char*)_lastDisconnectBSSID, sizeof(_lastDisconnectBSSID), "%02X:%02X:%02X:%02X:%02X:%02X",
               info.wifi_sta_disconnected.bssid[0], info.wifi_sta_disconnected.bssid[1],
               info.wifi_sta_disconnected.bssid[2], info.wifi_sta_disconnected.bssid[3],
               info.wifi_sta_disconnected.bssid[4], info.wifi_sta_disconnected.bssid[5]);
      taskEXIT_CRITICAL(&_disconnectDiagMux);
    }
  }

  // Consumed by getDisconnectDiagnosticsAsJson(), which is what replaced the reason-code
  // display on the removed WiFiManager /diagnostic page (D11).
  static const char* _getDisconnectReasonString(uint8_t reason)
  {
    switch (reason) {
      case 1:   return "UNSPECIFIED";
      case 2:   return "AUTH_EXPIRE";
      case 3:   return "AUTH_LEAVE";
      case 4:   return "DISASSOC_INACTIVITY";
      case 5:   return "ASSOC_TOOMANY";
      case 6:   return "CLASS2_FRAME_NONAUTH";
      case 7:   return "CLASS3_FRAME_NONASSOC";
      case 8:   return "ASSOC_LEAVE";
      case 9:   return "ASSOC_NOT_AUTHED";
      case 10:  return "DISASSOC_PWRCAP_BAD";
      case 11:  return "DISASSOC_SUPCHAN_BAD";
      case 12:  return "BSS_TRANSITION";
      case 13:  return "IE_INVALID";
      case 14:  return "MIC_FAILURE";
      case 15:  return "4WAY_HANDSHAKE_TIMEOUT";
      case 16:  return "GROUP_KEY_UPDATE_TIMEOUT";
      case 17:  return "IE_IN_4WAY_DIFFERS";
      case 18:  return "GROUP_CIPHER_INVALID";
      case 19:  return "PAIRWISE_CIPHER_INVALID";
      case 20:  return "AKMP_INVALID";
      case 21:  return "UNSUPP_RSN_IE_VERSION";
      case 22:  return "INVALID_RSN_IE_CAP";
      case 23:  return "802_1X_AUTH_FAILED";
      case 24:  return "CIPHER_SUITE_REJECTED";
      case 200: return "BEACON_TIMEOUT";
      case 201: return "NO_AP_FOUND";
      case 202: return "AUTH_FAIL";
      case 203: return "ASSOC_FAIL";
      case 204: return "HANDSHAKE_TIMEOUT";
      case 205: return "CONNECTION_FAIL";
      case 206: return "AP_TSF_RESET";
      case 207: return "ROAMING";
      case 208: return "ASSOC_COMEBACK_TIME_TOO_LONG";
      case 209: return "SA_QUERY_TIMEOUT";
      case 210: return "NO_AP_COMPATIBLE_SECURITY";
      case 211: return "NO_AP_AUTHMODE_THRESHOLD";
      case 212: return "NO_AP_RSSI_THRESHOLD";
      default:  return "UNKNOWN";
    }
  }

  static void _handleSuccessfulConnection()
  {
    _setupMdns();
    // Note: printDeviceStatusDynamic() removed to avoid flash I/O from this task

    Led::clearPattern(Led::PRIO_MEDIUM); // Release the network layer; healthy status shows through
    Led::setGreen(Led::PRIO_NORMAL);
    LOG_INFO("WiFi up: SSID %s | IP %s | Gateway %s | Subnet %s | DNS %s | MAC %s | %d dBm | channel %d | %s",
             WiFi.SSID().c_str(), WiFi.localIP().toString().c_str(), WiFi.gatewayIP().toString().c_str(),
             WiFi.subnetMask().toString().c_str(), WiFi.dnsIP(0).toString().c_str(),
             WiFi.macAddress().c_str(), (int)WiFi.RSSI(), (int)WiFi.channel(),
             _staticIpApplied ? "static" : "DHCP");

    // Static-IP health (boot-fail backstop clear + DHCP auto-recovery) is serviced from the periodic
    // check in the task loop, not here: it must run past the early crash window and after the restart
    // gate's minimum uptime, and we never reconfigure the live netif (that races lwIP).
    //
    // Telemetry is serviced from there too, not here: _lastWifiConnectedMillis is set
    // immediately before this call, so isFullyConnected(true)'s own lwIP-stabilization
    // check would always see 0 ms elapsed and skip every time - a long-standing bug
    // (confirmed via zero telemetry Lambda invocations, ever, on real Home devices).
  }

  // Takes the queued credential submission, including any setup static-IP config,
  // as one consistent snapshot. The WiFi task owns the pending slot afterwards.
  static bool _takePendingCredentials(char *ssid, size_t ssidSize,
                                      char *password, size_t passwordSize,
                                      WifiConfiguration &networkConfig,
                                      bool &hasNetworkConfig,
                                      const char *&restartReason)
  {
    if (!acquireMutex(&_pendingCredentialsMutex))
    {
      LOG_ERROR("Failed to lock the pending WiFi credentials");
      return false;
    }

    if (!_hasPendingCredentials)
    {
      releaseMutex(&_pendingCredentialsMutex);
      return false;
    }

    snprintf(ssid, ssidSize, "%s", _pendingSSID);
    snprintf(password, passwordSize, "%s", _pendingPassword);
    hasNetworkConfig = _hasPendingNetworkConfig;
    if (hasNetworkConfig) networkConfig = _pendingNetworkConfig;
    restartReason = _pendingRestartReason;

    _hasPendingCredentials = false;
    _hasPendingNetworkConfig = false;
    _pendingRestartReason = nullptr;
    memset(_pendingSSID, 0, sizeof(_pendingSSID));
    memset(_pendingPassword, 0, sizeof(_pendingPassword));
    releaseMutex(&_pendingCredentialsMutex);
    return true;
  }

  static void _wifiConnectionTask(void *parameter)
  {
    LOG_DEBUG("WiFi task started");
    uint32_t notificationValue;

    // Seed the provisioning state machine from what the driver actually has stored.
    // Owned by this task from here on.
    //
    // The commissioning marker is written by custometh on first Ethernet
    // serviceability and cleared by factory reset; permanently false on products
    // without Ethernet. The FSM treats a commissioned device as provisioned (see
    // Context.commissioned), so a later recovery-AP raise is AP_ASSIST, not the
    // UNPROVISIONED carve-out.
    bool hasCredentials = _hasStoredCredentials();
    bool commissioned = CustomEth::isCommissioned();
    // Profile fact, not CustomEth::isEnabled(): this task starts before CustomEth::begin().
    bool wiredPresent = globalHwProfile->hasEthernet;
    WifiProvisioning::init(_provisioning, hasCredentials, millis64(), commissioned, wiredPresent);
    _publishedState = _provisioning.state;
    LOG_DEBUG("Provisioning init: %s credentials, %scommissioned, state %s",
             hasCredentials ? "found" : "no", commissioned ? "" : "not ",
             WifiProvisioning::stateName(_provisioning.state));
    _taskShouldRun = true;

    Led::pulseBlue(Led::PRIO_MEDIUM);

    // Handlers are registered in begin(). Delivery opens here, before the first
    // WiFi.begin(), because the connect attempt is now driven by this loop: its events are
    // exactly what the loop needs, not stale noise from a blocking library call.
    _eventsEnabled = true;

    if (hasCredentials) {
      _startStaAttempt();
    } else if (!wiredPresent) {
      // Nothing to try. Record the decision, then let the same reconciliation path every
      // other raise goes through bring the radio up; the loop below keeps it bounded.
      LOG_INFO("No stored credentials - raising the SoftAP for provisioning");
      WifiProvisioning::raiseAp(_provisioning, millis64());
      _publishedState = _provisioning.state;
      _reconcileApWithState();
    } else {
      // _serviceApLifecycle() raises it if the wire does not come up within the bounded
      // link-detect / DHCP windows; a cabled device never shows an AP at all.
      LOG_INFO("No stored credentials - holding the SoftAP back while Ethernet comes up");
    }

    // Main task loop - handles fallback scenarios and deferred logging
    _lastPeriodicCheckMs = millis64();
    while (_taskShouldRun)
    {
      TASK_HEARTBEAT(_heartbeat);

      // Serviced at the top of the loop so it also runs on iterations reached by the
      // `continue`s in the switch below, which skip the periodic branch entirely.
      _serviceDisconnectDeadline();
      _serviceConnectDeadline();
      _serviceScanHold();
      _serviceApLifecycle();

      // Never wait past an armed deadline, or a 15 s grace window would go unchecked
      // for up to a full 30 s periodic interval. Same for the association timeout, and
      // for the AP lifetime/grace timers while the AP is up.
      uint64_t nowMs = millis64();
      uint32_t waitMs = WIFI_PERIODIC_CHECK_INTERVAL;
      if (_disconnectDeadlineMs != 0)
      {
        uint64_t remainingMs = (_disconnectDeadlineMs > nowMs) ? (_disconnectDeadlineMs - nowMs) : 0;
        if (remainingMs < waitMs) waitMs = (uint32_t)remainingMs;
      }
      if (_connectDeadlineMs != 0)
      {
        uint64_t remainingMs = (_connectDeadlineMs > nowMs) ? (_connectDeadlineMs - nowMs) : 0;
        if (remainingMs < waitMs) waitMs = (uint32_t)remainingMs;
      }
      if (_scanHoldStartedAtMs != 0 && waitMs > WIFI_SCAN_HOLD_TICK_MS)
      {
        waitMs = WIFI_SCAN_HOLD_TICK_MS;
      }
      if (_apRaised && waitMs > WIFI_AP_LIFECYCLE_TICK_MS)
      {
        // The AP lifetime and grace windows are minutes long, so a coarse tick is enough
        // to bound them without waking the task needlessly.
        waitMs = WIFI_AP_LIFECYCLE_TICK_MS;
      }
      // A deferred raise may be pending inside the boot wired windows: tick fast so the
      // decision is not left waiting for the 30 s periodic interval. Never true on Home.
      if (!_apRaised && globalHwProfile->hasEthernet && WifiProvisioning::insideWiredBootWindows(_provisioning, nowMs) &&
          (_provisioning.state == WifiProvisioning::State::UNPROVISIONED ||
           _provisioning.state == WifiProvisioning::State::AP_ASSIST) &&
          waitMs > WIFI_AP_PENDING_TICK_MS)
      {
        waitMs = WIFI_AP_PENDING_TICK_MS;
      }

      // Wait for notification from event handler or timeout. ULONG_MAX as the clear-on-exit
      // mask means every bit set since the last wait comes back at once.
      if (xTaskNotifyWait(0, ULONG_MAX, &notificationValue, pdMS_TO_TICKS(waitMs)))
      {
        // Shutdown wins over anything else pending in the same wakeup: the task is tearing
        // down and must not act on stale bits that happened to arrive alongside it.
        if (notificationValue & WIFI_EVENT_SHUTDOWN)
        {
          _taskShouldRun = false;
          break;
        }

        // Every bit set gets handled here, not just one - see the WIFI_EVENT_* comment for
        // why eSetBits replaced eSetValueWithOverwrite. Order below is not significant
        // across different event classes; within a class there is only ever one bit.

        if (notificationValue & WIFI_EVENT_CONNECTED)
        {
          LOG_DEBUG("WiFi connected to: %s", WiFi.SSID().c_str());
        }

        if (notificationValue & WIFI_EVENT_GOT_IP)
        {
          LOG_DEBUG("WiFi got IP: %s", WiFi.localIP().toString().c_str());
          // Both deadlines must be disarmed here. isFullyConnected() deliberately returns
          // false for WIFI_LWIP_STABILIZATION_DELAY after this point, so an association
          // that completes in the last second of its window would otherwise let
          // _serviceConnectDeadline() fire against a link that is actually up: it would
          // log a false timeout, feed a spurious STA_ATTEMPT_FAILED, and re-associate.
          _disconnectDeadlineMs = 0;
          _connectDeadlineMs = 0;
          _feedProvisioning(WifiProvisioning::Event::STA_CONNECTED);
          CustomEth::notifyStaState(true); // Interface arbitration (no-op on products without Ethernet)
          statistics.wifiConnection++; // It is here we know the wifi connection went through (and the one which is called on reconnections)
          if (_outageStartedMs != 0) {
            LOG_WARNING("WiFi back online after %llu s, %lu failed attempts",
                        (unsigned long long)((millis64() - _outageStartedMs) / 1000ULL),
                        (unsigned long)_outageFailedAttempts);
            _resetOutageLog();
          }
          _lastWifiConnectedMillis = millis64(); // Track connection time for lwIP stabilization
          // Handle successful connection operations safely in task context
          _handleSuccessfulConnection();
        }

        if (notificationValue & WIFI_EVENT_FORCE_RECONNECT)
        {
          _forceReconnectInternal();
        }

        if (notificationValue & WIFI_EVENT_SCAN_REQUEST)
        {
          // Cancelled, not failed: nothing is fed to the state machine, so a user scanning
          // does not push the device towards raising its AP.
          if (_connectDeadlineMs != 0 && !WiFi.isConnected())
          {
            LOG_DEBUG("Pausing association retries for a network scan");
            _connectDeadlineMs = 0;
            _scanHoldStartedAtMs = millis64();
            esp_wifi_disconnect();
          }
        }

        if (notificationValue & WIFI_EVENT_LED_REFRESH)
        {
          Led::clearPattern(Led::PRIO_MEDIUM);
          if (_apRaised) Led::blinkBlueFast(Led::PRIO_MEDIUM);
          else if (!isFullyConnected() && !CustomEth::isServiceable()) Led::pulseBlue(Led::PRIO_MEDIUM);
        }

        if (notificationValue & WIFI_EVENT_CREDENTIALS_CLEARED)
        {
          // resetWifi() erased the driver's stored credentials from another task. Bring the
          // context back in line here, where it is owned: UNPROVISIONED with the AP raised,
          // no deadlines armed and nothing left to associate to.
          LOG_INFO("Stored credentials cleared - returning to provisioning");
          _connectDeadlineMs = 0;
          _disconnectDeadlineMs = 0;
          _reconnectAttempts = 0;
          _resetOutageLog();
          WiFi.disconnect(false);
          _feedProvisioning(WifiProvisioning::Event::CREDENTIALS_CLEARED);
        }

        if (notificationValue & WIFI_EVENT_NEW_CREDENTIALS)
        {
          char pendingSSID[WIFI_SSID_BUFFER_SIZE];
          char pendingPassword[WIFI_PASSWORD_BUFFER_SIZE];
          WifiConfiguration pendingNetworkConfig;
          bool hasPendingNetworkConfig = false;
          const char *restartReason = nullptr;

          if (_takePendingCredentials(pendingSSID, sizeof(pendingSSID),
                                      pendingPassword, sizeof(pendingPassword),
                                      pendingNetworkConfig, hasPendingNetworkConfig,
                                      restartReason))
          {
            LOG_INFO("Processing new WiFi credentials for SSID: %s", pendingSSID);
            _resetOutageLog();

            // Save new credentials to NVS using esp_wifi_set_config() directly
            // This stores credentials WITHOUT triggering a connection attempt,
            // which avoids heap corruption when restarting immediately after
            wifi_config_t wifi_config = {};
            snprintf((char*)wifi_config.sta.ssid, sizeof(wifi_config.sta.ssid), "%s", pendingSSID);
            snprintf((char*)wifi_config.sta.password, sizeof(wifi_config.sta.password), "%s", pendingPassword);
            _applyApSelectionPolicy(wifi_config);

            // Stop any association in flight FIRST. ESP-IDF rejects esp_wifi_set_config()
            // while the STA is connecting, and a device that cannot associate is retrying
            // almost continuously - so without this the write fails exactly when the user
            // is trying to correct the credentials, which is the whole point of AP_ASSIST.
            // Observed on hardware as 12/12 submissions refused with ESP_ERR_WIFI_CONN.
            _connectDeadlineMs = 0; // The attempt we are cancelling must not report a timeout
            esp_wifi_disconnect();

            esp_err_t err = esp_wifi_set_config(WIFI_IF_STA, &wifi_config);
            if (err != ESP_OK) {
              // One retry after a short settle: disconnect is asynchronous, so the driver
              // may still have been leaving the connecting state on the first try.
              LOG_WARNING("Credential write refused (%s), retrying after disconnect settles",
                          esp_err_to_name(err));
              vTaskDelay(pdMS_TO_TICKS(WIFI_CREDENTIAL_WRITE_RETRY_DELAY_MS));
              err = esp_wifi_set_config(WIFI_IF_STA, &wifi_config);
            }

            if (err != ESP_OK) {
              LOG_ERROR("Failed to save WiFi credentials: %s", esp_err_to_name(err));
              // Record it so the caller can find out. setCredentials() returns as soon as
              // the request is queued, so the HTTP 200 has already gone out by now and this
              // is the only way the user learns the password was not stored.
              _lastCredentialWriteFailed = true;
              _startStaAttempt(); // Resume trying with whatever credentials we still have
            }
            else
            {
              _lastCredentialWriteFailed = false;

              // Apply without restarting. The restart existed because WiFiManager owned the
              // connect path and could not be re-driven; this loop can. Restarting mid-
              // provisioning would also drop the very AP the user submitted the form on.
              LOG_INFO("New credentials saved, associating without restart");
              _feedProvisioning(WifiProvisioning::Event::CREDENTIALS_SUBMITTED);
              _reconnectAttempts = 0;
              _disconnectDeadlineMs = 0;

              // Never give a user-submitted attempt the post-power-cut timeout. That window
              // exists for a router still booting after a mains cut, and a mains-wired meter
              // reports POWERON on every boot - so a first provisioning attempt inherited it
              // and a wrong password took five minutes to resolve instead of ten seconds.
              // Somebody is standing in front of the device typing: their router is up.
              _powerResetGraceUsed = true;

              WiFi.disconnect(false);

              // The setup page can carry a static IP alongside the credentials.
              // Apply it now, while the STA is disconnected and before the first
              // association attempt, so that attempt already uses the address.
              if (hasPendingNetworkConfig)
              {
                if (setConfiguration(pendingNetworkConfig))
                {
                  // The setup AP can be on the same subnet the user just chose. lwIP routes
                  // an overlap to the most recently added netif, so take the AP down before
                  // the static address exists on the STA. The lifecycle re-raises it on the
                  // next pass, now avoiding the saved static subnet (and Ethernet); if no
                  // safe subnet exists it stays down rather than blackholing the LAN.
                  WifiProvisioning::Subnet staticSubnet;
                  if (pendingNetworkConfig.useStaticIp &&
                      _configuredSubnet(pendingNetworkConfig.ip, pendingNetworkConfig.subnet, staticSubnet) &&
                      WifiProvisioning::shouldMoveApForStatic(_apAddressHostOrder, _apCidr,
                                                              staticSubnet.address, staticSubnet.cidr))
                  {
                    LOG_WARNING("Setup static IP %s/%u overlaps the SoftAP - moving the AP",
                                pendingNetworkConfig.ip, staticSubnet.cidr);
                    _tearDownAp();
                  }

                  // A user-saved config is the escape hatch: give it a fresh set of
                  // boot attempts, exactly like the Configuration page's save path.
                  _setStaticBootFails(0);
                  // This path does not reboot, so reset the per-boot health state too:
                  // a previously healthy static IP must not disarm DHCP auto-recovery
                  // for the new address.
                  _staticBackstopCleared = false;
                  _staticRecoveryResolved = false;
                  _staticInternetFailStreak = 0;
                  _applyNetworkConfiguration();
                }
                else
                {
                  LOG_ERROR("Failed to apply the setup static IP - connecting with the previous network configuration");
                }
              }

              _startStaAttempt();
            }

            // After the write and any setup static IP, so the restart cannot lose them.
            if (restartReason != nullptr) setRestartSystem(restartReason);
          }
        }

        if (notificationValue & WIFI_EVENT_DISCONNECTED)
        {
          statistics.wifiConnectionError++;
          // Not while the SoftAP is up. This pulse and the AP's fast blink both own the
          // network layer, so they are last-write-wins, and a link that keeps failing fires
          // this event exactly while the AP is broadcasting - the one time the AP indication
          // has something to say. The AP owns the layer until it comes down, and
          // _tearDownAp() hands it back.
          // Nor while the wire serves the device: a Pro with failing WiFi credentials fires
          // this on every attempt and would mask the healthy status layer forever.
          if (!_apRaised && !CustomEth::isServiceable()) Led::pulseBlue(Led::PRIO_MEDIUM);
          // Only a link that was up is news; a failing attempt disconnects every 10 s and
          // its deadline logs it (see _countFailedAttempt()).
          if (_lastWifiConnectedMillis != 0 && _outageStartedMs == 0) {
            LOG_WARNING("WiFi link lost - retrying, details at DEBUG");
            _outageStartedMs = millis64();
            _lastOutageSummaryMs = _outageStartedMs;
          } else {
            LOG_DEBUG("WiFi disconnected");
          }
          _lastWifiConnectedMillis = 0; // Reset stabilization timer on disconnect
          _feedProvisioning(WifiProvisioning::Event::STA_LOST);
          CustomEth::notifyStaState(false); // Interface arbitration (no-op on products without Ethernet)

          // Grace window for auto-reconnect, evaluated once on expiry (the non-blocking form of
          // the old delay()). See WifiProvisioning::opensDisconnectGrace() for when it opens.
          if (WifiProvisioning::opensDisconnectGrace(_connectDeadlineMs != 0, _disconnectDeadlineMs != 0,
                                                     _scanHoldStartedAtMs != 0))
          {
            _disconnectDeadlineMs = millis64() + WIFI_DISCONNECT_DELAY;
          }
        }

        if (notificationValue & WIFI_EVENT_AP_START)
        {
          // softAPdisconnect() reconfigures the live AP before disabling it, and this task is
          // blocked inside that call: a START can be drained here after the AP is already gone.
          if (isApServing()) LOG_DEBUG("SoftAP started on %s", WiFi.softAPIP().toString().c_str());
        }

        if (notificationValue & WIFI_EVENT_AP_STOP)
        {
          LOG_DEBUG("SoftAP stopped");
        }

        if (notificationValue & WIFI_EVENT_AP_STACONNECTED)
        {
          LOG_DEBUG("SoftAP client connected (%d now associated)", WiFi.softAPgetStationNum());
        }

        if (notificationValue & WIFI_EVENT_AP_STADISCONNECTED)
        {
          LOG_DEBUG("SoftAP client disconnected (%d still associated)", WiFi.softAPgetStationNum());
          // Nothing is watching any more, so the grace window has already delivered whatever
          // it was going to deliver. Only meaningful while the AP is up: the driver also
          // posts this event as the AP itself comes down, and feeding it then would hand the
          // state machine a teardown it has already performed.
          if (_apRaised && WiFi.softAPgetStationNum() == 0) {
            _feedProvisioning(WifiProvisioning::Event::AP_LAST_CLIENT_LEFT);
          }
        }

        if (notificationValue & WIFI_EVENT_UNKNOWN)
        {
          LOG_DEBUG("Unknown WiFi event received: %d", (int)_lastUnknownWifiEvent);
        }

        continue; // At least one bit was handled this wakeup; the timeout branch below is not it
      }
      else
      {
        // Timeout occurred. The wait may have been shortened by an armed deadline, so a
        // timeout no longer implies a full interval elapsed. Without this gate the branch
        // below would call _forceReconnectInternal() every few seconds while disconnected,
        // because that is exactly when the deadline is armed and isFullyConnected() false.
        if (_taskShouldRun && (millis64() - _lastPeriodicCheckMs >= WIFI_PERIODIC_CHECK_INTERVAL))
        {
          _lastPeriodicCheckMs = millis64();
          if (isFullyConnected())
          {
            // Test internet connectivity but don't force reconnection if it fails
            // WiFi is connected to local network - internet may simply be unavailable
            // This allows the device to operate in local-only mode (static IP, isolated networks)
            bool internetReachable = _testConnectivity();
            if (!internetReachable) {
              LOG_DEBUG("Internet connectivity unavailable - device operating in local-only mode");
            } else {
              // Past the connect-time race in _handleSuccessfulConnection(): non-blocking,
              // rate-limited and capped per boot inside sendOpenSourceTelemetry().
              sendOpenSourceTelemetry();
            }

            // Manage the static-IP safety nets (backstop clear + DHCP auto-recovery)
            _serviceStaticIpHealth(internetReachable);

            // Reset failure counter on sustained connection
            if (_reconnectAttempts > 0 && millis64() - _lastReconnectAttempt > WIFI_STABLE_CONNECTION_DURATION)
            {
              LOG_DEBUG("WiFi connection stable - resetting counters");
              _reconnectAttempts = 0;
            }
          }
          else if (_provisioning.state == WifiProvisioning::State::UNPROVISIONED)
          {
            // No stored credentials: there is nothing to reconnect to. Forcing a reconnect
            // here would still increment _reconnectAttempts every 30 s (D8), poisoning the
            // very counter the AP-raise predicate reads, so the predicate would never settle
            // while the AP is up.
            LOG_DEBUG("Periodic check: unprovisioned, not forcing a reconnect");
          }
          else if (_connectDeadlineMs != 0 || _disconnectDeadlineMs != 0)
          {
            // An attempt is already in flight and carries its own deadline, which is what
            // reports the failure. Interfering here would restart the radio underneath it.
            LOG_DEBUG("Periodic check: association attempt in flight, leaving it alone");
          }
          else if (_scanHoldStartedAtMs != 0)
          {
            LOG_DEBUG("Periodic check: retries paused for a network scan");
          }
          else if (_hasCredentialsWorthRetrying())
          {
            // Re-enter the attempt machinery rather than calling WiFi.reconnect() directly.
            // _forceReconnectInternal() arms no deadline, so nothing ever fed
            // STA_ATTEMPT_FAILED for the failures it caused: a device retrying only from
            // here accumulated zero apRaiseTriggers and never raised its SoftAP. On the
            // bench that left a meter with a wrong password unreachable indefinitely -
            // no LAN address, no AP, retrying every 30 s forever.
            // Nothing is counted here: the deadline that expired already counted its failure,
            // and this attempt's own deadline counts it if it fails too.
            LOG_DEBUG("Periodic check: WiFi not fully connected - starting a fresh attempt");
            _startStaAttempt();
          }
          else
          {
            LOG_DEBUG("Periodic check: no stored credentials, nothing to attempt");
          }
        }
      }
    }

    // Cleanup before task exit
    _cleanup();
    
    LOG_DEBUG("WiFi task stopping");
    _wifiTaskHandle = NULL;
    vTaskDelete(NULL);
  }

  void resetWifi()
  {
    LOG_INFO("Resetting WiFi credentials and restarting...");
    Led::blinkOrangeFast(Led::PRIO_CRITICAL);

    // Also revert the network configuration (static IP) to defaults.
    // A WiFi reset is the connectivity-recovery path, so it must give a clean DHCP slate -
    // otherwise a bad static IP would survive the credential reset and keep the device
    // unreachable even after reconfiguring WiFi through the portal.
    resetConfiguration();

    // Same rule for the wire: this is the "make the device reachable again" hammer,
    // so every network config goes back to DHCP. A no-op clear on products without
    // Ethernet (default config, namespace untouched), keeping Home byte-identical.
    CustomEth::resetConfiguration();

    // Erase the credentials the driver stores. This is the same store _hasStoredCredentials()
    // reads, so after this the device boots UNPROVISIONED and raises its SoftAP - the two
    // must agree, or a reset device would still read as provisioned.
    esp_err_t err = esp_wifi_restore();
    if (err != ESP_OK) {
      LOG_ERROR("Failed to erase stored WiFi credentials: %s", esp_err_to_name(err));
    }

    // The restart below is the intended path - it is what applies the static-IP reset - but
    // it is not guaranteed: the minimum-uptime gate refuses it during the first 30 s, and
    // safe mode refuses it for far longer. Tell the WiFi task the credentials are gone so
    // the SoftAP comes back either way, instead of leaving the device retrying an
    // association it can no longer make with no way in.
    if (_wifiTaskHandle != NULL) {
      xTaskNotify(_wifiTaskHandle, WIFI_EVENT_CREDENTIALS_CLEARED, eSetBits);
    }

    setRestartSystem("Restart after WiFi reset");
  }

  void refreshNetworkLed()
  {
    if (_wifiTaskHandle != NULL) {
      xTaskNotify(_wifiTaskHandle, WIFI_EVENT_LED_REFRESH, eSetBits);
    } else {
      Led::clearPattern(Led::PRIO_MEDIUM); // No task to own the layer: just release it
    }
  }

  bool setCredentials(const char* ssid, const char* password,
                      const WifiConfiguration *networkConfig,
                      const char *restartReason)
  {
    // Validate inputs
    if (!ssid || !isStringLengthValid(ssid, 1, WIFI_SSID_BUFFER_SIZE - 1))
    {
      LOG_ERROR("Invalid SSID provided (must be 1-31 characters)");
      return false;
    }

    if (!password)
    {
      LOG_ERROR("Password cannot be NULL");
      return false;
    }

    if (!isStringLengthValid(password, 0, WIFI_PASSWORD_BUFFER_SIZE - 1))
    {
      LOG_ERROR("Password exceeds maximum length of %d characters", WIFI_PASSWORD_BUFFER_SIZE - 1);
      return false;
    }

    if (strlen(password) == 0)
    {
      LOG_WARNING("Empty password provided for SSID: %s (open network)", ssid);
    }

    if (networkConfig != nullptr && !_validateConfiguration(*networkConfig))
    {
      LOG_ERROR("Invalid static IP configuration supplied with credentials");
      return false;
    }

    // Check if WiFi task is running
    if (_wifiTaskHandle == NULL)
    {
      LOG_ERROR("Cannot set credentials - WiFi task not running");
      return false;
    }

    if (!createMutexIfNeeded(&_pendingCredentialsMutex))
    {
      LOG_ERROR("Cannot set credentials - pending queue mutex unavailable");
      return false;
    }
    if (!acquireMutex(&_pendingCredentialsMutex))
    {
      LOG_ERROR("Cannot set credentials - pending queue is busy");
      return false;
    }
    if (_hasPendingCredentials)
    {
      releaseMutex(&_pendingCredentialsMutex);
      LOG_WARNING("A WiFi credential submission is already queued");
      return false;
    }

    LOG_INFO("Queueing new WiFi credentials for SSID: %s", ssid);

    // Store credentials for WiFi task to process
    snprintf(_pendingSSID, sizeof(_pendingSSID), "%s", ssid);
    snprintf(_pendingPassword, sizeof(_pendingPassword), "%s", password);
    _hasPendingCredentials = true;

    _hasPendingNetworkConfig = networkConfig != nullptr;
    if (_hasPendingNetworkConfig) _pendingNetworkConfig = *networkConfig;
    _pendingRestartReason = restartReason;
    releaseMutex(&_pendingCredentialsMutex);

    // Notify WiFi task to process new credentials
    xTaskNotify(_wifiTaskHandle, WIFI_EVENT_NEW_CREDENTIALS, eSetBits);

    // Return immediately - actual connection happens asynchronously in WiFi task
    // This prevents blocking the web server and avoids conflicts with event handlers
    return true;
  }

  bool ensureMdnsStarted()
  {
    return _setupMdns();
  }

  bool _setupMdns()
  {
    if (!createMutexIfNeeded(&_mdnsMutex)) return false;
    if (!acquireMutex(&_mdnsMutex)) return false;
    bool result = _setupMdnsLocked();
    releaseMutex(&_mdnsMutex);
    return result;
  }

  static bool _setupMdnsLocked()
  {
    // Skip rebuild if responder is already running for the current IP. ESP-IDF mDNS
    // does periodic unsolicited re-announces (~120 s, RFC 6762) on its own, so peers
    // stay aware as long as the responder is alive. Most WiFi reconnects keep the
    // same DHCP lease; only rebuild when the IP actually changed.
    IPAddress currentIp = WiFi.localIP();
    if (_mdnsInitialized && currentIp == _lastMdnsIp) {
      LOG_DEBUG("mDNS already running for %s, skipping rebuild", currentIp.toString().c_str());
      return true;
    }

    LOG_DEBUG("Setting up mDNS...");

    // Ensure mDNS is stopped before starting
    if (_mdnsInitialized) {
      MDNS.end();
      delay(100);
    }

    // I would like to check for same MDNS_HOSTNAME on the newtork, but it seems that
    // I cannot do this with consistency. Let's just start the mDNS on the network and
    // hope for no other devices with the same name.

    if (MDNS.begin(MDNS_HOSTNAME) &&
        MDNS.addService("http", "tcp", WEBSERVER_PORT) &&
        MDNS.addService("modbus", "tcp", MODBUS_TCP_PORT))
    {
      // Add standard service discovery information
      MDNS.addServiceTxt("http", "tcp", "device_id", static_cast<const char *>(DEVICE_ID));
      MDNS.addServiceTxt("http", "tcp", "vendor", COMPANY_NAME);
      MDNS.addServiceTxt("http", "tcp", "model", PRODUCT_NAME);
      MDNS.addServiceTxt("http", "tcp", "version", FIRMWARE_BUILD_VERSION);
      MDNS.addServiceTxt("http", "tcp", "path", "/");
      MDNS.addServiceTxt("http", "tcp", "auth", "required");
      MDNS.addServiceTxt("http", "tcp", "ssl", "false");
      
      // Modbus service information
      MDNS.addServiceTxt("modbus", "tcp", "device_id", static_cast<const char *>(DEVICE_ID));
      MDNS.addServiceTxt("modbus", "tcp", "vendor", COMPANY_NAME);
      MDNS.addServiceTxt("modbus", "tcp", "model", PRODUCT_NAME);
      MDNS.addServiceTxt("modbus", "tcp", "version", FIRMWARE_BUILD_VERSION);
      char channelCountStr[4];
      snprintf(channelCountStr, sizeof(channelCountStr), "%u", globalHwProfile->totalChannelCount);
      MDNS.addServiceTxt("modbus", "tcp", "channels", static_cast<const char *>(channelCountStr));
      MDNS.addServiceTxt("modbus", "tcp", "product", productLineToString(globalHwProfile->product));

      _lastMdnsIp = currentIp;
      _mdnsInitialized = true;
      LOG_DEBUG("mDNS setup done: %s.local", MDNS_HOSTNAME);
      return true;
    }
    else
    {
      LOG_WARNING("Error setting up mDNS");
      return false;
    }
  }

  static void _cleanup()
  {
    LOG_DEBUG("Cleaning up WiFi resources...");
    
    // Disable event handling first. This is the whole shutdown barrier: _onWiFiEvent
    // returns immediately once _eventsEnabled is false, so no notification can reach a
    // task that is going away.
    _eventsEnabled = false;

    // Deliberately NOT calling WiFi.removeEvent() here. Erasing from _cbEventList while
    // the arduino_events task may be iterating it is the actual crash risk during
    // shutdown, and the flag above already stops delivery. See D10.


    // Stop mDNS
    MDNS.end();
    _mdnsInitialized = false;
    _lastMdnsIp = IPAddress();

    LOG_DEBUG("WiFi cleanup completed");
  }

  static bool _testConnectivity()
  {
    // Check basic WiFi connectivity (without internet test to avoid recursion)
    if (!WiFi.isConnected() || WiFi.localIP() == IPAddress(0, 0, 0, 0)) {
      LOG_WARNING("Connectivity test failed early: WiFi not connected");
      return false;
    }

    // Check if we have a valid gateway IP
    IPAddress gateway = WiFi.gatewayIP();
    if (gateway == IPAddress(0, 0, 0, 0)) {
      LOG_WARNING("Connectivity test failed: no gateway IP available");
      statistics.wifiConnectionError++;
      return false;
    }

    // Check if we have valid DNS servers
    // This should be true even before DNS resolution
    IPAddress dns1 = WiFi.dnsIP(0);
    IPAddress dns2 = WiFi.dnsIP(1);
    if (dns1 == IPAddress(0, 0, 0, 0) && dns2 == IPAddress(0, 0, 0, 0)) {
      LOG_WARNING("Connectivity test failed: no DNS servers available");
      statistics.wifiConnectionError++;
      return false;
    }

    const char *reachedHost = nullptr;
    uint16_t reachedPort = 0;
    if (!probeInternet(&reachedHost, &reachedPort)) {
      // Here we only log a debug since the internet connectivity is not a must-have
      // While before we used LOG_WARNING since the issue is WiFi related (critical)
      LOG_DEBUG("Connectivity test failed: no probe target reachable (no internet)");
      return false;
    }

    // Use char buffers to avoid dynamic string allocation in logs and potential crashes
    char gatewayStr[IP_ADDRESS_BUFFER_SIZE];
    snprintf(gatewayStr, sizeof(gatewayStr), "%d.%d.%d.%d", gateway[0], gateway[1], gateway[2], gateway[3]);
    char dns1Str[IP_ADDRESS_BUFFER_SIZE];
    snprintf(dns1Str, sizeof(dns1Str), "%d.%d.%d.%d", dns1[0], dns1[1], dns1[2], dns1[3]);
    LOG_DEBUG("Connectivity test passed - Gateway: %s, DNS: %s, Internet: %s:%d reachable", 
              gatewayStr,
              dns1Str,
              reachedHost,
              reachedPort);
    return true;
  }

  static void _forceReconnectInternal()
  {
    LOG_WARNING("Performing forced WiFi reconnection...");
    
    // Disconnect and reconnect
    WiFi.disconnect(false); // Don't erase credentials
    delay(WIFI_FORCE_RECONNECT_DELAY);
    
    // WiFi.reconnect() reuses the driver's stored config without rewriting it, so apply
    // the AP selection policy first or fail closed rather than using first-match semantics.
    if (!_ensureStoredApSelectionPolicy()) return;

    // Trigger reconnection
    WiFi.reconnect();
    
    _reconnectAttempts++;
    _lastReconnectAttempt = millis64();
    statistics.wifiConnectionError++;
    
    LOG_INFO("Forced reconnection initiated (attempt %d)", _reconnectAttempts);
  }

  // Reads the credentials the WiFi driver persists in its own NVS namespace. This is the
  // same store WiFi.STA.begin(true) connects from, so "provisioned" here means
  // exactly "an attempt has something to try".
  static bool _hasStoredCredentials()
  {
    wifi_config_t conf = {};
    esp_err_t err = esp_wifi_get_config(WIFI_IF_STA, &conf);
    if (err != ESP_OK) {
      LOG_WARNING("Could not read stored WiFi config: %s", esp_err_to_name(err));
      return false;
    }
    return conf.sta.ssid[0] != '\0';
  }

  // Proven credentials always retry. A commissioned device also keeps trying credentials
  // that were submitted but never proven, exactly as it would after a reboot (init() seeds
  // hasCredentials from what is stored). The driver read stays lazy behind the two flags.
  static bool _hasCredentialsWorthRetrying()
  {
    return _provisioning.hasCredentials || (_provisioning.commissioned && _hasStoredCredentials());
  }

  // Single funnel for provisioning transitions so the published snapshot can never drift
  // from the owned context. Task context only.
  static void _feedProvisioning(WifiProvisioning::Event event)
  {
    WifiProvisioning::State previous = _provisioning.state;
    WifiProvisioning::State current = WifiProvisioning::onEvent(_provisioning, event, millis64());

    // onEvent() has no wired input, so it can ask for an AP while the wire is serving.
    // Veto it before the radio is touched: otherwise every failed attempt raises the AP
    // here and _serviceApLifecycle() tears it down in the same loop iteration, forever.
    // Never true on products without Ethernet.
    if (_provisioning.apRaised && !_apRaised && CustomEth::isServiceable()) {
      WifiProvisioning::tearDownAp(_provisioning, millis64());
      current = _provisioning.state;
    }
    _publishedState = current;

    if (current != previous) {
      LOG_DEBUG("Provisioning state %s -> %s", WifiProvisioning::stateName(previous), WifiProvisioning::stateName(current));
    }

    // Act on the decision immediately. onEvent() can decide an AP is needed (the move to
    // AP_ASSIST does exactly that), and waiting for the next loop tick to notice would
    // delay the one thing that makes an unreachable device reachable again.
    _reconcileApWithState();
  }

  // IPAddress <-> host-order conversion, done via octets on purpose.
  //
  // IPAddress stores its bytes in a union with a uint32_t and its (uint32_t) cast returns
  // that raw dword, so on this little-endian target the FIRST octet is the LOW byte. Using
  // the cast for arithmetic silently byte-reverses the address: IPAddress(0xAC1F2A01) is
  // 1.42.31.172, not 172.31.42.1, and a /24 mask comes out as 0.255.255.255. The candidate
  // table and every helper in lib/wifi_provisioning use MSB-first, so the two conventions
  // must be converted explicitly at this boundary rather than cast across it.
  static uint32_t _toHostOrder(const IPAddress& address)
  {
    return ((uint32_t)address[0] << 24) | ((uint32_t)address[1] << 16) |
           ((uint32_t)address[2] << 8)  | (uint32_t)address[3];
  }

  static IPAddress _fromHostOrder(uint32_t value)
  {
    return IPAddress((uint8_t)(value >> 24), (uint8_t)(value >> 16),
                     (uint8_t)(value >> 8),  (uint8_t)value);
  }

  // Reads the SSID the driver has stored, for diagnostics and for the UI to show what the
  // device is trying to join. Replaces WiFiManager::getWiFiSSID(true) (D11).
  static void _readStoredSsid(char* out, size_t outSize)
  {
    out[0] = '\0';
    wifi_config_t conf = {};
    if (esp_wifi_get_config(WIFI_IF_STA, &conf) != ESP_OK) return;
    snprintf(out, outSize, "%s", (const char*)conf.sta.ssid);
  }

  // ESP-IDF defaults to WIFI_FAST_SCAN, which stops at the first AP matching the
  // SSID. In mesh/repeater networks that can be a much weaker AP than another one
  // broadcasting the same SSID. Scan every channel and sort matching APs by RSSI.
  //
  // Returns true when the configuration changed.
  static bool _applyApSelectionPolicy(wifi_config_t &config)
  {
    bool changed = config.sta.scan_method != WIFI_ALL_CHANNEL_SCAN ||
                   config.sta.sort_method != WIFI_CONNECT_AP_BY_SIGNAL;
    config.sta.scan_method = WIFI_ALL_CHANNEL_SCAN;
    config.sta.sort_method = WIFI_CONNECT_AP_BY_SIGNAL;

    // RSSI sorting must not turn a stronger legacy AP into a security downgrade.
    // Raise a weak floor to WPA2 (WPA3 and transition modes remain eligible), but
    // never lower an existing stricter floor. Open networks need an open floor
    // instead, otherwise credentials left by a previous protected SSID block them.
    wifi_auth_mode_t requiredAuth = config.sta.password[0] == '\0'
                                        ? WIFI_AUTH_OPEN
                                        : WIFI_AUTH_WPA2_PSK;
    if (requiredAuth == WIFI_AUTH_OPEN) {
      if (config.sta.threshold.authmode != WIFI_AUTH_OPEN) {
        config.sta.threshold.authmode = WIFI_AUTH_OPEN;
        changed = true;
      }
    } else if (config.sta.threshold.authmode < requiredAuth) {
      config.sta.threshold.authmode = requiredAuth;
      changed = true;
    }
    return changed;
  }

  // Migrate the driver's stored STA configuration before using it. The stored-credentials
  // connect path writes that configuration back unchanged, so Arduino's scan/sort setters
  // cannot affect it. Returns false when the policy could not be read or applied, allowing
  // the caller to retry instead of silently associating with first-match semantics.
  static bool _ensureStoredApSelectionPolicy()
  {
    wifi_config_t config = {};
    esp_err_t err = esp_wifi_get_config(WIFI_IF_STA, &config);
    if (err != ESP_OK) {
      LOG_WARNING("Could not read WiFi config for AP selection policy: %s", esp_err_to_name(err));
      return false;
    }

    // Avoid an NVS write on every retry once the stored configuration is correct.
    if (!_applyApSelectionPolicy(config)) return true;

    err = esp_wifi_set_config(WIFI_IF_STA, &config);
    if (err != ESP_OK) {
      LOG_WARNING("Could not apply WiFi AP selection policy: %s", esp_err_to_name(err));
      return false;
    }
    LOG_INFO("WiFi AP selection: all-channel scan, strongest signal first");
    return true;
  }

  // Starts one non-blocking association attempt from the stored credentials. Replaces
  // WiFiManager::autoConnect(), which blocked the task for the whole attempt and, on
  // failure, restarted the device instead of letting it fall back to provisioning.
  static void _startStaAttempt()
  {
    _scanHoldStartedAtMs = 0; // Any deliberate attempt (new credentials, end of a hold) ends a scan pause

    // Read first, then only copy under the spinlock. esp_wifi_get_config() takes the driver's
    // API mutex, and waiting on it with interrupts masked spun this core into the Interrupt
    // watchdog whenever another task held that mutex (#295). The copy is guarded so a
    // concurrent diagnostics read can never see a torn buffer.
    char attemptedSsid[WIFI_SSID_BUFFER_SIZE] = {0};
    _readStoredSsid(attemptedSsid, sizeof(attemptedSsid));
    taskENTER_CRITICAL(&_disconnectDiagMux);
    memcpy(_lastAttemptedSSID, attemptedSsid, sizeof(_lastAttemptedSSID));
    taskEXIT_CRITICAL(&_disconnectDiagMux);
    // INFO only for the first attempt of an episode (boot, new credentials, after the link was
    // up: _resetOutageLog() zeroes the counter); retries within an outage are DEBUG.
    if (_outageFailedAttempts == 0) LOG_INFO("Starting WiFi association attempt to '%s'", attemptedSsid);
    else LOG_DEBUG("Starting WiFi association attempt to '%s'", attemptedSsid);

    // WiFi.STA.begin(true) calls esp_wifi_set_config() internally, which ESP-IDF refuses while a
    // previous association is still in flight. Clearing it first keeps every attempt real:
    // without this the call silently no-ops and the deadline below times out an attempt
    // that never started, which is what produced the phantom failures seen on hardware.
    esp_wifi_disconnect();

    // Judge the attempt by the connect result, never by WiFi.begin(). That returns the
    // station STATUS the last event left behind, not this call's outcome: WL_IDLE_STATUS (0)
    // after STA_LOST_IP or on a station the wire kept released reads as a refusal although
    // the attempt runs, and a real refusal returns WL_CONNECT_FAILED (4), which reads as
    // started. The disconnect above is asynchronous and connect() answers "already
    // connected" without connecting while the association bit is still set, so wait for it
    // to clear first.
    uint32_t settledMs = 0;
    while (WiFi.STA.connected() && settledMs < WIFI_STA_DISCONNECT_SETTLE_MAX_MS) {
      vTaskDelay(pdMS_TO_TICKS(WIFI_STA_DISCONNECT_SETTLE_POLL_MS));
      settledMs += WIFI_STA_DISCONNECT_SETTLE_POLL_MS;
    }
    bool apSelectionReady = _ensureStoredApSelectionPolicy();
    bool started = apSelectionReady && WiFi.STA.begin(true); // Connects from the credentials the driver has stored

    // The extended timeout is a one-shot for the first attempt after a power cut, to let
    // a router that lost power at the same time finish booting. esp_reset_reason() is
    // fixed for the whole boot, so testing it per attempt kept every later retry at 5
    // minutes too - and since a mains-wired meter powers on from POWERON every time, that
    // made WIFI_CONNECT_TIMEOUT_SECONDS unreachable in the field and pushed AP_ASSIST out
    // to ~25 minutes instead of ~50 seconds. A refused start does not use it up: nothing
    // was tried, and its retry must not wait minutes.
    bool powerReset = started && _isPowerReset() && !_powerResetGraceUsed;
    if (started) _powerResetGraceUsed = true;
    _connectTimeoutMs = (powerReset ? WIFI_CONNECT_TIMEOUT_POWER_RESET_SECONDS
                                    : WIFI_CONNECT_TIMEOUT_SECONDS) * 1000UL;
    if (powerReset) {
      LOG_INFO("Power reset detected - extended WiFi timeout (%lu s) for the first attempt",
               (unsigned long)(_connectTimeoutMs / 1000UL));
    }

    // A refused start still arms a deadline, which reports and retries it. Reported at once,
    // it left no attempt in flight, so the DISCONNECTED it can still trigger (our own
    // disconnect above, or a start that ran after all) opened the grace window and counted
    // it a second time.
    _attemptRefused = !started;
    if (!started) LOG_DEBUG("WiFi association refused to start - retrying when its deadline expires");
    _connectDeadlineMs = millis64() + _connectTimeoutMs;
  }

  // A scan pause ended: resume the retries it held off. scanComplete() only reads the
  // driver's status bits, never the result buffer, so it is safe off the AsyncTCP task.
  static void _serviceScanHold()
  {
    if (_scanHoldStartedAtMs == 0) return;
    bool scanRunning = WiFi.scanComplete() == WIFI_SCAN_RUNNING;
    if (WifiProvisioning::isScanHoldActive(_scanHoldStartedAtMs, millis64(), scanRunning)) return;

    _scanHoldStartedAtMs = 0;
    if (isFullyConnected() || _connectDeadlineMs != 0) return;
    if (_hasCredentialsWorthRetrying()) {
      LOG_DEBUG("Scan pause over - resuming association attempts");
      _startStaAttempt();
    }
  }

  // One association attempt gave up. Feed the state machine and either retry or let the
  // AP-raise predicate decide. Never restarts the device: failing to associate is now a
  // state (UNPROVISIONED / AP_ASSIST), not a fatal error.
  static void _serviceConnectDeadline()
  {
    if (_connectDeadlineMs == 0) return;
    if (millis64() < _connectDeadlineMs) return;

    _connectDeadlineMs = 0;

    if (isFullyConnected()) return; // Raced with a successful association

    _countFailedAttempt(_attemptRefused ? "association refused to start" : "association timed out");

    // Keep trying for as long as there is something to try. Raising the AP is no longer a
    // reason to stop: under APSTA both interfaces run at once, so the device can host the
    // portal and still rejoin by itself the moment the router comes back. Without
    // credentials there is nothing to attempt, and an attempt would just churn the radio.
    if (_hasCredentialsWorthRetrying()) {
      _startStaAttempt();
    }
  }

  // Network of a configured (not necessarily live) static address. False when no usable
  // address is set; an empty or non-contiguous mask falls back to /24.
  static bool _configuredSubnet(const char *ip, const char *subnet, WifiProvisioning::Subnet &out)
  {
    IPAddress parsed;
    if (ip[0] == '\0' || !parsed.fromString(ip)) return false;
    out.address = _toHostOrder(parsed);
    out.cidr = 24;
    IPAddress parsedMask;
    if (subnet[0] != '\0' && parsedMask.fromString(subnet)) {
      uint8_t derived = WifiProvisioning::cidrFromNetmask(_toHostOrder(parsedMask));
      if (derived != 0) out.cidr = derived;
    }
    return true;
  }

  // Raise the SoftAP on a subnet that cannot collide with the STA subnet. lwIP's ip4_route
  // returns the FIRST matching netif and netif_add prepends, so an AP raised after STA wins
  // every ambiguous match - an overlapping AP subnet silently blackholes LAN traffic (D5).
  static bool _raiseAp()
  {
    if (_apRaised) return true;

    // Compare against both the live lease and the configured static IP: a restored backup
    // can carry a static IP from a different LAN that is not currently in effect.
    bool staValid = WiFi.isConnected() && WiFi.localIP() != IPAddress(0, 0, 0, 0);
    uint32_t staAddr = staValid ? _toHostOrder(WiFi.localIP()) : 0;
    uint8_t staCidr = 24;
    if (staValid) {
      // cidrFromNetmask rejects a non-contiguous mask by returning 0, which is not a usable
      // prefix; fall back to /24 rather than comparing against a network that does not exist.
      uint8_t derived = WifiProvisioning::cidrFromNetmask(_toHostOrder(WiFi.subnetMask()));
      if (derived == 0) {
        LOG_WARNING("STA netmask %s is not a valid prefix - assuming /24 for overlap checks",
                    WiFi.subnetMask().toString().c_str());
      } else {
        staCidr = derived;
      }
    }

    // Through getConfiguration(), never off _configuration directly: this runs on the WiFi
    // task while the server task can be inside setConfiguration(), and the fields read below
    // are char arrays, so an unlocked read can catch a half-written address. A failure to
    // take the copy means the static IP cannot be considered at all, which is safe: the STA
    // comparison still applies and the candidate list still fails closed.
    WifiConfiguration config;
    bool haveConfig = getConfiguration(config);
    if (!haveConfig) {
      LOG_WARNING("Could not read the network configuration - ignoring the static IP for overlap checks");
    }

    // On products with Ethernet the wire's networks count too: live lease and
    // configured static, for the same restored-backup reason as the WiFi static.
    WifiProvisioning::Subnet occupied[4];
    size_t occupiedCount = 0;
    if (staValid) occupied[occupiedCount++] = {staAddr, staCidr};
    if (haveConfig && config.useStaticIp &&
        _configuredSubnet(config.ip, config.subnet, occupied[occupiedCount])) {
      occupiedCount++;
    }
    if (CustomEth::isEnabled()) {
      IPAddress ethIp = ETH.localIP();
      if (ethIp != IPAddress(0, 0, 0, 0)) {
        uint8_t ethCidr = WifiProvisioning::cidrFromNetmask(_toHostOrder(ETH.subnetMask()));
        occupied[occupiedCount++] = {_toHostOrder(ethIp), (uint8_t)(ethCidr != 0 ? ethCidr : 24)};
      }
      EthConfiguration ethConfig;
      if (CustomEth::getConfiguration(ethConfig) && ethConfig.useStaticIp &&
          _configuredSubnet(ethConfig.ip, ethConfig.subnet, occupied[occupiedCount])) {
        occupiedCount++;
      }
    }

    WifiProvisioning::Subnet chosen;
    if (!WifiProvisioning::selectApSubnetAvoiding(occupied, occupiedCount, chosen)) {
      LOG_ERROR("No non-overlapping SoftAP subnet available - not raising the AP");
      return false;
    }

    IPAddress apIp = _fromHostOrder(chosen.address);
    IPAddress apMask = _fromHostOrder(WifiProvisioning::netmaskFromCidr(chosen.cidr));

    char apSsid[WIFI_SSID_BUFFER_SIZE];
    snprintf(apSsid, sizeof(apSsid), "%s-%s", WIFI_CONFIG_PORTAL_SSID, DEVICE_ID);
    char apPassword[WIFI_PASSWORD_BUFFER_SIZE];
    _resolveApPassword(apPassword, sizeof(apPassword));

    // Documented order: config, then raise, then the DHCP captive-portal option (which
    // requires the AP to be started before it can be set).
    if (!WiFi.softAPConfig(apIp, apIp, apMask)) {
      LOG_ERROR("softAPConfig failed for %s/%u", apIp.toString().c_str(), chosen.cidr);
      return false;
    }
    if (!WiFi.softAP(apSsid, apPassword)) {
      LOG_ERROR("softAP failed for SSID %s", apSsid);
      return false;
    }

    WiFi.AP.enableDhcpCaptivePortal();

    _apRaised = true;

    // Publish the address the auth carve-out filter compares against. Set only after softAP()
    // has succeeded, so isApAddress() is never true for an AP that does not exist, and taken
    // from the address we configured rather than read back, which keeps it a plain store.
    _apCidr = chosen.cidr;
    _apAddressHostOrder = chosen.address;

    // Same signal the WiFiManager portal used to give (its setAPCallback), so the meaning
    // of a fast blue blink does not change for anyone who has seen it before: "I am waiting
    // for you to configure me". PRIO_MEDIUM per D14, so genuine faults still win.
    Led::blinkBlueFast(Led::PRIO_MEDIUM);

    // WARNING for a device that lost its network, so the saved log keeps the outage's state
    // changes. A device being set up raises it as a matter of course.
    if (_provisioning.state == WifiProvisioning::State::AP_ASSIST) {
      LOG_WARNING("SoftAP raised for recovery: %s on %s/%u", apSsid, apIp.toString().c_str(), chosen.cidr);
    } else {
      LOG_INFO("SoftAP raised: %s on %s/%u", apSsid, apIp.toString().c_str(), chosen.cidr);
    }
    return true;
  }

  static void _tearDownAp()
  {
    if (!_apRaised) return;

    // Stop DNS before the interface it answers for disappears. Done directly rather than
    // through _serviceDns(), which cannot act here: _apRaised is still true at this point.
    if (_dnsRunning) {
      _dnsServer.stop();
      _dnsRunning = false;
    }

    // Retire the published address before the interface goes, so the carve-out filter stops
    // matching on it no later than the AP stops existing.
    _apAddressHostOrder = 0;

    WiFi.softAPdisconnect(true);
    _apRaised = false;

    // Drop the provisioning blink and hand the LED back to whatever the STA side is doing.
    // Releasing alone is not enough: the AP blink and the disconnected pulse share the
    // network layer, and WIFI_EVENT_DISCONNECTED suppresses the pulse while the AP is up,
    // so a device still searching for its network would be left showing nothing at all.
    // When connected there is nothing to restore - the healthy status layer shows through.
    Led::clearPattern(Led::PRIO_MEDIUM);
    // Connected over the wire counts too: without this an Ethernet-only Pro pulsed blue
    // forever, because only a WiFi association ever released this layer.
    if (!isFullyConnected() && !CustomEth::isServiceable()) Led::pulseBlue(Led::PRIO_MEDIUM);

    LOG_INFO("SoftAP torn down");
  }

  // The catch-all DNS responder binds INADDR_ANY:53 and answers every name with a fixed
  // address regardless of arrival interface, so leaving it up once STA is connected makes
  // the device an open resolver on the customer's LAN. Bound to AP-up-and-STA-down (D4).
  static void _serviceDns(bool ethServiceable)
  {
    // A serviceable ETH interface counts as "station-side up" here: the responder
    // must never answer LAN DNS queries on a device reachable over the wire.
    bool wanted = _apRaised && WifiProvisioning::isDnsAllowed(_provisioning, WiFi.isConnected() || ethServiceable);

    if (wanted && !_dnsRunning) {
      // Always the three-argument form: the no-arg start() only sets the resolved address
      // when it is currently zero, so it would answer with a stale IP after the AP moves.
      if (_dnsServer.start(53, "*", WiFi.softAPIP())) {
        _dnsRunning = true;
        LOG_DEBUG("Captive DNS started on %s", WiFi.softAPIP().toString().c_str());
      } else {
        LOG_WARNING("Captive DNS failed to start");
      }
    } else if (!wanted && _dnsRunning) {
      _dnsServer.stop();
      _dnsRunning = false;
      LOG_DEBUG("Captive DNS stopped");
    }
  }

  // Brings the radio in line with what the state machine decided.
  //
  // The split matters: the pure library owns WHETHER an AP should exist (_provisioning
  // .apRaised), this file owns whether one actually does (_apRaised). Nothing else may
  // set either, or the two drift.
  //
  // Reconciling like this rather than polling shouldRaiseAp() is what makes AP_ASSIST
  // work at all. onEvent(STA_ATTEMPT_FAILED) sets Context.apRaised itself when it moves
  // to AP_ASSIST, and shouldRaiseAp() is documented UNPROVISIONED-only and returns false
  // once apRaised is set - so a predicate-polling caller would never raise the radio for
  // a device that lost its network. It would sit silent and unreachable, with main.cpp
  // blocked before CustomServer::begin(), recoverable only by physical access.
  static void _reconcileApWithState()
  {
    if (_provisioning.apRaised && !_apRaised) {
      // Retried on every tick if it fails: refusing to bring up the AP is exactly the
      // state that leaves the device unreachable, so it must not be a one-shot attempt.
      _raiseAp();
    } else if (!_provisioning.apRaised && _apRaised) {
      _tearDownAp();
    }
  }

  // Runs the decision predicates each loop, then makes the radio match. The only timed
  // window left is grace; the AP is otherwise up exactly while the device cannot be
  // reached over its own network, so this mostly just re-asserts that.
  static void _serviceApLifecycle()
  {
    uint64_t nowMs = millis64();

    // The wired inputs feed the host-tested FSM predicates; permanently false on
    // products without Ethernet, so the Home evaluation is bit-identical. The
    // link query is only paid while the boot DHCP grace window can still matter.
    bool ethServiceable = CustomEth::isServiceable();
    bool ethLinkUp = (!ethServiceable && WifiProvisioning::insideWiredBootWindows(_provisioning, nowMs))
                         ? CustomEth::isLinkUp() : false;

    // custometh publishes "commissioned" before it wakes this task on the first serviceable
    // edge; apply it to this boot too (see Event::WIRED_COMMISSIONED). Level-triggered on
    // purpose: gating it on the wire still serving would miss a cable pulled (or a link
    // blip) between the publish and this wake-up, which is exactly the case it is for.
    if (!_provisioning.commissioned && CustomEth::isCommissioned()) {
      _feedProvisioning(WifiProvisioning::Event::WIRED_COMMISSIONED);
    }

    if (WifiProvisioning::shouldTearDownAp(_provisioning, nowMs, ethServiceable)) {
      WifiProvisioning::tearDownAp(_provisioning, nowMs);
      _publishedState = _provisioning.state;
    } else if (WifiProvisioning::shouldRaiseAp(_provisioning, nowMs, ethServiceable, ethLinkUp,
                                               globalHwProfile->hasEthernet)) {
      // Covers both the first raise and any later one: if the AP is somehow down while the
      // device still cannot associate, this puts it back rather than leaving it dark.
      LOG_INFO("Device not reachable over its own network - raising the SoftAP");
      WifiProvisioning::raiseAp(_provisioning, nowMs);
      _publishedState = _provisioning.state;
    }

    _reconcileApWithState();
    _serviceDns(ethServiceable);

    // Wire-only device: no WiFi GOT_IP will ever release the network LED layer, so follow
    // the wire's serviceable edges here (WiFi task only). Never entered on products
    // without Ethernet: ethServiceable is permanently false and the flag never sets.
    static bool wiredLedReleased = false;
    if (ethServiceable && !wiredLedReleased && !_apRaised) {
      Led::clearPattern(Led::PRIO_MEDIUM);
      wiredLedReleased = true;
    } else if (!ethServiceable && wiredLedReleased) {
      wiredLedReleased = false;
      // Raw association, not isFullyConnected(): that is false for the lwIP stabilisation
      // delay after GOT_IP, and nothing would clear the pulse again on a link that stays up.
      bool staUp = WiFi.isConnected() && WiFi.localIP() != IPAddress(0, 0, 0, 0);
      if (!_apRaised && !staUp) Led::pulseBlue(Led::PRIO_MEDIUM);
    }
  }

  // Evaluates a disconnect grace window once it expires. This is the non-blocking
  // replacement for the delay(WIFI_DISCONNECT_DELAY) that used to sit inline in the
  // WIFI_EVENT_DISCONNECTED case and stall the task for 15 s per failed attempt,
  // freezing AP client events, the DNS lifecycle and every timer along with it.
  static void _serviceDisconnectDeadline()
  {
    if (_disconnectDeadlineMs == 0) return;
    if (millis64() < _disconnectDeadlineMs) return;

    _disconnectDeadlineMs = 0; // Disarm first: exactly one evaluation per armed window

    // Auto-reconnect may have restored the link during the window
    if (isFullyConnected()) return;

    _countFailedAttempt("link lost and not restored");

    // Retry now, as the connect deadline does. Auto-reconnect is off, so nothing else
    // associates, and leaving it to the periodic check delayed the first attempt by up to
    // 30 s - indefinitely while other notifications kept that check's wait from timing out.
    // Not over an attempt already in flight (a failed credential write starts one), which
    // its own deadline reports.
    if (_connectDeadlineMs == 0 && _hasCredentialsWorthRetrying()) {
      _startStaAttempt();
    }

    // No portal fallback any more. Repeated failures now feed the AP-raise predicate,
    // and _serviceApLifecycle() raises the SoftAP so the device can be re-provisioned
    // from its own web interface. It no longer restarts itself out of a bad network.
  }

  // Counts one failed attempt in the state machine, the retry counter and the
  // stable-connection clock. Only the connect and grace deadlines call it.
  //
  // Also the outage log. An unreachable AP fails an attempt every 10 s, and a WARNING per
  // attempt is what the saved log keeps: a 4 h outage filled the 1000-line LittleFS log
  // and trimmed away the crash history it was needed for (#295). So the first failure and
  // a summary at a doubling interval (10 min up to a day) are WARNINGs, the rest DEBUG, so
  // even an AP gone for good, or a Pro on Ethernet with stale WiFi credentials, cannot
  // turn the saved log over.
  static void _countFailedAttempt(const char *what)
  {
    _reconnectAttempts++;
    uint64_t nowMs = millis64();
    _lastReconnectAttempt = nowMs;
    _outageFailedAttempts++;

    if (_outageStartedMs == 0) {
      _outageStartedMs = nowMs;
      _lastOutageSummaryMs = nowMs;
      LOG_WARNING("WiFi offline: %s - retrying every %d s, details at DEBUG",
                  what, WIFI_CONNECT_TIMEOUT_SECONDS);
    } else if (nowMs - _lastOutageSummaryMs >= _outageSummaryIntervalMs) {
      _lastOutageSummaryMs = nowMs;
      if (_outageSummaryIntervalMs < WIFI_OUTAGE_SUMMARY_MAX_INTERVAL_MS) _outageSummaryIntervalMs *= 2;
      LOG_WARNING("WiFi still offline after %llu s, %lu failed attempts (last: %s)",
                  (unsigned long long)((nowMs - _outageStartedMs) / 1000ULL),
                  (unsigned long)_outageFailedAttempts, what);
    } else {
      LOG_DEBUG("WiFi attempt %lu failed: %s", (unsigned long)_outageFailedAttempts, what);
    }

    _feedProvisioning(WifiProvisioning::Event::STA_ATTEMPT_FAILED);
  }

  // Ends the outage log, on reconnecting and on a credential change (the outage before it
  // is not this network's). The credential paths drop the link themselves next, and that
  // disconnect is not a lost link; GOT_IP sets the connection time again right after.
  static void _resetOutageLog()
  {
    _outageStartedMs = 0;
    _outageFailedAttempts = 0;
    _outageSummaryIntervalMs = WIFI_OUTAGE_SUMMARY_INTERVAL_MS;
    _lastWifiConnectedMillis = 0;
  }

  static bool _isPowerReset()
  {
    // Check if the reset reason indicates a power-related event
    // ESP_RST_POWERON: Power on reset (cold boot)
    // ESP_RST_BROWNOUT: Brownout reset (power supply voltage dropped below minimum)
    esp_reset_reason_t resetReason = esp_reset_reason();
    return resetReason == ESP_RST_POWERON || resetReason == ESP_RST_BROWNOUT;
  }

  // Load the SoftAP password used by the WiFi config portal. Prefers the factory-provisioned
  // value (NVS factory_ns::ap_password); falls back to DEVICE_ID, which is already part of
  // the portal SSID so users connecting to the AP can read it off the network name.
  // DEVICE_ID is 12 hex chars, which satisfies WPA2's 8-character minimum.
  static void _resolveApPassword(char* out, size_t outSize)
  {
    if (out == nullptr || outSize == 0) return;
    out[0] = '\0';

    Preferences prefs;
    if (prefs.begin(PREFERENCES_NAMESPACE_FACTORY, true)) {
      prefs.getString(FACTORY_KEY_AP_PASSWORD, out, outSize);
      prefs.end();
    }

    if (strlen(out) < 8) {
      snprintf(out, outSize, "%s", DEVICE_ID);
    }
  }

  // Non-blocking: the TLS POST runs in a one-shot task, so neither caller (the WiFi task's
  // periodic check, the eth task's tick) is stalled by a slow or firewalled endpoint. A
  // LAN-only install gives up after TELEMETRY_MAX_ATTEMPTS instead of probing forever.
  void sendOpenSourceTelemetry()
  {
#ifdef ENABLE_OPEN_SOURCE_TELEMETRY
    uint64_t now = millis64();
    bool start = false;
    portENTER_CRITICAL(&_telemetryMux);
    if (!_telemetrySent && !_telemetryTaskRunning && _telemetryAttempts < TELEMETRY_MAX_ATTEMPTS &&
        (_telemetryAttempts == 0 || now - _telemetryLastAttemptMs >= TELEMETRY_RETRY_INTERVAL_MS)) {
      _telemetryTaskRunning = true;
      _telemetryAttempts++;
      _telemetryLastAttemptMs = now;
      start = true;
    }
    portEXIT_CRITICAL(&_telemetryMux);
    if (!start) return;

    if (xTaskCreate(_telemetryTask, TELEMETRY_TASK_NAME, TELEMETRY_TASK_STACK_SIZE, nullptr, TELEMETRY_TASK_PRIORITY, nullptr) != pdPASS) {
      LOG_WARNING("Failed to create telemetry task");
      portENTER_CRITICAL(&_telemetryMux);
      _telemetryTaskRunning = false;
      portEXIT_CRITICAL(&_telemetryMux);
    }
#else
    LOG_DEBUG("Open source telemetry disabled (compile-time)");
#endif
  }

  static void _telemetryTask(void* parameter)
  {
    bool sent = _sendOpenSourceTelemetryBlocking();
    portENTER_CRITICAL(&_telemetryMux);
    if (sent) _telemetrySent = true;
    _telemetryTaskRunning = false;
    portEXIT_CRITICAL(&_telemetryMux);
    vTaskDelete(NULL);
  }

  static bool _sendOpenSourceTelemetryBlocking()
  {
#ifdef ENABLE_OPEN_SOURCE_TELEMETRY
    // Interface-agnostic: requested from both the WiFi connect path and (for an
    // Ethernet-only Home Pro) custometh's serviceable tick, same as
    // ensureMdnsStarted() above - CustomNet counts Ethernet the moment it
    // exists, where CustomWifi::isFullyConnected() never would.
    if (!CustomNet::isFullyConnected(true)) {
      LOG_DEBUG("Skipping telemetry - network not fully connected");
      return false;
    }

    // Prepare JSON payload using PSRAM allocator
    SpiRamAllocator allocator;
    JsonDocument doc(&allocator);

    // Hash the device identifier (privacy: avoid sending raw ID)
    unsigned char hash[32];
    mbedtls_sha256_context sha;
    mbedtls_sha256_init(&sha);
    mbedtls_sha256_starts(&sha, 0);
    mbedtls_sha256_update(&sha, reinterpret_cast<const unsigned char*>(DEVICE_ID), strlen((const char*)DEVICE_ID));
    mbedtls_sha256_finish(&sha, hash);
    mbedtls_sha256_free(&sha);
    
    char hashedDeviceId[65]; // 64 hex chars + null
    for (int i = 0; i < 32; i++) snprintf(&hashedDeviceId[i * 2], 3, "%02x", hash[i]);
    
    doc["hashed_device_id"] = hashedDeviceId; // Replace plain ID with hashed value
    doc["firmware_version"] = FIRMWARE_BUILD_VERSION;
    doc["sketch_md5"] = ESP.getSketchMD5();

    char jsonBuffer[TELEMETRY_JSON_BUFFER_SIZE];
    size_t jsonSize = serializeJson(doc, jsonBuffer, sizeof(jsonBuffer));
    if (jsonSize == 0 || jsonSize >= sizeof(jsonBuffer)) {
      LOG_WARNING("Telemetry JSON invalid or too large"); 
      return true; // Not retryable
    }

    const char* telemetryUrl = (globalHwProfile->product == ProductLine::HOMEPRO) ? TELEMETRY_URL_HOMEPRO : TELEMETRY_URL_HOME;

    WiFiClientSecure client;
    client.setTimeout(TELEMETRY_TIMEOUT_MS);
    client.setCACert(AWS_IOT_CORE_CA_CERT); // Use Amazon Root CA 1 for secure connection
    // The core defaults are 30 s TCP and 120 s handshake; setTimeout() alone does not reach them
    client.setHandshakeTimeout(TELEMETRY_CONNECT_TIMEOUT_MS / 1000);

    if (!client.connect(telemetryUrl, TELEMETRY_PORT, TELEMETRY_CONNECT_TIMEOUT_MS)) {
      LOG_WARNING("Telemetry connection failed");
      return false;
    }

    // Build HTTP request headers
    char header[TELEMETRY_JSON_BUFFER_SIZE];
    int headerLen = snprintf(header, sizeof(header),
                             "POST %s HTTP/1.1\r\nHost: %s\r\nUser-Agent: EnergyMe-Home/%s\r\nContent-Type: application/json\r\nContent-Length: %u\r\nConnection: close\r\n\r\n",
                             TELEMETRY_PATH,
                             telemetryUrl,
                             FIRMWARE_BUILD_VERSION,
                             (unsigned)jsonSize);
    if (headerLen <= 0 || headerLen >= (int)sizeof(header)) {
      client.stop(); 
      LOG_WARNING("Telemetry header build failed"); 
      return true; // Not retryable
    }

    // Send request
    client.write(reinterpret_cast<const uint8_t*>(header), headerLen);
    client.write(reinterpret_cast<const uint8_t*>(jsonBuffer), jsonSize);

    // Lightweight response handling (discard data, avoid dynamic allocations)
    // While we could avoid this, it is safer to ensure the server closes the connection properly
    uint64_t start = millis64();
    while (client.connected() && (millis64() - start) < TELEMETRY_TIMEOUT_MS)
    {
      while (client.available()) client.read();
      delay(10);
    }
    client.stop();

    LOG_DEBUG("Open source telemetry sent");
#endif
    return true;
  }

  static void _startWifiTask()
  {
    if (_wifiTaskHandle) { LOG_DEBUG("WiFi task is already running"); return; }
    LOG_DEBUG("Starting WiFi task with %d bytes stack", WIFI_TASK_STACK_SIZE);

    BaseType_t result = xTaskCreate(
        _wifiConnectionTask,
        WIFI_TASK_NAME,
        WIFI_TASK_STACK_SIZE,
        nullptr,
        WIFI_TASK_PRIORITY,
        &_wifiTaskHandle);
    if (result != pdPASS) { LOG_ERROR("Failed to create WiFi task"); }
  }

  static void _stopWifiTask()
  {
    if (_wifiTaskHandle == NULL)
    {
      LOG_DEBUG("WiFi task was not running");
      return;
    }

    LOG_DEBUG("Stopping WiFi task");

    // Send shutdown notification using the special shutdown event (cannot use standard stopTaskGracefully)
    xTaskNotify(_wifiTaskHandle, WIFI_EVENT_SHUTDOWN, eSetBits);

    // Wait with timeout for clean shutdown using standard pattern
    uint64_t startTime = millis64();
    
    while (_wifiTaskHandle != NULL && (millis64() - startTime) < TASK_STOPPING_TIMEOUT)
    {
      delay(TASK_STOPPING_CHECK_INTERVAL);
    }

    // Force cleanup if needed
    if (_wifiTaskHandle != NULL)
    {
      LOG_WARNING("Force stopping WiFi task after timeout");
      vTaskDelete(_wifiTaskHandle);
      _wifiTaskHandle = NULL;
    }
    else
    {
      LOG_DEBUG("WiFi task stopped gracefully");
    }

    WiFi.disconnect(true);
  }

  // ============================================================================
  // Network configuration (static IP)
  // ============================================================================

  bool getConfiguration(WifiConfiguration &config)
  {
    if (!acquireMutex(&_configMutex)) {
      LOG_ERROR("Failed to acquire configuration mutex for getConfiguration");
      return false;
    }
    config = _configuration;
    releaseMutex(&_configMutex);
    return true;
  }

  bool setConfiguration(const WifiConfiguration &config)
  {
    if (!_validateConfiguration(config)) {
      LOG_WARNING("Refusing to set invalid network configuration");
      return false;
    }

    if (!createMutexIfNeeded(&_configMutex)) return false;
    if (!acquireMutex(&_configMutex)) {
      LOG_ERROR("Failed to acquire configuration mutex for setConfiguration");
      return false;
    }
    _configuration = config;
    releaseMutex(&_configMutex);

    // NVS write runs unlocked - copy was already taken under the mutex
    _saveConfigurationToPreferences(config);

    LOG_DEBUG("Network configuration set");
    return true;
  }

  bool resetConfiguration()
  {
    LOG_DEBUG("Resetting network configuration to default");
    WifiConfiguration defaultConfig;
    if (!setConfiguration(defaultConfig)) {
      LOG_ERROR("Failed to reset network configuration");
      return false;
    }
    _setStaticBootFails(0); // Clean slate - default config is DHCP anyway
    LOG_INFO("Network configuration reset to default");
    return true;
  }

  bool getConfigurationAsJson(JsonDocument &jsonDocument)
  {
    WifiConfiguration config;
    if (!getConfiguration(config)) return false;
    configurationToJson(config, jsonDocument);
    return true;
  }

  bool setConfigurationFromJson(JsonDocument &jsonDocument, bool partial)
  {
    WifiConfiguration config;
    getConfiguration(config);

    if (!configurationFromJson(jsonDocument, config, partial)) {
      LOG_ERROR("Failed to set network configuration from JSON");
      return false;
    }

    if (!setConfiguration(config)) return false;

    // A user-saved config is the escape hatch: give the (possibly new) static IP a fresh set of
    // boot attempts so the backstop doesn't keep it disabled from previous failures.
    _setStaticBootFails(0);
    return true;
  }

  void configurationToJson(const WifiConfiguration &config, JsonDocument &jsonDocument)
  {
    jsonDocument["useStaticIp"] = config.useStaticIp;
    jsonDocument["ip"] = JsonString(config.ip);
    jsonDocument["gateway"] = JsonString(config.gateway);
    jsonDocument["subnet"] = JsonString(config.subnet);
    jsonDocument["dns1"] = JsonString(config.dns1);
    jsonDocument["dns2"] = JsonString(config.dns2);
    jsonDocument["fallbackToDhcp"] = config.fallbackToDhcp;
  }

  bool configurationFromJson(JsonDocument &jsonDocument, WifiConfiguration &config, bool partial)
  {
    if (!_validateJsonConfiguration(jsonDocument, partial)) {
      LOG_WARNING("Invalid network configuration JSON");
      return false;
    }

    if (jsonDocument["useStaticIp"].is<bool>())     config.useStaticIp = jsonDocument["useStaticIp"].as<bool>();
    if (jsonDocument["ip"].is<const char*>())       snprintf(config.ip, sizeof(config.ip), "%s", jsonDocument["ip"].as<const char*>());
    if (jsonDocument["gateway"].is<const char*>())  snprintf(config.gateway, sizeof(config.gateway), "%s", jsonDocument["gateway"].as<const char*>());
    if (jsonDocument["subnet"].is<const char*>())   snprintf(config.subnet, sizeof(config.subnet), "%s", jsonDocument["subnet"].as<const char*>());
    if (jsonDocument["dns1"].is<const char*>())     snprintf(config.dns1, sizeof(config.dns1), "%s", jsonDocument["dns1"].as<const char*>());
    if (jsonDocument["dns2"].is<const char*>())     snprintf(config.dns2, sizeof(config.dns2), "%s", jsonDocument["dns2"].as<const char*>());
    if (jsonDocument["fallbackToDhcp"].is<bool>()) config.fallbackToDhcp = jsonDocument["fallbackToDhcp"].as<bool>();

    // Cross-field validation on the merged result (catches e.g. useStaticIp=true with no IP via PATCH)
    return _validateConfiguration(config);
  }

  static bool _validateJsonConfiguration(JsonDocument &jsonDocument, bool partial)
  {
    if (jsonDocument.isNull() || !jsonDocument.is<JsonObject>()) {
      LOG_WARNING("Invalid JSON document");
      return false;
    }

    if (partial) {
      // At least one valid field must be present
      if (jsonDocument["useStaticIp"].is<bool>())    return true;
      if (jsonDocument["ip"].is<const char*>())      return true;
      if (jsonDocument["gateway"].is<const char*>()) return true;
      if (jsonDocument["subnet"].is<const char*>())  return true;
      if (jsonDocument["dns1"].is<const char*>())    return true;
      if (jsonDocument["dns2"].is<const char*>())    return true;
      if (jsonDocument["fallbackToDhcp"].is<bool>()) return true;
      LOG_WARNING("No valid fields found in JSON document");
      return false;
    }

    // Full validation - all fields must be present and of the right type
    if (!jsonDocument["useStaticIp"].is<bool>())    { LOG_WARNING("useStaticIp field is not a boolean"); return false; }
    if (!jsonDocument["ip"].is<const char*>())      { LOG_WARNING("ip field is not a string"); return false; }
    if (!jsonDocument["gateway"].is<const char*>()) { LOG_WARNING("gateway field is not a string"); return false; }
    if (!jsonDocument["subnet"].is<const char*>())  { LOG_WARNING("subnet field is not a string"); return false; }
    if (!jsonDocument["dns1"].is<const char*>())    { LOG_WARNING("dns1 field is not a string"); return false; }
    if (!jsonDocument["dns2"].is<const char*>())    { LOG_WARNING("dns2 field is not a string"); return false; }
    if (!jsonDocument["fallbackToDhcp"].is<bool>()) { LOG_WARNING("fallbackToDhcp field is not a boolean"); return false; }
    return true;
  }

  static bool _validateConfiguration(const WifiConfiguration &config)
  {
    if (config.useStaticIp) {
      // IP, gateway and subnet are mandatory and must be non-zero; DNS servers are optional
      if (!isValidIpv4(config.ip, false))      { LOG_WARNING("Static IP enabled but 'ip' is invalid"); return false; }
      if (!isValidIpv4(config.gateway, false)) { LOG_WARNING("Static IP enabled but 'gateway' is invalid"); return false; }
      if (!isValidIpv4(config.subnet, false))  { LOG_WARNING("Static IP enabled but 'subnet' is invalid"); return false; }
      if (config.dns1[0] != '\0' && !isValidIpv4(config.dns1, true)) { LOG_WARNING("Invalid 'dns1' address"); return false; }
      if (config.dns2[0] != '\0' && !isValidIpv4(config.dns2, true)) { LOG_WARNING("Invalid 'dns2' address"); return false; }

      IPAddress ip, gateway, subnet;
      if (!ip.fromString(config.ip) || !gateway.fromString(config.gateway) || !subnet.fromString(config.subnet) ||
          !WifiProvisioning::isUsableStaticAddressing(_toHostOrder(ip), _toHostOrder(gateway), _toHostOrder(subnet)))
      {
        LOG_WARNING("Static IP %s, gateway %s and subnet %s do not form a reachable network",
                    config.ip, config.gateway, config.subnet);
        return false;
      }
    }

    return true;
  }

  static void _loadConfiguration()
  {
    LOG_DEBUG("Loading network configuration from Preferences...");

    WifiConfiguration config; // Constructor sets all defaults

    Preferences preferences;
    if (preferences.begin(PREFERENCES_NAMESPACE_WIFI, true)) {
      config.useStaticIp = preferences.getBool(WIFI_CONFIG_USE_STATIC_KEY, WIFI_USE_STATIC_IP_DEFAULT);
      snprintf(config.ip, sizeof(config.ip), "%s", preferences.getString(WIFI_CONFIG_IP_KEY, "").c_str());
      snprintf(config.gateway, sizeof(config.gateway), "%s", preferences.getString(WIFI_CONFIG_GATEWAY_KEY, "").c_str());
      snprintf(config.subnet, sizeof(config.subnet), "%s", preferences.getString(WIFI_CONFIG_SUBNET_KEY, "").c_str());
      snprintf(config.dns1, sizeof(config.dns1), "%s", preferences.getString(WIFI_CONFIG_DNS1_KEY, "").c_str());
      snprintf(config.dns2, sizeof(config.dns2), "%s", preferences.getString(WIFI_CONFIG_DNS2_KEY, "").c_str());
      config.fallbackToDhcp = preferences.getBool(WIFI_CONFIG_FALLBACK_KEY, WIFI_FALLBACK_TO_DHCP_DEFAULT);
      preferences.end();
    } else {
      LOG_ERROR("Failed to open Preferences namespace for WiFi. Using default configuration");
    }

    // setConfiguration persists the (possibly default) values back to NVS, so missing keys
    // are materialized on first boot - a clean migration with no separate version flag.
    // If the stored values fail validation (corruption / firmware downgrade), fall back to
    // defaults so the config subsystem (and its mutex) is always initialized.
    if (!setConfiguration(config)) {
      LOG_WARNING("Stored network configuration invalid - reverting to defaults");
      WifiConfiguration defaultConfig;
      setConfiguration(defaultConfig);
    }

    LOG_DEBUG("Network configuration loaded");
  }

  static void _saveConfigurationToPreferences(const WifiConfiguration &config)
  {
    Preferences preferences;
    if (!preferences.begin(PREFERENCES_NAMESPACE_WIFI, false)) {
      LOG_ERROR("Failed to open Preferences namespace for WiFi");
      return;
    }

    preferences.putBool(WIFI_CONFIG_USE_STATIC_KEY, config.useStaticIp);
    preferences.putString(WIFI_CONFIG_IP_KEY, config.ip);
    preferences.putString(WIFI_CONFIG_GATEWAY_KEY, config.gateway);
    preferences.putString(WIFI_CONFIG_SUBNET_KEY, config.subnet);
    preferences.putString(WIFI_CONFIG_DNS1_KEY, config.dns1);
    preferences.putString(WIFI_CONFIG_DNS2_KEY, config.dns2);
    preferences.putBool(WIFI_CONFIG_FALLBACK_KEY, config.fallbackToDhcp);

    preferences.end();
    LOG_DEBUG("Network configuration saved to Preferences");
  }

  // Apply the network configuration to the radio. Must run after WiFi.mode() and before the
  // connection attempt. Static IP is set via WiFi.config(); when static IP is disabled we
  // leave the netif on DHCP (its boot default).
  static void _applyNetworkConfiguration()
  {
    WifiConfiguration config;
    if (!getConfiguration(config)) return;

    _staticIpApplied = false;

    if (!config.useStaticIp) {
      LOG_DEBUG("Using DHCP for IP configuration");
      return;
    }

    // Backstop: if the last few boots with this static IP all failed, ignore it and come up on
    // DHCP so the device is always recoverable. The counter is cleared once static is confirmed
    // healthy (_serviceStaticIpHealth) or the user saves a new config (setConfigurationFromJson).
    uint8_t bootFails = _getStaticBootFails();
    if (bootFails >= WIFI_STATIC_IP_MAX_BOOT_FAILS) {
      LOG_WARNING("Static IP disabled after %u failed boots - using DHCP (config kept, save again to retry)", bootFails);
      return;
    }

    IPAddress ip, gateway, subnet, dns1, dns2;
    if (!(ip.fromString(config.ip) && gateway.fromString(config.gateway) && subnet.fromString(config.subnet))) {
      LOG_WARNING("Static IP enabled but addresses invalid - using DHCP");
      return;
    }

    // DNS is mandatory for the radio to resolve hostnames (AWS/MQTT/NTP). When the user leaves it
    // blank, default the primary DNS to the gateway (routers commonly relay DNS) rather than 0.0.0.0,
    // which would silently break name resolution.
    if (!dns1.fromString(config.dns1)) dns1 = gateway;
    dns2.fromString(config.dns2); // Optional - stays 0.0.0.0 when empty

    // Count this attempt BEFORE applying, so a crash or lock-out mid-boot still accumulates.
    _setStaticBootFails(bootFails + 1);

    if (WiFi.config(ip, gateway, subnet, dns1, dns2)) {
      _staticIpApplied = true;
      _staDns[0] = (uint32_t)dns1;
      _staDns[1] = (uint32_t)dns2;
      LOG_INFO("Static IP configured: %s (gateway: %s, attempt %u)", config.ip, config.gateway, bootFails + 1);
    } else {
      LOG_ERROR("Failed to apply static IP configuration - falling back to DHCP");
    }
  }

  // Persistent count of consecutive static-IP boots that did not reach healthy connectivity.
  // Backs the boot-fail backstop in _applyNetworkConfiguration. Stored in wifi_ns.
  static uint8_t _getStaticBootFails()
  {
    Preferences preferences;
    if (!preferences.begin(PREFERENCES_NAMESPACE_WIFI, true)) return 0;
    uint8_t count = preferences.getUChar(WIFI_CONFIG_STATIC_FAILS_KEY, 0);
    preferences.end();
    return count;
  }

  static void _setStaticBootFails(uint8_t count)
  {
    Preferences preferences;
    if (!preferences.begin(PREFERENCES_NAMESPACE_WIFI, false)) {
      LOG_ERROR("Failed to open Preferences to update static boot-fail counter");
      return;
    }
    preferences.putUChar(WIFI_CONFIG_STATIC_FAILS_KEY, count);
    preferences.end();
  }

  // Services the two static-IP safety nets from the periodic WiFi check (runs only when a static IP
  // was actually applied this boot). Recovery is always by restart-onto-DHCP, never by live netif
  // reconfiguration (WiFi.config(0,0,0) races lwIP and asserts in ip4_route during the IP-less window).
  static void _serviceStaticIpHealth(bool internetReachable)
  {
    if (!_staticIpApplied) return; // DHCP boot, or static was skipped by the backstop - nothing to manage

    // Backstop clear: reaching a periodic check still connected means the static IP is past the early
    // crash/assoc window and is not a boot-loop offender. Clear the counter (internet-independent, so a
    // valid LAN-only static IP is never disabled). Gated on _staticIpApplied, so the DHCP recovery boot
    // (where static was skipped) never clears it - that would re-arm a known-bad static IP and oscillate.
    if (!_staticBackstopCleared) {
      _setStaticBootFails(0);
      _staticBackstopCleared = true;
      LOG_INFO("Static IP stable - boot-fail backstop counter cleared");
    }

    // DHCP auto-recovery: only when the user opted in, and only until the first successful check
    // (so a later internet blip on a good static IP can never reboot the device off it).
    if (_staticRecoveryResolved) return;

    // The connectivity probe follows the default route, and while Ethernet serves that is the
    // wire: the result says nothing about the WiFi static IP. Judging by it would restart a
    // device wired to an isolated LAN off a good WiFi address, or bless a bad one. No verdict
    // until WiFi carries the traffic. Never true on products without Ethernet.
    if (CustomEth::isServiceable()) return;

    WifiConfiguration config;
    if (!getConfiguration(config) || !config.fallbackToDhcp) return;

    if (internetReachable) {
      _staticRecoveryResolved = true; // Confirmed good - disarm for the rest of this boot
      return;
    }

    _staticInternetFailStreak++;
    if (_staticInternetFailStreak < WIFI_STATIC_IP_FAIL_STREAK) {
      LOG_WARNING("Static IP has no internet (%u/%u) - will recover on DHCP if it persists",
                  _staticInternetFailStreak, WIFI_STATIC_IP_FAIL_STREAK);
      return;
    }

    // Persistently unreachable: force the backstop so the next boot comes up on DHCP, then restart once.
    // The restart gate's minimum uptime is already satisfied by the time the periodic check fires.
    _staticRecoveryResolved = true;
    LOG_WARNING("Static IP has no internet - forcing DHCP and restarting to recover (static config kept in NVS)");
    _setStaticBootFails(WIFI_STATIC_IP_MAX_BOOT_FAILS);
    setRestartSystem("Static IP unreachable - recovering on DHCP");
  }

  TaskInfo getTaskInfo()
  {
    return getTaskInfoSafely(_wifiTaskHandle, WIFI_TASK_STACK_SIZE, &_heartbeat);
  }
}