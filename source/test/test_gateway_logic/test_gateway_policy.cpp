// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Jibril Sharafi
//
// Host unit tests for the gateway policy (openspec gateway-modules): canonical
// addresses, read/write classification, write grants and read declarations,
// MAC binding decisions and digests. Written from the spec scenarios.

#include <unity.h>
#include <cstdio>
#include <cstring>
#include <initializer_list>
#include "gateway_logic.h"
#include "gateway_policy.h"

using namespace GatewayLogic;

// ============================================================================
// Helpers
// ============================================================================

static uint32_t hostIp(uint8_t a, uint8_t b, uint8_t c, uint8_t d) {
    return (static_cast<uint32_t>(a) << 24) | (static_cast<uint32_t>(b) << 16) | (static_cast<uint32_t>(c) << 8) | d;
}

// Arbitrary 32-byte "digest": the policy only compares bytes, it never hashes.
static void fakeDigest(uint8_t seed, uint8_t out[DIGEST_BYTES]) {
    for (size_t i = 0; i < DIGEST_BYTES; i++) out[i] = static_cast<uint8_t>(seed * 31 + i * 7 + 1);
}

// Independent hex formatter so tests do not rely on formatHexDigest.
static void toHex(const uint8_t digest[DIGEST_BYTES], char out[65]) {
    for (size_t i = 0; i < DIGEST_BYTES; i++) snprintf(out + i * 2, 3, "%02x", digest[i]);
}

static const char *validate(const char *ip, int64_t port, const char *module, const char *kind, const char *mac,
                            std::initializer_list<const char *> allow, GrantEntry *out) {
    GrantInput in{};
    in.ip = ip;
    in.port = port;
    in.module = module;
    in.kind = kind;
    in.mac = mac;
    in.allow = allow.begin();
    in.allowCount = allow.size();
    return validateGrant(in, out);
}

static GrantEntry entry(const char *ip, int64_t port, const char *module, const char *kind, const char *mac,
                        std::initializer_list<const char *> allow) {
    GrantEntry e;
    memset(&e, 0, sizeof(e));
    const char *reason = validate(ip, port, module, kind, mac, allow, &e);
    TEST_ASSERT_NULL_MESSAGE(reason, reason ? reason : "");
    return e;
}

static bool refused(const char *ip, int64_t port, const char *module, const char *kind, const char *mac,
                    std::initializer_list<const char *> allow) {
    GrantEntry e;
    memset(&e, 0, sizeof(e));
    return validate(ip, port, module, kind, mac, allow, &e) != nullptr;
}

static const uint8_t XWEB_IP[4] = {192, 168, 2, 40};

static PolicyRequest httpReq(const char *method, const char *path, Access access = Access::NONE, bool hasBody = false,
                             uint16_t port = 80, Module module = Module::HTTP) {
    PolicyRequest r;
    memset(&r, 0, sizeof(r));
    r.module = module;
    memcpy(r.ip, XWEB_IP, 4);
    r.port = port;
    r.access = access;
    r.method = method;
    r.path = path;
    r.hasBody = hasBody;
    return r;
}

static PolicyRequest modbusReq(uint8_t fc, const char *address, const uint16_t *values, size_t count,
                               Access access = Access::NONE, uint16_t port = 502) {
    PolicyRequest r;
    memset(&r, 0, sizeof(r));
    r.module = Module::MODBUS_TCP;
    r.ip[0] = 192; r.ip[1] = 168; r.ip[2] = 2; r.ip[3] = 50;
    r.port = port;
    r.access = access;
    r.function = fc;
    TEST_ASSERT_TRUE_MESSAGE(parseModbusAddress(address, &r.modbus), address);
    r.values = values;
    r.valueCount = count;
    return r;
}

static PolicyRequest rawReq(Module module, uint16_t port, size_t length, Access access = Access::NONE) {
    PolicyRequest r;
    memset(&r, 0, sizeof(r));
    r.module = module;
    r.ip[0] = 192; r.ip[1] = 168; r.ip[2] = 2; r.ip[3] = 60;
    r.port = port;
    r.access = access;
    r.payloadLength = length;
    return r;
}

// ============================================================================
// New ops and reserved headers
// ============================================================================

void test_parse_new_ops(void) {
    TEST_ASSERT_TRUE(parseOp("tcp_request") == Op::TCP_REQUEST);
    TEST_ASSERT_TRUE(parseOp("https_request") == Op::HTTPS_REQUEST);
    TEST_ASSERT_TRUE(parseOp("tls_probe") == Op::TLS_PROBE);
    TEST_ASSERT_EQUAL_STRING("tcp_request", opName(Op::TCP_REQUEST));
    TEST_ASSERT_EQUAL_STRING("https_request", opName(Op::HTTPS_REQUEST));
    TEST_ASSERT_EQUAL_STRING("tls_probe", opName(Op::TLS_PROBE));
}

void test_parse_module(void) {
    Module m;
    TEST_ASSERT_TRUE(parseModule("http", &m) && m == Module::HTTP);
    TEST_ASSERT_TRUE(parseModule("https", &m) && m == Module::HTTPS);
    TEST_ASSERT_TRUE(parseModule("modbus_tcp", &m) && m == Module::MODBUS_TCP);
    TEST_ASSERT_TRUE(parseModule("tcp", &m) && m == Module::TCP);
    TEST_ASSERT_TRUE(parseModule("udp", &m) && m == Module::UDP);
    TEST_ASSERT_TRUE(parseModule("mqtt", &m) && m == Module::MQTT);
    TEST_ASSERT_FALSE(parseModule("ftp", &m));
    TEST_ASSERT_FALSE(parseModule("HTTP", &m));
    TEST_ASSERT_FALSE(parseModule(nullptr, &m));
    TEST_ASSERT_EQUAL_STRING("modbus_tcp", moduleName(Module::MODBUS_TCP));
}

// ============================================================================
// Canonical Modbus addresses
// ============================================================================

void test_modbus_address_round_trip(void) {
    const char *good[] = {"u3/hr3000", "u0/co0", "u255/ir65535", "u1/di0", "u12/hr100", "u1/co65535"};
    for (const char *s : good) {
        ModbusAddress a;
        TEST_ASSERT_TRUE_MESSAGE(parseModbusAddress(s, &a), s);
        char out[MODBUS_ADDRESS_BUFFER];
        TEST_ASSERT_TRUE_MESSAGE(formatModbusAddress(a, out, sizeof(out)), s);
        TEST_ASSERT_EQUAL_STRING(s, out);
    }
    ModbusAddress a;
    TEST_ASSERT_TRUE(parseModbusAddress("u3/hr3000", &a));
    TEST_ASSERT_EQUAL_UINT8(3, a.unit);
    TEST_ASSERT_TRUE(a.table == ModbusTable::HOLDING_REGISTERS);
    TEST_ASSERT_EQUAL_UINT16(3000, a.address);
    TEST_ASSERT_TRUE(parseModbusAddress("u1/di7", &a) && a.table == ModbusTable::DISCRETE_INPUTS);
    TEST_ASSERT_TRUE(parseModbusAddress("u1/ir7", &a) && a.table == ModbusTable::INPUT_REGISTERS);
    TEST_ASSERT_TRUE(parseModbusAddress("u1/co7", &a) && a.table == ModbusTable::COILS);
}

