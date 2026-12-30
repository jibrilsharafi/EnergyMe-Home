## 1. Cloud client (#361)

- [x] 1.1 `lib/reliable_mqtt` with tests against a fake broker
- [x] 1.2 Telemetry at QoS 1, removal of the ping probe
- [x] 1.3 The OTA task and the MQTT task no longer use the client at the same time without a lock

## 2. Local broker client (#362)

- [x] 2.1 `CustomMqtt` on `lib/reliable_mqtt`, still at QoS 0
- [x] 2.2 Fix: over plain TCP, one write that timed out made every later publish of the session count as failed

## 3. Tests of the cloud client (2026-12-29)

- [x] 3.1 Bench test (cloud restart, boot, crashes, mains voltage, cloud logs), both meters: passed
- [x] 3.2 Cable unplugged for 75 s, Home Pro: reconnects, the minute without cloud is replayed, no publish error
- [x] 3.3 Connection dropped on purpose with a message in flight, about 130 times in 12 minutes, bench-only build, Home Pro: no power point and no energy minute missing in the cloud
- [x] 3.4 Connect slowed down to 12 s, with the cloud services switched off and on meanwhile, bench-only build, Home Pro: always recovers
- [x] 3.5 Cloud services switched off and on, also in quick succession, Home: recovers
- [x] 3.6 Complete OTA download from S3 (3 MB) with a wrong signature, Home Pro: refused, MQTT stays connected, heap back to where it was
- [x] 3.7 Free heap before and after: see "Cost" in `design.md`

## 4. Tests of the local broker client (2026-12-29 and 2026-12-30)

- [x] 4.1 Both meters connect and publish valid JSON, no errors
- [x] 4.2 Cable unplugged for 70 s with cloud and local broker both active, Home Pro: both reconnect, the minute without cloud is replayed
- [x] 4.3 Broker that never answers, then the integration switched off during the connect, Home: the task ends on its own and the status stays right
- [x] 4.4 Wrong and right credentials, Home Pro: the wrong ones reported as such, the right ones accepted
- [x] 4.5 Broker that stops reading for 60 s, Home Pro: one publish counted as failed, then the same session goes on and counts correctly
- [x] 4.6 Broker frozen, killed and started again, host that does not answer, Home Pro (before the review fixes): recovers without errors
- [x] 4.7 A publish every 2 s for 15 minutes, Home Pro (before the review fixes): 511 messages, no errors
- [x] 4.8 A real Mosquitto with password, restart of the broker, session taken over by another client with the same id, broker given by name: all recovered
- [x] 4.9 Bench test on both meters: passed

## 5. Tests of both together

- [x] 5.1 One night on both meters, more than 8 hours: no errors, nothing missing in the cloud
- [x] 5.2 Update that installs after a clean boot, Home Pro: installed. With fragmented memory it did not start: not caused by this change, fixed in #365
- [x] 5.3 1240 unit tests on the host, `lib/reliable_mqtt` also with the address, undefined behaviour and thread sanitizers
- [ ] 5.4 Several days of continuous running: not tested

## 6. Review

- [x] 6.1 Reviews of both pull requests, one adversarial and one for simplification, findings triaged
