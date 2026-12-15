// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2025 Jibril Sharafi

#pragma once

#include <Arduino.h>
#include <ArduinoJson.h>
#include <AdvancedLogger.h>
#include <esp_system.h>
#include <esp_wifi.h>
#include <ESPmDNS.h>
#include <lwip/dns.h>
#include <mbedtls/sha256.h>
#include <DNSServer.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>

#include "awsconfig.h"
#include "constants.h"
#include "factory_keys.h"
#include "globals.h"
#include "led.h"
#include "utils.h"
#include "wifi_provisioning.h" // Pure provisioning decision logic (Arduino-free, host-testable)

#define WIFI_TASK_NAME "wifi_task"
#define WIFI_TASK_STACK_SIZE (8 * 1024) // Week-long high-water mark hit 5580 bytes (only 564 bytes free at 6 KB) on the pre-rework task, so 8 KB for margin. Those were the WiFiManager portal paths and they are gone; the AP lifecycle, DNS and scan paths that replaced them have not been measured on hardware
#define WIFI_TASK_PRIORITY 5

#define WIFI_CONFIG_PORTAL_SSID "EnergyMe"
#define WIFI_HOSTNAME_PREFIX PRODUCT_SLUG // DHCP hostname on WiFi and Ethernet: <slug>-<device id>
#define WIFI_HOSTNAME_DEVICE_ID_LENGTH 12 // The device id is a MAC as hex; bounding it keeps the longest slug inside the 32-byte netif hostname
#define WIFI_HOSTNAME_BUFFER_SIZE 32
static_assert(sizeof(WIFI_HOSTNAME_PREFIX) + 1 + WIFI_HOSTNAME_DEVICE_ID_LENGTH <= WIFI_HOSTNAME_BUFFER_SIZE, "hostname does not fit the netif limit");

#define WIFI_CONNECT_TIMEOUT_SECONDS 10
#define WIFI_CONNECT_TIMEOUT_POWER_RESET_SECONDS (5 * 60)  // Extended timeout for the FIRST attempt after a power reset only (router likely rebooting)
#define WIFI_CREDENTIAL_WRITE_RETRY_DELAY_MS 250    // Settle time between a disconnect and retrying esp_wifi_set_config(), which is refused while the STA is connecting
#define WIFI_STA_DISCONNECT_SETTLE_POLL_MS 10       // Poll step while waiting for the association bit to clear before a new attempt
#define WIFI_STA_DISCONNECT_SETTLE_MAX_MS 500       // Bound of that wait: esp_wifi_disconnect() is asynchronous, normally settled within a few ms
#define WIFI_OUTAGE_SUMMARY_INTERVAL_MS (10 * 60 * 1000ULL) // While offline, the first WARNING summary after this; each failed attempt logs at DEBUG
#define WIFI_OUTAGE_SUMMARY_MAX_INTERVAL_MS (24 * 60 * 60 * 1000ULL) // The summary interval doubles up to this
#define WIFI_DISCONNECT_DELAY (15 * 1000)           // Delay after WiFi disconnected to allow automatic reconnection
#define WIFI_AP_LIFECYCLE_TICK_MS (10 * 1000)       // How often the AP lifetime/grace predicates are evaluated while the SoftAP is up
#define WIFI_AP_PENDING_TICK_MS (1 * 1000)          // Tick while a deferred AP raise waits on the wired boot windows (Ethernet products only)
#define WIFI_SCAN_MS_PER_CHANNEL 120                // Per-channel dwell. The default (~300 ms) makes a full scan long enough that a phone on the SoftAP times out waiting
#define WIFI_GATEWAY_SCAN_MIN_MS_PER_CHANNEL 30     // Gateway wifi_scan: leave a quiet channel early, max stays WIFI_SCAN_MS_PER_CHANNEL
#define WIFI_GATEWAY_SCAN_HOME_DWELL_MS 30          // Gateway wifi_scan: back on the home channel between channels (IDF default), keeps MQTT alive while connected
#define WIFI_SCAN_HOLD_TICK_MS 500                  // Tick while association retries are paused for a scan, so they resume promptly once it ends
#define WIFI_SCAN_MAX_RESULTS 30                    // Cap the JSON response; a dense apartment block can see far more than a user will scroll
#define WIFI_SCAN_RESULTS_TTL_MS (2 * 60 * 1000)    // How long a completed result set is served before it is freed and re-scanned. The driver holds the full set in internal RAM, so it must not be kept for the rest of the uptime
#define WIFI_STABLE_CONNECTION_DURATION (5 * 60 * 1000)    // Duration of uninterrupted WiFi connection to reset the reconnection counter
#define WIFI_PERIODIC_CHECK_INTERVAL (30 * 1000)    // Interval to check WiFi connection status (does not need to be too frequent since we have an event-based system)
#define WIFI_FORCE_RECONNECT_DELAY (2 * 1000)      // Delay after forcing reconnection
#define WIFI_LWIP_STABILIZATION_DELAY (1 * 1000)    // Delay after WiFi connection to allow lwIP network stack to stabilize (prevents DNS/UDP crashes)
#define SETUP_NETWORK_WAIT_TIMEOUT_MS (60 * 1000)   // How long setup() waits for either interface before starting the rest of the system anyway. Bounds the case where no STA link is possible and no SoftAP subnet is available, which would otherwise block the web server from ever starting