void test_modbus_address_malformed(void) {
    const char *bad[] = {"u256/hr1", "u1/hr65536", "u1/hr007", "u1/xx5", "U1/HR5", "u01/hr5", "u1/hr",
                         "u1hr5",   "",           "u1/hr5 ",  "u1/hr-1", "u/hr5", "u1/HR5", "u1/hr40001x"};
    for (const char *s : bad) {
        ModbusAddress a;
        TEST_ASSERT_FALSE_MESSAGE(parseModbusAddress(s, &a), s);
    }
    ModbusAddress a;
    TEST_ASSERT_FALSE(parseModbusAddress(nullptr, &a));
}

void test_modbus_format_small_cap(void) {
    ModbusAddress a{255, ModbusTable::HOLDING_REGISTERS, 65535};
    char out[MODBUS_ADDRESS_BUFFER];
    TEST_ASSERT_TRUE(formatModbusAddress(a, out, sizeof(out)));
    TEST_ASSERT_EQUAL_STRING("u255/hr65535", out);
    char tiny[5];
    TEST_ASSERT_FALSE(formatModbusAddress(a, tiny, sizeof(tiny)));
}

void test_modbus_function_codes(void) {
    TEST_ASSERT_EQUAL_UINT8(1, functionFor(ModbusTable::COILS, false, 1, false));
    TEST_ASSERT_EQUAL_UINT8(5, functionFor(ModbusTable::COILS, true, 1, false));
    TEST_ASSERT_EQUAL_UINT8(15, functionFor(ModbusTable::COILS, true, 2, false));
    TEST_ASSERT_EQUAL_UINT8(15, functionFor(ModbusTable::COILS, true, 1, true));
    TEST_ASSERT_EQUAL_UINT8(2, functionFor(ModbusTable::DISCRETE_INPUTS, false, 1, false));
    TEST_ASSERT_EQUAL_UINT8(4, functionFor(ModbusTable::INPUT_REGISTERS, false, 1, false));
    TEST_ASSERT_EQUAL_UINT8(3, functionFor(ModbusTable::HOLDING_REGISTERS, false, 2, false));
    TEST_ASSERT_EQUAL_UINT8(6, functionFor(ModbusTable::HOLDING_REGISTERS, true, 1, false));
    TEST_ASSERT_EQUAL_UINT8(16, functionFor(ModbusTable::HOLDING_REGISTERS, true, 2, false));
    TEST_ASSERT_EQUAL_UINT8(16, functionFor(ModbusTable::HOLDING_REGISTERS, true, 1, true));
    // Read-only tables cannot be written
    TEST_ASSERT_EQUAL_UINT8(0, functionFor(ModbusTable::INPUT_REGISTERS, true, 1, false));
    TEST_ASSERT_EQUAL_UINT8(0, functionFor(ModbusTable::DISCRETE_INPUTS, true, 1, false));
    TEST_ASSERT_TRUE(isWritableTable(ModbusTable::COILS));
    TEST_ASSERT_TRUE(isWritableTable(ModbusTable::HOLDING_REGISTERS));
    TEST_ASSERT_FALSE(isWritableTable(ModbusTable::INPUT_REGISTERS));
    TEST_ASSERT_FALSE(isWritableTable(ModbusTable::DISCRETE_INPUTS));
}

void test_modbus_table_for_function(void) {
    ModbusTable t;
    TEST_ASSERT_TRUE(tableForFunction(1, &t) && t == ModbusTable::COILS);
    TEST_ASSERT_TRUE(tableForFunction(2, &t) && t == ModbusTable::DISCRETE_INPUTS);
    TEST_ASSERT_TRUE(tableForFunction(3, &t) && t == ModbusTable::HOLDING_REGISTERS);
    TEST_ASSERT_TRUE(tableForFunction(4, &t) && t == ModbusTable::INPUT_REGISTERS);
    TEST_ASSERT_TRUE(tableForFunction(5, &t) && t == ModbusTable::COILS);
    TEST_ASSERT_TRUE(tableForFunction(6, &t) && t == ModbusTable::HOLDING_REGISTERS);
    TEST_ASSERT_TRUE(tableForFunction(15, &t) && t == ModbusTable::COILS);
    TEST_ASSERT_TRUE(tableForFunction(16, &t) && t == ModbusTable::HOLDING_REGISTERS);
    TEST_ASSERT_FALSE(tableForFunction(0, &t));
    TEST_ASSERT_FALSE(tableForFunction(7, &t));
    TEST_ASSERT_FALSE(tableForFunction(23, &t));
}

void test_modbus_range_fits(void) {
    TEST_ASSERT_FALSE(modbusRangeFits(65500, 100)); // spec: u1/hr65500 + count 100
    TEST_ASSERT_TRUE(modbusRangeFits(65436, 100));  // ends exactly at 65536
    TEST_ASSERT_FALSE(modbusRangeFits(65437, 100));
    TEST_ASSERT_TRUE(modbusRangeFits(65535, 1));
    TEST_ASSERT_FALSE(modbusRangeFits(65535, 2));
    TEST_ASSERT_FALSE(modbusRangeFits(0, 0)); // count 0
    TEST_ASSERT_TRUE(modbusRangeFits(0, 65536));
    TEST_ASSERT_FALSE(modbusRangeFits(0, 65537));
}

// ============================================================================
// HTTP addresses and safe paths
// ============================================================================

void test_http_address_drops_query(void) {
    char out[64];
    TEST_ASSERT_TRUE(formatHttpAddress("POST", "/x?k=secret", out, sizeof(out)));
    TEST_ASSERT_EQUAL_STRING("POST /x", out);
    TEST_ASSERT_TRUE(formatHttpAddress("GET", "/rpc/Switch.Set?id=0&on=false", out, sizeof(out)));
    TEST_ASSERT_EQUAL_STRING("GET /rpc/Switch.Set", out);
    TEST_ASSERT_TRUE(formatHttpAddress("DELETE", "/a/b", out, sizeof(out)));
    TEST_ASSERT_EQUAL_STRING("DELETE /a/b", out);
    char tiny[7];
    TEST_ASSERT_FALSE(formatHttpAddress("POST", "/abcdef", tiny, sizeof(tiny)));
    TEST_ASSERT_EQUAL_size_t(2, httpPathLength("/a?b=c"));
    TEST_ASSERT_EQUAL_size_t(4, httpPathLength("/a/b"));
    TEST_ASSERT_EQUAL_size_t(1, httpPathLength("/?"));
}

