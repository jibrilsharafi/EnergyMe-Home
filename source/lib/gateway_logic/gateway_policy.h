// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Jibril Sharafi

#pragma once

#include <cstddef>
#include <cstdint>

// Pure logic for the gateway executor (openspec capability: gateway-modules):
// canonical addresses, read/write classification, write grants, target MAC
// binding decisions. Sockets, ARP lookups, SHA-256 and
// JSON live in the firmware; everything here is host-testable.

namespace GatewayLogic {

// Ids are persisted in the grant blob: never renumber.
enum class Module : uint8_t { HTTP = 1, HTTPS = 2, MODBUS_TCP = 3, TCP = 4, UDP = 5, MQTT = 6 };
bool parseModule(const char *text, Module *out);
const char *moduleName(Module module);

enum class Access : uint8_t { NONE, READ, WRITE };

inline constexpr size_t DIGEST_BYTES = 32;

// ---------------------------------------------------------------------------
// Canonical addresses
// ---------------------------------------------------------------------------

enum class ModbusTable : uint8_t { COILS, DISCRETE_INPUTS, INPUT_REGISTERS, HOLDING_REGISTERS };

struct ModbusAddress {
    uint8_t unit;
    ModbusTable table;
    uint16_t address;
};

inline constexpr size_t MODBUS_ADDRESS_BUFFER = 16; // "u255/hr65535" + NUL

// `u<unit>/<table><addr>`: unit 0-255, table co|di|ir|hr, zero-based decimal
// address 0-65535, no leading zeros, lowercase only.
bool parseModbusAddress(const char *text, ModbusAddress *out);
bool formatModbusAddress(const ModbusAddress &address, char *out, size_t cap);

bool isWritableTable(ModbusTable table); // co, hr
bool tableForFunction(uint8_t fc, ModbusTable *out);
// Read: 1-4 by table. Write: 5/6 for one value, 15/16 for several or when
// `writeMultiple`. 0 when the table cannot be written.
uint8_t functionFor(ModbusTable table, bool write, size_t count, bool writeMultiple);
bool modbusRangeFits(uint16_t address, uint32_t count); // count >= 1 and address + count <= 65536

// `<METHOD> <path before ?>`; false when it does not fit.
bool formatHttpAddress(const char *method, const char *path, char *out, size_t cap);

// Length of the path before its query.
size_t httpPathLength(const char *path);

// ---------------------------------------------------------------------------
// Write grants
// ---------------------------------------------------------------------------

inline constexpr size_t GRANT_MAX_ENTRIES = 8;
inline constexpr size_t GRANT_ALLOW_MAX = 4;
inline constexpr size_t GRANT_ALLOW_SLOT_BYTES = 48;
inline constexpr size_t GRANT_ENTRY_BYTES = 201;
inline constexpr uint8_t GRANT_BLOB_VERSION = 1;
inline constexpr size_t GRANT_BLOB_MAX_BYTES = 1 + GRANT_MAX_ENTRIES * GRANT_ENTRY_BYTES;
// Compact JSON of the list. The largest plain entry (https, 192.168.255.255,
// port 65535, "kind":"write", four 48-byte paths) is 283 B, so eight take 2273 B.
// Paths full of JSON-escaped bytes (" or \) can exceed it; such lists are refused.
inline constexpr size_t GRANT_JSON_MAX_BYTES = 3072;
inline constexpr size_t GRANT_ALLOW_TEXT_BUFFER = GRANT_ALLOW_SLOT_BYTES + 1;
inline constexpr size_t MAC_TEXT_BUFFER = 18;

struct GrantEntry {
    uint8_t ip[4];
    uint16_t port;
    Module module;
    bool wildcard; // allow: ["*"]
    uint8_t allowCount;
    // Path, topic or Modbus range text (NUL-padded, not terminated at 48 bytes).
    uint8_t allow[GRANT_ALLOW_MAX][GRANT_ALLOW_SLOT_BYTES];
};

// One entry as it arrives from JSON. Strings may be null when absent.
struct GrantInput {
    const char *ip;
    int64_t port;
    const char *module;
    const char *kind; // null or "write"; "read" is refused
    const char *mac;  // refused when present: the MAC travels on the request
    const char *const *allow;
    size_t allowCount;
};

// nullptr when valid (and `out` filled), else a short reason for logs and the
// REST 400 body.
const char *validateGrant(const GrantInput &input, GrantEntry *out);

bool parseMac(const char *text, uint8_t out[6]); // lowercase aa:bb:..; refuses zero, broadcast, multicast
void formatMac(const uint8_t mac[6], char *out, size_t cap);

// Text form of allow slot `i` ("*", a path or a range); false if out of range.
bool grantAllowText(const GrantEntry &entry, size_t i, char *out, size_t cap);

// Version byte + count fixed-size entries. Returns the blob length, 0 on error.
size_t serializeGrants(const GrantEntry *entries, size_t count, uint8_t *out, size_t cap);
// False on a wrong version, a length that is not a whole number of entries, or
// any entry that fails re-validation; `count` is then 0.
bool deserializeGrants(const uint8_t *blob, size_t length, GrantEntry *out, size_t cap, size_t *count);

// ---------------------------------------------------------------------------
// Classification
// ---------------------------------------------------------------------------

struct PolicyRequest {
    Module module;
    uint8_t ip[4];
    uint16_t port;
    Access access;
    // http/https: method and the expanded path (query ignored by the matcher)
    const char *method;
    const char *path;
    bool hasBody; // non-empty body or body_b64
    // The caller asserts the literal request is a read of its own target (collector
    // job steps): a non-GET http/https request or a tcp/udp payload is classed read.
    bool declaredRead;
    // modbus_tcp
    uint8_t function;
    ModbusAddress modbus;
    const uint16_t *values;
    size_t valueCount;
    // tcp/udp
    size_t payloadLength;
    // mqtt: always a write
    const char *topic;
};

enum class Verdict { READ, WRITE, BAD_ARGS };

// Classes the request from the module rules and `declaredRead`.
Verdict classify(const PolicyRequest &request);

enum class GrantMatch { ALLOWED, NOT_ALLOWED, OUT_OF_RANGE };

// For a request classed write: the first entry that admits it.
GrantMatch matchWriteGrant(const PolicyRequest &request, const GrantEntry *entries, size_t count, int *entryIndex);

// ---------------------------------------------------------------------------
// Target MAC binding
// ---------------------------------------------------------------------------

// Host-order addresses.
bool isOnLink(uint32_t target, uint32_t interfaceAddress, uint32_t netmask);

enum class MacAction {
    NONE,    // no MAC on the request and none needed
    COMPARE, // compare the ARP entry after connect, before the first byte
    REJECT   // refuse before any socket opens
};

struct MacDecision {
    MacAction action;
    const char *reasonCode;   // REJECT, and COMPARE on a mismatch
    const char *reasonDetail; // MAC_REQUIRED or TARGET_MAC_CHANGED
};

// `writeLike`: classed write without the caller's declaration. `sensitive`: a
// secret placeholder was expanded. An on-link target needs the request MAC when
// either holds; a MAC on an off-link target is refused.
MacDecision macDecisionFor(bool hasMac, bool onLink, bool writeLike, bool sensitive);

// ---------------------------------------------------------------------------
// Digests
// ---------------------------------------------------------------------------

bool parseHexDigest(const char *text, uint8_t out[DIGEST_BYTES]); // exactly 64 lowercase hex
void formatHexDigest(const uint8_t digest[DIGEST_BYTES], char *out, size_t cap);
bool digestEquals(const uint8_t *a, const uint8_t *b); // constant time over 32 bytes

} // namespace GatewayLogic