// Connectivity test - TCP connect to public anycast IPs (no DNS lookup needed). Several operators
// and ports, tried in order until one answers, so a firewall blocking one of them (e.g. outbound
// DNS to anything but the local resolver) does not make the device think it is offline.
// 1 s per target keeps the offline worst case at ~3 s (some callers run on async_tcp, 5 s watchdog).
// lwIP retransmits the first SYN only at 3 s, so a longer timeout would not survive a lost SYN anyway.
#define CONNECTIVITY_TEST_TIMEOUT_MS (1 * 1000)
#define CONNECTIVITY_TEST_TARGETS { {"8.8.8.8", 53}, {"1.1.1.1", 443}, {"9.9.9.9", 443} } // Google DNS, Cloudflare DoH, Quad9 DoH

#define MDNS_HOSTNAME "energyme"

// Network configuration (static IP)
// =====================================================
// Defaults are chosen so a freshly provisioned device behaves exactly as before: DHCP.
#define WIFI_USE_STATIC_IP_DEFAULT false
#define WIFI_FALLBACK_TO_DHCP_DEFAULT true          // Auto-revert to DHCP if a configured static IP can't reach the internet

// Two independent safety nets protect against a bad static IP locking the device out. Both recover
// only by restarting onto DHCP - never by reconfiguring the live netif, which races lwIP (an in-flight
// UDP send asserts in ip4_route during the IP-less window):
//   1. Boot-fail backstop (always on): a persistent counter is incremented BEFORE the static IP is
//      applied on each boot and cleared once the device proves the static IP is not a boot-loop
//      offender (it stays connected past the early crash window). After this many consecutive failed
//      boots the static IP is ignored at startup and the device comes up on DHCP - so a static IP
//      that crashes or fails to associate can never brick it.
//   2. DHCP auto-recovery (only when fallbackToDhcp is set): if a static IP that DID come up has no
//      internet for several consecutive periodic checks, force the backstop and restart once; the
//      next boot comes up clean on DHCP. Disarms after the first successful check so a later internet
//      blip on a good static IP never triggers it. LAN-only users leave fallbackToDhcp off.
#define WIFI_STATIC_IP_MAX_BOOT_FAILS 3
#define WIFI_STATIC_IP_FAIL_STREAK 2               // Consecutive periodic internet failures before DHCP auto-recovery

// Preferences keys for persistent storage (wifi_ns). Max 15 chars each.
#define WIFI_CONFIG_USE_STATIC_KEY "useStatic"
#define WIFI_CONFIG_IP_KEY "ip"
#define WIFI_CONFIG_GATEWAY_KEY "gateway"
#define WIFI_CONFIG_SUBNET_KEY "subnet"
#define WIFI_CONFIG_DNS1_KEY "dns1"
#define WIFI_CONFIG_DNS2_KEY "dns2"
#define WIFI_CONFIG_FALLBACK_KEY "fallback"
#define WIFI_CONFIG_STATIC_FAILS_KEY "staticFails" // Consecutive failed static-IP boots (backstop)

// Network configuration: static IP. Stored in NVS (wifi_ns) and applied at WiFi init.
// All addresses are stored as strings for easy validation.
struct WifiConfiguration {
    bool useStaticIp;
    char ip[IP_ADDRESS_BUFFER_SIZE];
    char gateway[IP_ADDRESS_BUFFER_SIZE];
    char subnet[IP_ADDRESS_BUFFER_SIZE];
    char dns1[IP_ADDRESS_BUFFER_SIZE];
    char dns2[IP_ADDRESS_BUFFER_SIZE];
    bool fallbackToDhcp; // When static IP is enabled, auto-revert to DHCP if the gateway is unreachable