// ============================================================================
// Grant validation
// ============================================================================

void test_grant_valid_entries(void) {
    GrantEntry e = entry("192.168.2.40", 80, "http", nullptr, nullptr, {"/rpc/Switch.*"});
    TEST_ASSERT_TRUE(e.module == Module::HTTP);
    TEST_ASSERT_EQUAL_UINT8(192, e.ip[0]);
    TEST_ASSERT_EQUAL_UINT8(40, e.ip[3]);
    TEST_ASSERT_EQUAL_UINT16(80, e.port);
    TEST_ASSERT_FALSE(e.wildcard);
    TEST_ASSERT_EQUAL_UINT8(1, e.allowCount);
    char text[GRANT_ALLOW_TEXT_BUFFER];
    TEST_ASSERT_TRUE(grantAllowText(e, 0, text, sizeof(text)));
    TEST_ASSERT_EQUAL_STRING("/rpc/Switch.*", text);
    TEST_ASSERT_FALSE(grantAllowText(e, 1, text, sizeof(text)));

    GrantEntry w = entry("192.168.2.40", 80, "http", "write", nullptr, {"*"});
    TEST_ASSERT_TRUE(w.wildcard);
    TEST_ASSERT_TRUE(grantAllowText(w, 0, text, sizeof(text)));
    TEST_ASSERT_EQUAL_STRING("*", text);

    GrantEntry two = entry("192.168.2.40", 80, "http", nullptr, nullptr, {"/cgi-bin/login.lua", "/cgi-bin/set*"});
    TEST_ASSERT_EQUAL_UINT8(2, two.allowCount);
    TEST_ASSERT_TRUE(grantAllowText(two, 1, text, sizeof(text)));
    TEST_ASSERT_EQUAL_STRING("/cgi-bin/set*", text);

    entry("192.168.2.50", 502, "modbus_tcp", nullptr, nullptr, {"u1/hr100:2=0..400", "u1/co0:4", "u2/hr0:1"});
    entry("10.20.0.5", 502, "modbus_tcp", "write", nullptr, {"u1/hr65535:1"});
    entry("172.16.0.1", 443, "https", "write", nullptr, {"/a", "/b", "/c", "/d"});

    // Raw grants take only "*"
    GrantEntry uw = entry("192.168.2.61", 4210, "udp", "write", nullptr, {"*"});
    TEST_ASSERT_TRUE(uw.wildcard);
    GrantEntry tw = entry("192.168.2.61", 4000, "tcp", nullptr, nullptr, {"*"});
    TEST_ASSERT_TRUE(tw.wildcard);
}

void test_grant_invalid_entries(void) {
    uint8_t d[DIGEST_BYTES];
    fakeDigest(2, d);
    char hex[65];
    toHex(d, hex);

    const char *mac = nullptr;
    // Target
    TEST_ASSERT_TRUE(refused("8.8.8.8", 80, "http", nullptr, mac, {"/a"}));
    TEST_ASSERT_TRUE(refused("192.168.2", 80, "http", nullptr, mac, {"/a"}));
    TEST_ASSERT_TRUE(refused(nullptr, 80, "http", nullptr, mac, {"/a"}));
    TEST_ASSERT_TRUE(refused("192.168.2.40", 0, "http", nullptr, mac, {"/a"}));
    TEST_ASSERT_TRUE(refused("192.168.2.40", 65536, "http", nullptr, mac, {"/a"}));
    TEST_ASSERT_TRUE(refused("192.168.2.40", 80, "ftp", nullptr, mac, {"/a"}));
    TEST_ASSERT_TRUE(refused("192.168.2.40", 80, nullptr, nullptr, mac, {"/a"}));
    // Kind
    TEST_ASSERT_TRUE(refused("192.168.2.40", 80, "http", "admin", mac, {"/a"}));
    TEST_ASSERT_TRUE(refused("192.168.2.40", 80, "http", "WRITE", mac, {"/a"}));
    // Allow count
    TEST_ASSERT_TRUE(refused("192.168.2.40", 80, "http", nullptr, mac, {}));
    TEST_ASSERT_TRUE(refused("192.168.2.40", 80, "http", nullptr, mac, {"/a", "/b", "/c", "/d", "/e"}));
    // Modbus
    TEST_ASSERT_TRUE(refused("192.168.2.50", 502, "modbus_tcp", nullptr, mac, {"u1/di0:4"}));
    TEST_ASSERT_TRUE(refused("192.168.2.50", 502, "modbus_tcp", nullptr, mac, {"u1/ir0:4"}));
    TEST_ASSERT_TRUE(refused("192.168.2.50", 502, "modbus_tcp", "read", mac, {"u1/hr100:2"}));
    TEST_ASSERT_TRUE(refused("192.168.2.50", 502, "modbus_tcp", nullptr, mac, {"u1/hr65535:2"}));
    TEST_ASSERT_TRUE(refused("192.168.2.50", 502, "modbus_tcp", nullptr, mac, {"u1/hr65536:1"}));
    TEST_ASSERT_TRUE(refused("192.168.2.50", 502, "modbus_tcp", nullptr, mac, {"u1/hr100:2=400..0"}));
    TEST_ASSERT_TRUE(refused("192.168.2.50", 502, "modbus_tcp", nullptr, mac, {"u1/hr100:2=0..65536"}));
    TEST_ASSERT_TRUE(refused("192.168.2.50", 502, "modbus_tcp", nullptr, mac, {"u1/hr100:0"}));
    TEST_ASSERT_TRUE(refused("192.168.2.50", 502, "modbus_tcp", nullptr, mac, {"u1/hr100"}));
    TEST_ASSERT_TRUE(refused("192.168.2.50", 502, "modbus_tcp", nullptr, mac, {"u256/hr100:1"}));
    TEST_ASSERT_TRUE(refused("192.168.2.50", 502, "modbus_tcp", nullptr, mac, {"*"}));
    // Read declarations are gone: kind "read" is refused for every module
    TEST_ASSERT_TRUE(refused("192.168.2.40", 80, "http", "read", mac, {"POST /cgi-bin/datachart.cgi"}));
    TEST_ASSERT_TRUE(refused("192.168.2.40", 80, "http", "read", mac, {"/cgi-bin/datachart.cgi"}));
    TEST_ASSERT_TRUE(refused("192.168.2.40", 443, "https", "read", mac, {"/a"}));
    // HTTP write paths
    TEST_ASSERT_TRUE(refused("192.168.2.40", 80, "http", nullptr, mac, {"rpc/Switch.Set"}));
    TEST_ASSERT_TRUE(refused("192.168.2.40", 80, "http", nullptr, mac, {"/rpc/Switch.Set?id=0"}));
    TEST_ASSERT_TRUE(refused("192.168.2.40", 80, "http", nullptr, mac, {"/rpc/*/Set"}));
    TEST_ASSERT_TRUE(refused("192.168.2.40", 80, "http", nullptr, mac, {"/rpc/a b"}));
    TEST_ASSERT_TRUE(refused("192.168.2.40", 80, "http", nullptr, mac, {"*", "/a"}));
    TEST_ASSERT_TRUE(refused("192.168.2.40", 80, "http", nullptr, mac, {"POST /a"}));
    // Raw grants accept only ["*"]
    TEST_ASSERT_TRUE(refused("192.168.2.61", 4210, "tcp", nullptr, mac, {hex}));
    TEST_ASSERT_TRUE(refused("192.168.2.61", 4210, "udp", nullptr, mac, {hex}));
    TEST_ASSERT_TRUE(refused("192.168.2.61", 4210, "tcp", nullptr, mac, {"*", hex}));
    TEST_ASSERT_TRUE(refused("192.168.2.61", 4210, "udp", nullptr, mac, {"*", "*"}));
    TEST_ASSERT_TRUE(refused("192.168.2.61", 4210, "udp", "read", mac, {"*"}));
    TEST_ASSERT_TRUE(refused("192.168.2.61", 4210, "tcp", "read", mac, {"*"}));
    TEST_ASSERT_TRUE(refused("192.168.2.61", 4210, "udp", nullptr, mac, {"/a"}));
    // A grant never carries a MAC: it travels on the request
    const char *macs[] = {"00:11:22:33:44:55", "", "00-11-22-33-44-55", "ff:ff:ff:ff:ff:ff"};
    for (const char *m : macs) {
        TEST_ASSERT_TRUE_MESSAGE(refused("192.168.2.40", 80, "http", nullptr, m, {"/a"}), m);
    }
}

