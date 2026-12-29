## Why

A gateway command runs one primitive, and every command costs a full cloud round trip (start the execution, wait for the device, poll the result). Work that is a fixed sequence, such as reading several Modbus blocks, or writing and then reading back over HTTP, pays that cost at every step and leaves gaps in which another command can slip in (issue #275).

## What Changes

- New `gateway` op `batch`: 1-8 primitives in one command, run in order in the gateway task, with an optional pause before each step.
- By default the batch stops at the first step that does not succeed; `stop_on_error: false` runs them all.
- Every step result is returned under its own prefix (`s0_`, `s1_`, ...) with the attributes the primitive uses on its own.

Not in this change: passing a value from one step to the next (the LAN collector's captures cover the scheduled case), BLE and publishing to a LAN MQTT broker (still open on #275).

## Capabilities

### New Capabilities
None.

### Modified Capabilities
- `lan-gateway`: one new op, added as a requirement beside the envelope, the way the discovery ops were.

## Dependencies

- Builds on add-gateway-modules and add-gateway-discovery. Archive after both. No MODIFIED requirement, so the deltas do not conflict.

## Impact

- Firmware: `source/src/gateway.cpp`, `source/include/gateway.h`, `source/lib/gateway_logic`, `source/src/mqtt.cpp` (UNKNOWN_OP text).
- Security: a step goes through the same target check, write grants and MAC binding as its own command, so a batch can do nothing that separate commands could not.
- LAN collector: a batch holds the gateway task for up to about 40 s, and job slots missed meanwhile are skipped, as during a `net_scan` (30 s).
- Cloud: no infra change; the `gateway` command template takes a free-string `op`. Dispatchers must set an execution timeout above the sum of the step timeouts.