    WifiConfiguration()
        : useStaticIp(WIFI_USE_STATIC_IP_DEFAULT),
          fallbackToDhcp(WIFI_FALLBACK_TO_DHCP_DEFAULT) {
      ip[0] = '\0';
      gateway[0] = '\0';
      subnet[0] = '\0';
      dns1[0] = '\0';
      dns2[0] = '\0';
    }
};

// Open Source Telemetry
// =====================
// NOTE: Build-time flag ENABLE_OPEN_SOURCE_TELEMETRY controls whether telemetry is sent.
//       Set -DENABLE_OPEN_SOURCE_TELEMETRY=0 or remove the define to disable.
// Product is a runtime (factory-NVS) value, not a build flag, so the endpoint is picked
// at the call site via globalHwProfile->product, like the AWS IoT topics/rules.
#ifdef ENV_DEV
#define TELEMETRY_URL_HOME "5jyfvyfmubfr6rw7tx7ozb4foq0hstkk.lambda-url.eu-west-1.on.aws"
#define TELEMETRY_URL_HOMEPRO "7vamemex2tdwqgp5qfiytsb37m0tcwhr.lambda-url.eu-west-1.on.aws"
#else
#define TELEMETRY_URL_HOME "vd2obqbugurdyhbf4iaxrzmk4i0njltb.lambda-url.eu-west-1.on.aws"
#define TELEMETRY_URL_HOMEPRO "26jgpjiel7qdotp3rkpa7dvui40ynllt.lambda-url.eu-west-1.on.aws"
#endif
#define TELEMETRY_PORT 443
#define TELEMETRY_PATH "/"
#define TELEMETRY_TIMEOUT_MS (1 * 1000) // Very short timeout since we don't really care about the response
#define TELEMETRY_JSON_BUFFER_SIZE 512 // Sufficient for {hashed_device_id, firmware_version, sketch_md5}
#define TELEMETRY_CONNECT_TIMEOUT_MS (10 * 1000) // TCP connect and TLS handshake each
#define TELEMETRY_MAX_ATTEMPTS 5 // Per boot; a LAN-only install stops trying after these
#define TELEMETRY_RETRY_INTERVAL_MS (10 * 60 * 1000)
#define TELEMETRY_TASK_NAME "telemetry_task"
#define TELEMETRY_TASK_STACK_SIZE (8 * 1024) // One TLS handshake; the MQTT task uses ~6 KB for its own
#define TELEMETRY_TASK_PRIORITY 1

// One entry of lwIP's resolver list as a raw IPAddress dword, 0 when empty or not IPv4. The
// list is global (not per netif). A plain memory read, so it is safe from an event callback,
// where the esp_netif getters behind dnsIP() are not.
static inline uint32_t lwipDnsServer(uint8_t index)
{
    const ip_addr_t *server = dns_getserver(index);
    return (server != nullptr && IP_IS_V4(server)) ? ip_2_ip4(server)->addr : 0;
}

namespace CustomWifi
{
    bool begin();
    void stop();
    
    bool isFullyConnected(bool requireInternet = false);

    // True when the SoftAP is up and has an address, so the web server is reachable
    // on it regardless of the STA link.
    bool isApServing();

    // Lock-free check against the SoftAP's own address, published by the WiFi task when the AP
    // is raised and cleared when it comes down. Safe from any task, including the AsyncTCP task
    // inside a request filter: a plain volatile load and a compare, with no esp_netif call,
    // unlike WiFi.softAPIP(). Always false while no AP is up.
    bool isApAddress(const IPAddress &address);
    // isApAddress(local) and the peer is inside the SoftAP subnet: a connection that
    // really came through the AP, not a LAN host that addressed the AP address
    bool isApConnection(const IPAddress &localAddress, const IPAddress &remoteAddress);

    // Lock-free snapshot of the provisioning state. Safe to call from any task, including
    // the AsyncTCP task inside a request filter: it is a plain load of a uint8_t-backed
    // enum, no mutex and no NVS. The Phase 4 auth carve-out gates on this.
    WifiProvisioning::State getProvisioningState();

    // SSID the driver has stored, i.e. what WiFi.begin() would try. Empty when unprovisioned.
    void getStoredSsid(char *out, size_t outSize);

    // True when the last credential submission could not be written to the driver.
    // setCredentials() answers as soon as the request is queued, so the HTTP 200 is sent
    // before the write is attempted; without surfacing this, a rejected write looks like
    // success to the user and the password is silently discarded.
    bool lastCredentialWriteFailed();