void test_grant_48_byte_boundary(void) {
    char path48[49];
    path48[0] = '/';
    memset(path48 + 1, 'a', 47);
    path48[48] = '\0';
    char path49[50];
    path49[0] = '/';
    memset(path49 + 1, 'a', 48);
    path49[49] = '\0';
    TEST_ASSERT_FALSE(refused("192.168.2.40", 80, "http", nullptr, nullptr, {path48}));
    TEST_ASSERT_TRUE(refused("192.168.2.40", 80, "http", nullptr, nullptr, {path49}));

    GrantEntry e = entry("192.168.2.40", 80, "http", nullptr, nullptr, {path48});
    char text[GRANT_ALLOW_TEXT_BUFFER];
    TEST_ASSERT_TRUE(grantAllowText(e, 0, text, sizeof(text)));
    TEST_ASSERT_EQUAL_STRING(path48, text); // full 48 bytes, no terminator in the slot

    // Modbus string over 48 bytes
    char modbus49[50];
    memset(modbus49, '0', sizeof(modbus49));
    memcpy(modbus49, "u1/hr100:", 9);
    modbus49[48] = '1';
    modbus49[49] = '\0';
    TEST_ASSERT_TRUE(refused("192.168.2.50", 502, "modbus_tcp", nullptr, nullptr, {modbus49}));
}

void test_parse_and_format_mac(void) {
    uint8_t mac[6];
    TEST_ASSERT_TRUE(parseMac("00:11:22:33:44:5f", mac));
    TEST_ASSERT_EQUAL_UINT8(0x5f, mac[5]);
    TEST_ASSERT_TRUE(parseMac("02:00:00:00:00:01", mac)); // locally administered unicast
    TEST_ASSERT_FALSE(parseMac("ff:ff:ff:ff:ff:ff", mac));
    TEST_ASSERT_FALSE(parseMac("01:00:5e:7f:ff:fa", mac));
    TEST_ASSERT_FALSE(parseMac("33:33:00:00:00:01", mac)); // IPv6 multicast
    TEST_ASSERT_FALSE(parseMac("00:00:00:00:00:00", mac));
    TEST_ASSERT_FALSE(parseMac("00:11:22:33:44:5F", mac));
    TEST_ASSERT_FALSE(parseMac(nullptr, mac));
    char out[MAC_TEXT_BUFFER];
    const uint8_t m[6] = {0x00, 0xaa, 0xbb, 0xcc, 0xdd, 0xee};
    formatMac(m, out, sizeof(out));
    TEST_ASSERT_EQUAL_STRING("00:aa:bb:cc:dd:ee", out);
}

// ============================================================================
// Grant blob
// ============================================================================

static void assertEntriesEqual(const GrantEntry &a, const GrantEntry &b) {
    TEST_ASSERT_EQUAL_MEMORY(a.ip, b.ip, 4);
    TEST_ASSERT_EQUAL_UINT16(a.port, b.port);
    TEST_ASSERT_TRUE(a.module == b.module);
    TEST_ASSERT_EQUAL(a.wildcard, b.wildcard);
    TEST_ASSERT_EQUAL_UINT8(a.allowCount, b.allowCount);
    for (size_t i = 0; i < a.allowCount; i++) {
        char ta[GRANT_ALLOW_TEXT_BUFFER], tb[GRANT_ALLOW_TEXT_BUFFER];
        TEST_ASSERT_TRUE(grantAllowText(a, i, ta, sizeof(ta)));
        TEST_ASSERT_TRUE(grantAllowText(b, i, tb, sizeof(tb)));
        TEST_ASSERT_EQUAL_STRING(ta, tb);
    }
}

static size_t fillEight(GrantEntry *entries) {
    char path48[49];
    path48[0] = '/';
    memset(path48 + 1, 'z', 47);
    path48[48] = '\0';
    entries[0] = entry("192.168.2.40", 80, "http", nullptr, nullptr, {"/cgi-bin/login.lua", "/cgi-bin/set*"});
    entries[1] = entry("192.168.2.40", 80, "http", nullptr, nullptr, {"/rpc/Switch.*", path48});
    entries[2] = entry("192.168.2.41", 80, "https", nullptr, nullptr, {"*"});
    entries[3] = entry("192.168.2.50", 502, "modbus_tcp", nullptr, nullptr, {"u1/hr100:2=0..400", "u1/co0:4"});
    entries[4] = entry("192.168.2.61", 4210, "udp", nullptr, nullptr, {"*"});
    entries[5] = entry("192.168.2.42", 8080, "http", nullptr, nullptr, {"/a", "/b*", "/c", path48});
    entries[6] = entry("10.20.0.5", 9000, "tcp", nullptr, nullptr, {"*"});
    entries[7] = entry("172.16.5.5", 65535, "modbus_tcp", nullptr, nullptr, {"u255/hr65535:1"});
    return 8;
}

