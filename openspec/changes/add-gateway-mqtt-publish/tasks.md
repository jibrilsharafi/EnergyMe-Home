## 1. Firmware

- [x] 1.1 MQTT framing, topic rules, module and topic grants in `lib/gateway_logic`, with unit tests
- [x] 1.2 `mqtt` executor module and `mqtt_publish` op
- [x] 1.3 Secrets in the broker credentials; collector jobs refuse the module
- [x] 1.4 Reason descriptions in printable ASCII

## 2. Verification (dev, Home and Home Pro v1.0)

- [x] 2.1 Native tests green, `esp32s3-dev` and `esp32s3-dev-pro` build
  - 2026-12-29: native 1231/1231, both dev builds green.
- [x] 2.2 Golden replay of the existing ops unchanged
  - 42/43 identical on both meters to development before `batch`; the one difference is the `UNKNOWN_OP` text listing the new ops.
- [x] 2.3 `mqtt_publish` end to end through dev IoT Commands against a real mosquitto 2.1.4
  - 70/70 on each meter, checked by a subscriber: QoS 0 and 1, retain and clearing it, 4096 binary bytes, wrong or no login, ungranted topic and port, missing and wrong MAC, malformed args, ten misbehaving brokers (silent, early close, HTTP server, half reply, trickled, no or wrong acknowledgement, flood), password from a secret, secret toward another port, inside a batch.
  - An invisible character in a refused topic first left the command unanswered on both meters; fixed by 1.4.
- [x] 2.4 Batch checks repeated: 23/23 on each meter
- [x] 2.5 Gateway stack and internal heap floor
  - `gateway_task` floor 2508 B (Home) and 2336 B (Pro) free; internal heap floor 44.5 KB (Home) and 21.5 KB (Pro), as before the change.
