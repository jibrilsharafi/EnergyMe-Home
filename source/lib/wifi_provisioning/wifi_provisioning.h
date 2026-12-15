// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2025 Jibril Sharafi

#pragma once

#include <cstddef>
#include <cstdint>

// Pure, dependency-free WiFi provisioning decision logic.
//
// Holds every rule that decides *what* should happen during provisioning: which
// state the device is in, when the SoftAP goes up and comes down, when the
// catch-all DNS responder may run, whether a request qualifies for the
// authentication carve-out, and which AP subnet is safe to use.
//
// It deliberately knows nothing about Arduino, FreeRTOS, lwIP or NVS. The caller
// feeds it events and a millisecond clock and acts on the answers. That is what
// makes it host-testable, and the reason the counter separation below can be
// regression-tested at all.

namespace WifiProvisioning {

// Timing. Milliseconds.
//
// Only the grace window is timed. The AP itself is not on a clock: it is up exactly
// while the device cannot be reached over its own network, and comes down when it can.
// A meter whose router died must stay fixable by walking up to it, and the assist AP
// keeps full authentication (see isAuthBypassAllowed), so holding it up costs little.
#define WIFI_PROVISIONING_GRACE_MS (5UL * 60UL * 1000UL)         // AP stays up this long after a successful connect

// Consecutive association failures before the AP is raised to ask for help.
#define WIFI_PROVISIONING_AP_RAISE_THRESHOLD 5

// Only /24 to /28 are accepted by NetworkInterface::config(); anything else is a
// hard failure at runtime, so candidate subnets never stray outside that range.
#define WIFI_PROVISIONING_MIN_CIDR 24
#define WIFI_PROVISIONING_MAX_CIDR 28

// Grace (counted from init()) for a wired link that has not obtained an address yet
// (cable in, DHCP negotiating): the recovery AP raise is held back this long so
// a normally-leasing network never sees an AP blip on a zero-touch first boot.
#define WIFI_PROVISIONING_WIRED_DHCP_GRACE_MS (15UL * 1000UL)

// Scan hold (see isScanHoldActive). The minimum covers the UI's next poll (every 1.2-1.5 s)
// starting the scan; the cap bounds how long a request can keep the STA from retrying.
#define WIFI_PROVISIONING_SCAN_HOLD_MIN_MS (5UL * 1000UL)
#define WIFI_PROVISIONING_SCAN_HOLD_MAX_MS (20UL * 1000UL)

// Window (counted from init()) in which a product WITH a wired interface cannot have reported
// link yet: the driver starts after this state machine, the PHY autonegotiates, and
// esp_eth polls link every 2 s. Until it ends "link down" only means "not known yet",
// so the AP raise is held back; link still down afterwards counts as "no cable".
#define WIFI_PROVISIONING_WIRED_LINK_DETECT_MS (10UL * 1000UL)
static_assert(WIFI_PROVISIONING_WIRED_LINK_DETECT_MS < WIFI_PROVISIONING_WIRED_DHCP_GRACE_MS,
              "the link-detect window must end inside the DHCP grace");

enum class State : uint8_t {
    UNPROVISIONED,   // No stored credentials. AP up, DNS on, auth carve-out active.
    STA_CONNECTING,  // Association in progress or being retried.
    AP_ASSIST,       // In-service device that lost its network. AP up, full auth.
    GRACE,           // STA is up and the AP is deliberately held open a while longer.
    STA_ONLY,        // Steady state. AP down.
    Count
};

constexpr uint8_t STATE_COUNT = (uint8_t)State::Count;

// Wire/log name for a state, e.g. for %s in a log line instead of the numeric
// value. Falls back to "unprovisioned" for an out-of-range value.
const char *stateName(State state);

enum class Event : uint8_t {
    STA_CONNECTED,
    STA_ATTEMPT_FAILED,     // One association attempt gave up
    STA_LOST,               // Was connected, dropped
    CREDENTIALS_SUBMITTED,
    CREDENTIALS_CLEARED,    // The stored credentials were erased (WiFi reset)
    AP_LAST_CLIENT_LEFT,    // No stations remain associated to the SoftAP
    WIRED_COMMISSIONED,     // The wire proved the device in service during this boot
    TICK                    // Time passed; re-evaluate the timers
};

struct Context {
    State state;

    // Live, not a boot snapshot. Seeded by init() from what the driver has stored, and
    // set again on every successful association, which is proof the stored credentials
    // work. A device provisioned during this boot must therefore fall back to AP_ASSIST
    // when its network later drops, not to UNPROVISIONED: the latter opens the auth
    // carve-out on the AP and re-raises it every cooldown for as long as the outage lasts.
    bool hasCredentials;

    // These two must stay separate. `_forceReconnectInternal()` fires from the
    // periodic check every 30 s while STA is down and increments the retry
    // counter; if the AP-raise predicate read the same counter it would be driven
    // by the retry timer rather than by genuine association failures, and would
    // never settle while the AP is up.
    uint32_t staRetryAttempts;
    uint32_t apRaiseTriggers;