void test_grant_blob_round_trip(void) {
    GrantEntry entries[GRANT_MAX_ENTRIES];
    memset(entries, 0, sizeof(entries));
    size_t n = fillEight(entries);
    TEST_ASSERT_EQUAL_size_t(1609, GRANT_BLOB_MAX_BYTES);

    static uint8_t blob[GRANT_BLOB_MAX_BYTES];
    size_t len = serializeGrants(entries, n, blob, sizeof(blob));
    TEST_ASSERT_EQUAL_size_t(1609, len);
    TEST_ASSERT_EQUAL_UINT8(GRANT_BLOB_VERSION, blob[0]);

    GrantEntry back[GRANT_MAX_ENTRIES];
    size_t count = 99;
    TEST_ASSERT_TRUE(deserializeGrants(blob, len, back, GRANT_MAX_ENTRIES, &count));
    TEST_ASSERT_EQUAL_size_t(8, count);
    for (size_t i = 0; i < n; i++) assertEntriesEqual(entries[i], back[i]);

    // One entry is 1 + 201 bytes
    TEST_ASSERT_EQUAL_size_t(1 + GRANT_ENTRY_BYTES, serializeGrants(entries, 1, blob, sizeof(blob)));
    TEST_ASSERT_EQUAL_size_t(202, 1 + GRANT_ENTRY_BYTES);
    // Too small a buffer
    TEST_ASSERT_EQUAL_size_t(0, serializeGrants(entries, 8, blob, 1608));
}

void test_grant_blob_corruption_refused(void) {
    GrantEntry entries[GRANT_MAX_ENTRIES];
    memset(entries, 0, sizeof(entries));
    size_t n = fillEight(entries);
    static uint8_t blob[GRANT_BLOB_MAX_BYTES];
    size_t len = serializeGrants(entries, n, blob, sizeof(blob));
    TEST_ASSERT_EQUAL_size_t(1609, len);
    GrantEntry back[GRANT_MAX_ENTRIES];
    size_t count;

    static uint8_t bad[GRANT_BLOB_MAX_BYTES];
    memcpy(bad, blob, len);
    bad[0] = static_cast<uint8_t>(GRANT_BLOB_VERSION + 1);
    count = 99;
    TEST_ASSERT_FALSE(deserializeGrants(bad, len, back, GRANT_MAX_ENTRIES, &count));
    TEST_ASSERT_EQUAL_size_t(0, count);

    // Not a whole number of entries
    count = 99;
    TEST_ASSERT_FALSE(deserializeGrants(blob, len - 1, back, GRANT_MAX_ENTRIES, &count));
    TEST_ASSERT_EQUAL_size_t(0, count);

    // Public IP in the third entry (IPv4 is the first field of an entry)
    memcpy(bad, blob, len);
    bad[1 + 2 * GRANT_ENTRY_BYTES] = 8;
    count = 99;
    TEST_ASSERT_FALSE(deserializeGrants(bad, len, back, GRANT_MAX_ENTRIES, &count));
    TEST_ASSERT_EQUAL_size_t(0, count);

    // Unknown module id (after ip 4 B and port 2 B)
    memcpy(bad, blob, len);
    bad[1 + 4 + 2] = 99;
    count = 99;
    TEST_ASSERT_FALSE(deserializeGrants(bad, len, back, GRANT_MAX_ENTRIES, &count));
    TEST_ASSERT_EQUAL_size_t(0, count);

    // Fewer output slots than entries
    count = 99;
    TEST_ASSERT_FALSE(deserializeGrants(blob, len, back, 7, &count));
    TEST_ASSERT_EQUAL_size_t(0, count);
}

// ============================================================================
// Classification
// ============================================================================

void test_classify_http_get(void) {
    PolicyRequest r = httpReq("GET", "/status");
    TEST_ASSERT_TRUE(classify(r) == Verdict::READ);
    // access: "read" never lowers, and is harmless on a read
    r = httpReq("GET", "/status", Access::READ);
    TEST_ASSERT_TRUE(classify(r) == Verdict::READ);
    // GET with a body is write
    r = httpReq("GET", "/rpc", Access::NONE, true);
    TEST_ASSERT_TRUE(classify(r) == Verdict::WRITE);
    r = httpReq("GET", "/rpc", Access::READ, true);
    TEST_ASSERT_TRUE(classify(r) == Verdict::WRITE);
    // GET raised to write
    r = httpReq("GET", "/rpc/Switch.Set?id=0&on=false", Access::WRITE);
    TEST_ASSERT_TRUE(classify(r) == Verdict::WRITE);
    // A GET can reach https too
    r = httpReq("GET", "/", Access::NONE, false, 443, Module::HTTPS);
    TEST_ASSERT_TRUE(classify(r) == Verdict::READ);
}

// Without a caller declaration a non-GET is a write, whatever access says.
void test_classify_http_post_is_write(void) {
    PolicyRequest r = httpReq("POST", "/cgi-bin/datachart.cgi");
    TEST_ASSERT_TRUE(classify(r) == Verdict::WRITE);
    r = httpReq("POST", "/cgi-bin/datachart.cgi", Access::READ);
    TEST_ASSERT_TRUE(classify(r) == Verdict::WRITE);
    const char *methods[] = {"DELETE", "PUT", "PATCH"};
    for (const char *m : methods) TEST_ASSERT_TRUE_MESSAGE(classify(httpReq(m, "/x")) == Verdict::WRITE, m);
}

// A caller-declared read (collector job steps) classes the literal request read
// without any grant lookup, except where the module rules say write.
void test_classify_declared_read(void) {
    PolicyRequest r = httpReq("POST", "/cgi-bin/datachart.cgi", Access::NONE, true);
    r.declaredRead = true;
    TEST_ASSERT_TRUE(classify(r) == Verdict::READ);
    r = httpReq("DELETE", "/x", Access::NONE, false, 443, Module::HTTPS);
    r.declaredRead = true;
    TEST_ASSERT_TRUE(classify(r) == Verdict::READ);
    // access: "write" still raises it
    r = httpReq("POST", "/cgi-bin/datachart.cgi", Access::WRITE);
    r.declaredRead = true;
    TEST_ASSERT_TRUE(classify(r) == Verdict::WRITE);
    // A GET with a body stays a write
    r = httpReq("GET", "/rpc", Access::NONE, true);
    r.declaredRead = true;
    TEST_ASSERT_TRUE(classify(r) == Verdict::WRITE);
    // tcp/udp payloads
    r = rawReq(Module::TCP, 4000, 12);
    r.declaredRead = true;
    TEST_ASSERT_TRUE(classify(r) == Verdict::READ);
    r = rawReq(Module::UDP, 47808, 17);
    r.declaredRead = true;
    TEST_ASSERT_TRUE(classify(r) == Verdict::READ);
    // Modbus classes by function code
    const uint16_t one[] = {215};
    r = modbusReq(6, "u1/hr100", one, 1);
    r.declaredRead = true;
    TEST_ASSERT_TRUE(classify(r) == Verdict::WRITE);
}