    // Hand the network LED layer back after borrowing it (web OTA). The WiFi task re-applies
    // the AP blink or the offline pulse; clearing it bare would show a false healthy green.
    void refreshNetworkLed();

    // Async network scan for the provisioning UI. startScan() returns false when a scan
    // cannot be started right now; during an association attempt it also asks the WiFi task
    // to pause retries, and the results call reports "running" until the radio is free.
    // Status is "running" / "complete" / "unavailable" so the client can poll.
    // `forceRescan` is the explicit "Scan again" press: it retires a cached set that would
    // otherwise be re-served unchanged. Polling must leave it false, or a client would keep
    // restarting the scan it is waiting on.
    bool startScan();
    void getScanResultsAsJson(JsonDocument &jsonDocument, bool forceRescan = false);

    // Blocking scan for the LAN gateway `wifi_scan` op, called from the gateway task. Never
    // switches the radio on: UNAVAILABLE when the STA is not running or the provisioning AP
    // is up, BUSY during an association attempt or a provisioning scan. Fills up to `cap`
    // `records` (caller's buffer, strongest first); `found` is how many the scan saw.
    // `channel` 0 scans every channel.
    enum class GatewayScanResult { OK, UNAVAILABLE, BUSY, FAILED, NO_MEMORY };
    GatewayScanResult scanForGateway(uint8_t channel, bool showHidden, wifi_ap_record_t *records, uint16_t cap,
                                     uint16_t *count, uint16_t *found);

    // Last association failure: reason code and string, SSID, BSSID, RSSI. These were only
    // ever visible through the removed WiFiManager /diagnostic page (D11).
    void getDisconnectDiagnosticsAsJson(JsonDocument &jsonDocument);
    bool testConnectivity(); // Test actual network connectivity (check gateway and DNS)
    void forceReconnect();   // Force immediate WiFi reconnection
    void notifyWiredStateChanged(); // Wake the WiFi task so the AP/LED follow an Ethernet change at once

    // DNS servers the station last brought (lease or static config), 0.0.0.0 when unknown.
    // Lock-free. lwIP's resolver list is global, so the live WiFi.STA.dnsIP() cannot answer this.
    void getStaDnsServers(IPAddress &dns1, IPAddress &dns2);

    // Starts the mDNS responder if it is not already running. The WiFi connect path
    // does this itself; an Ethernet-only device (Pro with no credentials) has no
    // such path, so custometh calls this when the wire becomes serviceable. The
    // ESP-IDF responder answers on every netif once running, ETH included.
    bool ensureMdnsStarted();

    // Sends the one-shot anonymous usage ping (hashed device id, firmware version,
    // sketch MD5) if not already sent this boot. Same story as ensureMdnsStarted:
    // the WiFi connect path calls this itself; an Ethernet-only device (Pro with
    // no credentials) has no such path, so custometh calls this when the wire
    // becomes serviceable. Idempotent and a no-op once ENABLE_OPEN_SOURCE_TELEMETRY
    // is off or the ping has already gone out.
    void sendOpenSourceTelemetry();

    void resetWifi();

    // Set new WiFi credentials and trigger reconnection. When `networkConfig` is
    // supplied (the setup page's advanced static-IP block), it is saved and applied
    // only after the credential write succeeds, so the first association attempt
    // already uses it. Null leaves the stored network configuration untouched.
    // A non-null `restartReason` (a string literal) makes the WiFi task restart the device
    // once it has finished processing this submission, so a restart cannot overtake the
    // credential and static-IP writes the way a restart requested by the caller would.
    bool setCredentials(const char* ssid, const char* password,
                        const WifiConfiguration *networkConfig = nullptr,
                        const char *restartReason = nullptr);

    // Network configuration management - direct struct operations
    bool getConfiguration(WifiConfiguration &config);
    bool setConfiguration(const WifiConfiguration &config); // Persists to NVS; caller restarts to apply
    bool resetConfiguration();

    // Network configuration management - JSON operations
    bool getConfigurationAsJson(JsonDocument &jsonDocument);
    bool setConfigurationFromJson(JsonDocument &jsonDocument, bool partial = false);
    void configurationToJson(const WifiConfiguration &config, JsonDocument &jsonDocument);
    bool configurationFromJson(JsonDocument &jsonDocument, WifiConfiguration &config, bool partial = false);

    // Task information
    TaskInfo getTaskInfo();
}