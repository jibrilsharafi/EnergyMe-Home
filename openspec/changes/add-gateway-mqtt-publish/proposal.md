## Why

Many LAN devices (Tasmota, Shelly in MQTT mode, Zigbee2MQTT) take commands from a broker on the same LAN. The gateway can reach such a broker only through `tcp_request`, which cannot wait for the broker's answer between the connect and the publish, and whose grant covers the whole endpoint instead of the topics (issue #275).

## What Changes

- New `gateway` op `mqtt_publish`: one MQTT 3.1.1 publish to a LAN broker (connect, publish, disconnect), at QoS 1 by default so the broker's acknowledgement confirms it. It can run as a `batch` step.
- New executor module `mqtt`, always classed write. Its grants list topics, exact or as a prefix.
- `${secret:...}` expands in the broker `username` and `password`, bound to the broker as for HTTP.

Not in this change: subscribing, MQTT over TLS, QoS 2, and use from collector jobs (refused, since a publish reads nothing). The meter's own MQTT integration is untouched.

## Capabilities

### New Capabilities
None.

### Modified Capabilities
- `lan-gateway`: one new op.
- `gateway-modules`: one new module with its classification and grants.
- `gateway-secrets`: secrets also expand into MQTT credentials.

## Dependencies

- Builds on add-gateway-modules, add-gateway-secrets and add-gateway-batch. Archive after them.

## Impact

- Firmware: `source/lib/gateway_logic` (framing, grants), `source/src/gateway_executor.cpp`, `gateway_modules.cpp`, `gateway.cpp`, `source/lib/secrets_logic`, `source/lib/collector_logic` (refuses the module), `source/resources/swagger.yaml`.
- Older firmware refuses a stored grant list holding an `mqtt` entry and falls back to no grants, so a downgrade loses every write grant, not only the MQTT ones, until the list is set again without them.
- Credentials and payload cross the LAN in clear, as with plain HTTP.
- Cloud: no infra change.