// Paths match as plain strings before '?': no normalization of dot segments,
// "//" or percent-encoding.
void test_match_plain_prefix(void) {
    GrantEntry prefix = entry("192.168.2.40", 80, "http", nullptr, nullptr, {"/rpc/Switch.*"});
    GrantEntry exact = entry("192.168.2.40", 80, "http", nullptr, nullptr, {"/a/../b"});
    int idx;
    TEST_ASSERT_TRUE(matchWriteGrant(httpReq("POST", "/rpc/Switch./../Sys.Reboot"), &prefix, 1, &idx) == GrantMatch::ALLOWED);
    TEST_ASSERT_TRUE(matchWriteGrant(httpReq("POST", "/rpc/Switch.%2e%2e?x=/"), &prefix, 1, &idx) == GrantMatch::ALLOWED);
    TEST_ASSERT_TRUE(matchWriteGrant(httpReq("POST", "/rpc//Switch.Set"), &prefix, 1, &idx) == GrantMatch::NOT_ALLOWED);
    TEST_ASSERT_TRUE(matchWriteGrant(httpReq("POST", "/a/../b?q=1"), &exact, 1, &idx) == GrantMatch::ALLOWED);
    TEST_ASSERT_TRUE(matchWriteGrant(httpReq("POST", "/b"), &exact, 1, &idx) == GrantMatch::NOT_ALLOWED);
}

void test_classify_modbus(void) {
    const uint16_t one[] = {215};
    TEST_ASSERT_TRUE(classify(modbusReq(1, "u1/co0", nullptr, 0)) == Verdict::READ);
    TEST_ASSERT_TRUE(classify(modbusReq(2, "u1/di0", nullptr, 0)) == Verdict::READ);
    TEST_ASSERT_TRUE(classify(modbusReq(3, "u3/hr3000", nullptr, 0)) == Verdict::READ);
    TEST_ASSERT_TRUE(classify(modbusReq(4, "u1/ir10", nullptr, 0)) == Verdict::READ);
    TEST_ASSERT_TRUE(classify(modbusReq(3, "u3/hr3000", nullptr, 0, Access::READ)) == Verdict::READ);
    TEST_ASSERT_TRUE(classify(modbusReq(5, "u1/co0", one, 1)) == Verdict::WRITE);
    TEST_ASSERT_TRUE(classify(modbusReq(6, "u1/hr100", one, 1)) == Verdict::WRITE);
    TEST_ASSERT_TRUE(classify(modbusReq(15, "u1/co0", one, 1)) == Verdict::WRITE);
    TEST_ASSERT_TRUE(classify(modbusReq(16, "u1/hr100", one, 1, Access::WRITE)) == Verdict::WRITE);
    // Contradictions both ways
    TEST_ASSERT_TRUE(classify(modbusReq(6, "u1/hr100", one, 1, Access::READ)) == Verdict::BAD_ARGS);
    TEST_ASSERT_TRUE(classify(modbusReq(3, "u1/hr100", nullptr, 0, Access::WRITE)) == Verdict::BAD_ARGS);
}

void test_classify_raw(void) {
    // tcp with an empty payload is a banner read
    TEST_ASSERT_TRUE(classify(rawReq(Module::TCP, 4000, 0)) == Verdict::READ);
    TEST_ASSERT_TRUE(classify(rawReq(Module::TCP, 4000, 0, Access::WRITE)) == Verdict::WRITE);
    // tcp with a payload is a write
    TEST_ASSERT_TRUE(classify(rawReq(Module::TCP, 4000, 12)) == Verdict::WRITE);
    TEST_ASSERT_TRUE(classify(rawReq(Module::TCP, 4000, 12, Access::READ)) == Verdict::WRITE);
    // every udp send is a write
    TEST_ASSERT_TRUE(classify(rawReq(Module::UDP, 47808, 17)) == Verdict::WRITE);
    TEST_ASSERT_TRUE(classify(rawReq(Module::UDP, 47808, 17, Access::READ)) == Verdict::WRITE);
}

// ============================================================================
// Write grant matching
// ============================================================================

void test_match_modbus_range(void) {
    GrantEntry g = entry("192.168.2.50", 502, "modbus_tcp", nullptr, nullptr, {"u1/hr100:2=0..400"});
    int idx = 7;
    const uint16_t inside[] = {215, 300};
    TEST_ASSERT_TRUE(matchWriteGrant(modbusReq(16, "u1/hr100", inside, 2), &g, 1, &idx) == GrantMatch::ALLOWED);
    TEST_ASSERT_EQUAL_INT(0, idx);
    const uint16_t bounds[] = {0, 400};
    TEST_ASSERT_TRUE(matchWriteGrant(modbusReq(16, "u1/hr100", bounds, 2), &g, 1, &idx) == GrantMatch::ALLOWED);
    const uint16_t one[] = {400};
    TEST_ASSERT_TRUE(matchWriteGrant(modbusReq(6, "u1/hr101", one, 1), &g, 1, &idx) == GrantMatch::ALLOWED);
    // Crosses the end of the range
    TEST_ASSERT_TRUE(matchWriteGrant(modbusReq(16, "u1/hr101", inside, 2), &g, 1, &idx) == GrantMatch::NOT_ALLOWED);
    TEST_ASSERT_EQUAL_INT(-1, idx);
    TEST_ASSERT_TRUE(matchWriteGrant(modbusReq(6, "u1/hr99", one, 1), &g, 1, &idx) == GrantMatch::NOT_ALLOWED);
    TEST_ASSERT_TRUE(matchWriteGrant(modbusReq(6, "u1/hr102", one, 1), &g, 1, &idx) == GrantMatch::NOT_ALLOWED);
    // Value outside bounds
    const uint16_t high[] = {500};
    TEST_ASSERT_TRUE(matchWriteGrant(modbusReq(6, "u1/hr100", high, 1), &g, 1, &idx) == GrantMatch::OUT_OF_RANGE);
    const uint16_t mixed[] = {215, 401};
    TEST_ASSERT_TRUE(matchWriteGrant(modbusReq(16, "u1/hr100", mixed, 2), &g, 1, &idx) == GrantMatch::OUT_OF_RANGE);
    // Another unit, port or table
    TEST_ASSERT_TRUE(matchWriteGrant(modbusReq(6, "u2/hr100", one, 1), &g, 1, &idx) == GrantMatch::NOT_ALLOWED);
    TEST_ASSERT_TRUE(matchWriteGrant(modbusReq(6, "u1/hr100", one, 1, Access::NONE, 503), &g, 1, &idx) ==
                     GrantMatch::NOT_ALLOWED);
    const uint16_t coil[] = {1};
    TEST_ASSERT_TRUE(matchWriteGrant(modbusReq(5, "u1/co100", coil, 1), &g, 1, &idx) == GrantMatch::NOT_ALLOWED);
    // No grants
    TEST_ASSERT_TRUE(matchWriteGrant(modbusReq(6, "u1/hr100", one, 1), nullptr, 0, &idx) == GrantMatch::NOT_ALLOWED);
}