    // The device has been network-commissioned over a wired interface at least
    // once (set from the persisted Ethernet marker at init, or by
    // WIRED_COMMISSIONED the moment that marker is first written). A commissioned
    // device is provisioned regardless of WiFi credentials: its recovery AP is
    // AP_ASSIST (full auth), never UNPROVISIONED with the carve-out open. Only
    // a factory reset clears the marker. Always false on WiFi-only products.
    bool commissioned;

    bool apRaised;
    uint64_t apRaisedAtMs;   // Diagnostics only; the AP is not lifetime-bounded

    // When init() ran. The wired boot windows count from here, not from power-on: a slow
    // boot (dev chip report, LittleFS format, post-OTA) must not eat them before the wired
    // driver had a chance - seen on the bench as a 4 s AP blip on a cabled device.
    uint64_t initAtMs;

    uint64_t graceStartedAtMs;
};

// Sets the initial state from what NVS holds. `nowMs` seeds the AP timers when the
// device comes up with nothing to connect to. `commissioned` marks a device the
// wire has already proven in service (see Context.commissioned). `wiredPresent`: the
// product has a wired interface, so the boot raise is decided by shouldRaiseAp()
// (which can see the wire) instead of here. Always false on WiFi-only products.
void init(Context &context, bool hasCredentials, uint64_t nowMs, bool commissioned = false,
          bool wiredPresent = false);

// Applies an event and returns the resulting state. Pure apart from `context`.
State onEvent(Context &context, Event event, uint64_t nowMs);

// Timer evaluation, safe to call as often as the caller likes. Returns true when
// the caller should tear the AP down: a finished grace window, or a serviceable
// wired interface (the device is reachable over the wire). Every other reason to
// lower the AP is a state change, not the passage of time.
bool shouldTearDownAp(const Context &context, uint64_t nowMs, bool wiredReachable = false);

// True when the device cannot be reached over its own network and has no AP up yet.
// Holds for UNPROVISIONED (nothing to connect to) and for AP_ASSIST (credentials that
// do not work), and keeps holding until STA associates or the wire becomes
// serviceable. `wiredLinkUp` with no address holds the raise back for the boot
// DHCP grace window only; `wiredPresent` holds it back for the shorter boot
// link-detect window, before the link state can be known at all. Nothing expires the
// raise itself, so a device that loses its network stays reachable by walking up to
// it rather than going dark.
bool shouldRaiseAp(const Context &context, uint64_t nowMs, bool wiredReachable = false, bool wiredLinkUp = false,
                   bool wiredPresent = false);

// True while a wired link could still be coming up after init() (the DHCP grace, which
// contains the link-detect window). Callers use it to tick fast and to query the link.
bool insideWiredBootWindows(const Context &context, uint64_t nowMs);

// A user-requested network scan pauses STA association retries. The driver refuses to
// scan while associating, and a device retrying credentials that cannot work starts the
// next attempt the instant the last one times out, so without a pause no scan ever runs.
// The hold leaves the client's next poll time to start the scan, lasts while it runs, and
// is capped so a scan that never starts cannot stop retries for good. 0 = no hold.
bool isScanHoldActive(uint64_t holdStartedAtMs, uint64_t nowMs, bool scanRunning);

// Whether a STA disconnect opens the grace window whose expiry reports a failed attempt.
// Not while an attempt is timed: its connect deadline is the one reporter of it, and the
// driver reports a failed association through this same disconnect, so counting it here
// too would feed STA_ATTEMPT_FAILED twice and raise the AP in half the intended attempts.
// An open window is never pushed out (a flapping link would never be evaluated), and a
// scan pause's disconnect is a cancelled attempt, not a lost link.
bool opensDisconnectGrace(bool attemptTimed, bool graceArmed, bool scanHoldActive);

// Applies the teardown, including the settle to STA_ONLY when a grace window ends.
// Every path that lowers the AP goes through here, so no caller can leave the state
// describing an AP that is no longer up.
void tearDownAp(Context &context, uint64_t nowMs);

// Applies the raise.
void raiseAp(Context &context, uint64_t nowMs);

// The health check must not restart a device that is serving perfectly well on the
// AP netif with no upstream network. Serving on either interface counts.
bool isNetworkServiceable(bool staConnected, bool apServing);

// The authentication carve-out.
//
// `fromApNetif` is a caller-supplied claim, and this function cannot verify it. The
// current caller derives it by comparing the connection's recorded destination address
// against the SoftAP address, which is NOT proof of arrival interface - lwIP's weak host
// model may accept a packet addressed to the AP address on another interface. The
// device's own loopback probe does come out false (127.0.0.1 never equals the AP
// address); a LAN host with a static route to the AP subnet is the open question, and
// only hardware can settle it.
//
// Treat `state == UNPROVISIONED` as the real gate. That is why this returns false for
// every other state regardless of `fromApNetif`, and false for OTA in all states.
bool isAuthBypassAllowed(State state, bool fromApNetif, bool isOtaRoute);

// The catch-all DNS responder answers every name with the AP address regardless of
// arrival interface, so it may only run while there is no LAN to leak onto.
bool isDnsAllowed(const Context &context, bool staConnected);

struct Subnet {
    uint32_t address;  // Host-order, the AP's own address (x.y.z.1)
    uint8_t cidr;
};

// True when the two networks share any address. lwIP resolves an ambiguous route
// to the *first* matching interface rather than the longest prefix, and netif_add
// prepends, so an AP raised after STA would win every ambiguous match and send
// LAN-destined traffic out of the AP.
bool subnetsOverlap(uint32_t addressA, uint8_t cidrA, uint32_t addressB, uint8_t cidrB);

// Picks the first candidate AP subnet that collides with none of the occupied
// networks (live STA subnet, configured WiFi static IP, and on products with
// Ethernet the live ETH subnet and configured ETH static IP). Configured-but-
// not-live addresses matter on their own: a configuration backup restored from
// a different LAN carries a foreign address that is applied before the AP is
// raised.
//
// Returns false when every candidate collides, which the caller must treat as
// "do not raise the AP" rather than falling back to a colliding default.
bool selectApSubnetAvoiding(const Subnet *occupied, size_t occupiedCount, Subnet &out);

// Candidate list, exposed for tests and for logging.
size_t candidateSubnetCount();
Subnet candidateSubnet(size_t index);

// Prefix length of a host-order netmask, e.g. 0xFFFFFF00 -> 24.
//
// Returns 0 for a non-contiguous mask (0xFF00FF00 and friends). A netmask must be a
// run of ones followed by a run of zeros; anything else is malformed and callers must
// not treat the result as a usable prefix. Reading it from a live interface is not a
// guarantee of well-formedness, so this is checked rather than assumed.
uint8_t cidrFromNetmask(uint32_t netmask);

// Host-order netmask for a prefix length, e.g. 24 -> 0xFFFFFF00.
//
// Defined for the whole range 0..32 inclusive. A naive 0xFFFFFFFF << (32 - cidr) is
// undefined behaviour at cidr == 0, where the shift width equals the operand width;
// this handles that case explicitly.
uint32_t netmaskFromCidr(uint8_t cidr);

// Whether a connection (host-order addresses) really came in over the SoftAP. The
// destination alone is not proof of arrival interface: with Ethernet up, lwIP accepts a
// wired packet addressed to the AP address and routes the reply back out ETH. A real AP
// client always has an address the SoftAP leased, inside its subnet. apAddress 0 = no AP.
bool isApPeer(uint32_t localAddress, uint32_t remoteAddress, uint32_t apAddress, uint8_t apCidr);

// Static IPv4 fields accepted by the WiFi setup page. The setup page sends them only
// when the advanced section is open; `enabled` is that choice. Kept as plain data so
// the setup-specific defaults and safety policy can be host-tested. Address validation
// stays in the network-configuration module, which applies the same rules as the
// Configuration page.
struct StaticIpSetup {
    bool enabled;
    char ip[16];
    char gateway[16];
    char subnet[16];
    char dns1[16];
    char dns2[16];
    bool fallbackToDhcp;
};

// Defaults to DHCP with the setup page's subnet. The advanced section is collapsed
// unless the installer opens it, so nothing is sent and the stored config is untouched.
void initStaticIpSetup(StaticIpSetup &setup);

// Applies the setup-page defaults and safety policy before the configuration module
// validates it: subnet 255.255.255.0 when blank, DNS1 = gateway when blank, and
// fallbackToDhcp always true so a typo can never strand the device.
void normalizeStaticIpSetup(StaticIpSetup &setup);

// True when a live SoftAP would overlap a newly configured static network. The
// setup path must move or tear down the AP before applying that static address.
// apAddress 0 means no AP is up.
bool shouldMoveApForStatic(uint32_t apAddress, uint8_t apCidr,
                           uint32_t staticAddress, uint8_t staticCidr);

// Whether a static address, gateway and netmask (host order) describe a network the
// device can actually reach: a contiguous mask between /1 and /30, the gateway inside
// the same network, and neither address equal to each other, the network address or
// the broadcast address. Each field can be a valid IPv4 on its own and the set still
// be unreachable, e.g. a gateway typed from a different LAN.
bool isUsableStaticAddressing(uint32_t address, uint32_t gateway, uint32_t netmask);

// What the setup request does with its optional Ethernet static-IP block. Ethernet
// only exists on some products, so a request that asks for it on a product without
// it is refused rather than silently dropped: the installer would otherwise believe
// an address was provisioned.
enum class EthernetSetupDecision {
    NOT_REQUESTED,        // No Ethernet block: nothing to do, stored config untouched
    ACCEPT,               // Validate with the Ethernet configuration module and store it
    REJECT_NO_ETHERNET,   // Product has no Ethernet hardware
};

EthernetSetupDecision decideEthernetSetup(bool requested, bool productHasEthernet);

}  // namespace WifiProvisioning
