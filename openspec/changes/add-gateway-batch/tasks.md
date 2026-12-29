## 1. Firmware

- [x] 1.1 Op name, allowed step ops and result keys in `lib/gateway_logic`, with unit tests
- [x] 1.2 `batch` in the gateway task

## 2. Verification (dev, Home and Home Pro v1.0)

- [x] 2.1 Native tests green, `esp32s3-dev` and `esp32s3-dev-pro` build
  - 2026-12-29: native 1224/1224, both dev builds green.
- [x] 2.2 Golden replay of the existing ops unchanged
  - Captured on both meters with development before the change: 42/43 identical, the one difference is the `UNKNOWN_OP` text listing `batch`.
- [x] 2.3 Batch end to end through dev IoT Commands
  - 23/23 on each meter: reads, write and read-back, HTTP, UDP and ping in one batch, stop and continue on error, ungranted write, public and own address, oversized results, eight 125-register blocks, malformed batches refused before any step, 30 s window, `GATEWAY_BUSY` during a batch, switch off half way, non-ASCII path in a refusal. Two pinned HTTPS steps also pass. A restart during the first of eight steps let none of the other seven run.
- [x] 2.4 Gateway stack and internal heap floor
  - `gateway_task` floor 2568 B (Home) and 2572 B (Pro) free after all of the above; internal heap floor 44.4 KB (Home) and 21.6 KB (Pro, 20.8 KB before the change).