void test_match_modbus_unbounded_and_coils(void) {
    GrantEntry list[2] = {entry("192.168.2.50", 502, "modbus_tcp", nullptr, nullptr, {"u1/co0:4"}),
                          entry("192.168.2.50", 502, "modbus_tcp", nullptr, nullptr, {"u1/hr0:10"})};
    int idx;
    const uint16_t on[] = {1, 0, 1};
    TEST_ASSERT_TRUE(matchWriteGrant(modbusReq(15, "u1/co1", on, 3), list, 2, &idx) == GrantMatch::ALLOWED);
    TEST_ASSERT_EQUAL_INT(0, idx);
    TEST_ASSERT_TRUE(matchWriteGrant(modbusReq(15, "u1/co2", on, 3), list, 2, &idx) == GrantMatch::NOT_ALLOWED);
    // Unbounded register range admits any raw value
    const uint16_t big[] = {65535};
    TEST_ASSERT_TRUE(matchWriteGrant(modbusReq(6, "u1/hr9", big, 1), list, 2, &idx) == GrantMatch::ALLOWED);
    TEST_ASSERT_EQUAL_INT(1, idx);
    // Coils are always 0-1, whatever bounds the entry states
    const uint16_t two[] = {2};
    TEST_ASSERT_TRUE(matchWriteGrant(modbusReq(5, "u1/co0", two, 1), list, 2, &idx) == GrantMatch::OUT_OF_RANGE);
    // Every written address must fall inside ONE range: two adjacent ranges do not join
    GrantEntry split = entry("192.168.2.50", 502, "modbus_tcp", nullptr, nullptr, {"u1/hr100:2", "u1/hr102:2"});
    const uint16_t pair[] = {1, 2};
    TEST_ASSERT_TRUE(matchWriteGrant(modbusReq(16, "u1/hr101", pair, 2), &split, 1, &idx) == GrantMatch::NOT_ALLOWED);
    TEST_ASSERT_TRUE(matchWriteGrant(modbusReq(16, "u1/hr102", pair, 2), &split, 1, &idx) == GrantMatch::ALLOWED);
    // Coil bounds above 1 are refused, not clamped, so the stored text is what is enforced
    const char *coilAllow[] = {"u1/co0:4=0..2"};
    GrantInput coilInput = {"192.168.2.50", 502, "modbus_tcp", nullptr, nullptr, coilAllow, 1};
    GrantEntry refused;
    TEST_ASSERT_NOT_NULL(validateGrant(coilInput, &refused));
}

void test_match_http_paths(void) {
    GrantEntry prefix = entry("192.168.2.40", 80, "http", nullptr, nullptr, {"/rpc/Switch.*"});
    int idx;
    TEST_ASSERT_TRUE(matchWriteGrant(httpReq("POST", "/rpc/Switch.Set?id=0&on=true"), &prefix, 1, &idx) ==
                     GrantMatch::ALLOWED);
    TEST_ASSERT_TRUE(matchWriteGrant(httpReq("POST", "/rpc/Switch."), &prefix, 1, &idx) == GrantMatch::ALLOWED);
    TEST_ASSERT_TRUE(matchWriteGrant(httpReq("POST", "/rpc/Sys.Reboot"), &prefix, 1, &idx) == GrantMatch::NOT_ALLOWED);
    TEST_ASSERT_TRUE(matchWriteGrant(httpReq("POST", "/rpc/Switch"), &prefix, 1, &idx) == GrantMatch::NOT_ALLOWED);
    TEST_ASSERT_TRUE(matchWriteGrant(httpReq("GET", "/rpc/Switch.Set", Access::WRITE), &prefix, 1, &idx) ==
                     GrantMatch::ALLOWED);
    // Another port or module
    TEST_ASSERT_TRUE(matchWriteGrant(httpReq("POST", "/rpc/Switch.Set", Access::NONE, false, 8080), &prefix, 1, &idx) ==
                     GrantMatch::NOT_ALLOWED);
    TEST_ASSERT_TRUE(matchWriteGrant(httpReq("POST", "/rpc/Switch.Set", Access::NONE, false, 80, Module::HTTPS), &prefix,
                                     1, &idx) == GrantMatch::NOT_ALLOWED);

    GrantEntry exact = entry("192.168.2.40", 80, "http", nullptr, nullptr, {"/rpc/Switch.Set"});
    TEST_ASSERT_TRUE(matchWriteGrant(httpReq("POST", "/rpc/Switch.Set"), &exact, 1, &idx) == GrantMatch::ALLOWED);
    TEST_ASSERT_TRUE(matchWriteGrant(httpReq("POST", "/rpc/Switch.Set?x=1"), &exact, 1, &idx) == GrantMatch::ALLOWED);
    TEST_ASSERT_TRUE(matchWriteGrant(httpReq("POST", "/rpc/Switch.SetX"), &exact, 1, &idx) == GrantMatch::NOT_ALLOWED);
    TEST_ASSERT_TRUE(matchWriteGrant(httpReq("POST", "/rpc/Switch.Se"), &exact, 1, &idx) == GrantMatch::NOT_ALLOWED);

    GrantEntry all = entry("192.168.2.40", 80, "http", nullptr, nullptr, {"*"});
    TEST_ASSERT_TRUE(matchWriteGrant(httpReq("DELETE", "/anything/at/all"), &all, 1, &idx) == GrantMatch::ALLOWED);

}

void test_match_raw_wildcard(void) {
    GrantEntry all = entry("192.168.2.60", 4210, "udp", nullptr, nullptr, {"*"});
    int idx;
    TEST_ASSERT_TRUE(matchWriteGrant(rawReq(Module::UDP, 4210, 12), &all, 1, &idx) == GrantMatch::ALLOWED);
    TEST_ASSERT_TRUE(matchWriteGrant(rawReq(Module::UDP, 4211, 12), &all, 1, &idx) == GrantMatch::NOT_ALLOWED);
    TEST_ASSERT_TRUE(matchWriteGrant(rawReq(Module::TCP, 4210, 12), &all, 1, &idx) == GrantMatch::NOT_ALLOWED);
}

// ============================================================================
// MAC binding and digests
// ============================================================================

void test_on_link(void) {
    const uint32_t self = hostIp(192, 168, 2, 10);
    const uint32_t mask24 = hostIp(255, 255, 255, 0);
    TEST_ASSERT_TRUE(isOnLink(hostIp(192, 168, 2, 50), self, mask24));
    TEST_ASSERT_FALSE(isOnLink(hostIp(192, 168, 3, 50), self, mask24));
    TEST_ASSERT_FALSE(isOnLink(hostIp(10, 20, 0, 5), self, mask24));
    TEST_ASSERT_TRUE(isOnLink(hostIp(192, 168, 3, 50), self, hostIp(255, 255, 252, 0)));
    TEST_ASSERT_FALSE(isOnLink(hostIp(192, 168, 2, 200), self, hostIp(255, 255, 255, 128)));
}

static void assertMac(MacDecision d, MacAction action, const char *code, const char *detail) {
    TEST_ASSERT_TRUE(d.action == action);
    if (code == nullptr) TEST_ASSERT_NULL(d.reasonCode);
    else TEST_ASSERT_EQUAL_STRING(code, d.reasonCode);
    if (detail == nullptr) TEST_ASSERT_NULL(d.reasonDetail);
    else TEST_ASSERT_EQUAL_STRING(detail, d.reasonDetail);
}

// macDecisionFor(hasMac, onLink, writeLike, sensitive)
void test_mac_decisions(void) {
    // A plain read needs no MAC, on-link or routed
    assertMac(macDecisionFor(false, true, false, false), MacAction::NONE, nullptr, nullptr);
    assertMac(macDecisionFor(false, false, false, false), MacAction::NONE, nullptr, nullptr);
    // Writes and declared non-GET/payload reads need it on-link
    assertMac(macDecisionFor(false, true, true, false), MacAction::REJECT, "WRITE_NOT_ALLOWED", "MAC_REQUIRED");
    assertMac(macDecisionFor(false, true, true, true), MacAction::REJECT, "WRITE_NOT_ALLOWED", "MAC_REQUIRED");
    // A secret alone needs it on-link too
    assertMac(macDecisionFor(false, true, false, true), MacAction::REJECT, "SECRET_TARGET_MISMATCH", "MAC_REQUIRED");
    // Routed targets stay IP-only
    assertMac(macDecisionFor(false, false, true, true), MacAction::NONE, nullptr, nullptr);
    // A MAC is compared whenever present on-link
    assertMac(macDecisionFor(true, true, true, false), MacAction::COMPARE, "WRITE_NOT_ALLOWED", "TARGET_MAC_CHANGED");
    assertMac(macDecisionFor(true, true, false, true), MacAction::COMPARE, "SECRET_TARGET_MISMATCH", "TARGET_MAC_CHANGED");
    assertMac(macDecisionFor(true, true, false, false), MacAction::COMPARE, "WRITE_NOT_ALLOWED", "TARGET_MAC_CHANGED");
    // and refused off-link
    assertMac(macDecisionFor(true, false, true, false), MacAction::REJECT, "WRITE_NOT_ALLOWED", "TARGET_MAC_CHANGED");
    assertMac(macDecisionFor(true, false, false, true), MacAction::REJECT, "SECRET_TARGET_MISMATCH", "TARGET_MAC_CHANGED");
}

void test_hex_digest(void) {
    uint8_t d[DIGEST_BYTES], back[DIGEST_BYTES];
    fakeDigest(5, d);
    char hex[65];
    toHex(d, hex);
    TEST_ASSERT_TRUE(parseHexDigest(hex, back));
    TEST_ASSERT_EQUAL_MEMORY(d, back, DIGEST_BYTES);
    char out[65];
    formatHexDigest(d, out, sizeof(out));
    TEST_ASSERT_EQUAL_STRING(hex, out);

    char bad[70];
    memcpy(bad, hex, 65);
    bad[63] = '\0'; // 63 hex
    TEST_ASSERT_FALSE(parseHexDigest(bad, back));
    memcpy(bad, hex, 64);
    bad[64] = 'a';
    bad[65] = '\0'; // 65 hex
    TEST_ASSERT_FALSE(parseHexDigest(bad, back));
    memcpy(bad, hex, 65);
    bad[10] = 'A';
    TEST_ASSERT_FALSE(parseHexDigest(bad, back));
    bad[10] = 'g';
    TEST_ASSERT_FALSE(parseHexDigest(bad, back));
    bad[10] = ' ';
    TEST_ASSERT_FALSE(parseHexDigest(bad, back));
    TEST_ASSERT_FALSE(parseHexDigest("", back));
    TEST_ASSERT_FALSE(parseHexDigest(nullptr, back));
}

void test_digest_equals(void) {
    uint8_t a[DIGEST_BYTES], b[DIGEST_BYTES];
    fakeDigest(6, a);
    memcpy(b, a, DIGEST_BYTES);
    TEST_ASSERT_TRUE(digestEquals(a, b));
    b[0] ^= 1;
    TEST_ASSERT_FALSE(digestEquals(a, b));
    b[0] ^= 1;
    b[31] ^= 0x40;
    TEST_ASSERT_FALSE(digestEquals(a, b));
}

// A wildcard flag set on a stored path entry must not widen it.
void test_wildcard_flag_never_widens(void) {
    GrantEntry path = entry("192.168.2.40", 80, "http", nullptr, nullptr, {"/rpc/Switch.Set"});
    uint8_t blob[GRANT_BLOB_MAX_BYTES];
    size_t length = serializeGrants(&path, 1, blob, sizeof(blob));
    TEST_ASSERT_EQUAL(1 + GRANT_ENTRY_BYTES, length);
    blob[1 + 7] = 1; // set the wildcard flag on a path entry
    GrantEntry out[GRANT_MAX_ENTRIES];
    size_t count = 9;
    TEST_ASSERT_FALSE(deserializeGrants(blob, length, out, GRANT_MAX_ENTRIES, &count));
    TEST_ASSERT_EQUAL(0, count);
}

void run_gateway_policy_tests(void) {
    RUN_TEST(test_wildcard_flag_never_widens);
    RUN_TEST(test_parse_new_ops);
    RUN_TEST(test_parse_module);
    RUN_TEST(test_modbus_address_round_trip);
    RUN_TEST(test_modbus_address_malformed);
    RUN_TEST(test_modbus_format_small_cap);
    RUN_TEST(test_modbus_function_codes);
    RUN_TEST(test_modbus_table_for_function);
    RUN_TEST(test_modbus_range_fits);
    RUN_TEST(test_http_address_drops_query);
    RUN_TEST(test_grant_valid_entries);
    RUN_TEST(test_grant_invalid_entries);
    RUN_TEST(test_grant_48_byte_boundary);
    RUN_TEST(test_parse_and_format_mac);
    RUN_TEST(test_grant_blob_round_trip);
    RUN_TEST(test_grant_blob_corruption_refused);
    RUN_TEST(test_classify_http_get);
    RUN_TEST(test_classify_http_post_is_write);
    RUN_TEST(test_classify_declared_read);
    RUN_TEST(test_match_plain_prefix);
    RUN_TEST(test_classify_modbus);
    RUN_TEST(test_classify_raw);
    RUN_TEST(test_match_modbus_range);
    RUN_TEST(test_match_modbus_unbounded_and_coils);
    RUN_TEST(test_match_http_paths);
    RUN_TEST(test_match_raw_wildcard);
    RUN_TEST(test_on_link);
    RUN_TEST(test_mac_decisions);
    RUN_TEST(test_hex_digest);
    RUN_TEST(test_digest_equals);
}
