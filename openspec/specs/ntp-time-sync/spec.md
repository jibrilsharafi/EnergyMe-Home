# ntp-time-sync Specification

## Purpose
TBD - created by archiving change configurable-ntp-server. Update Purpose after archive.
## Requirements
### Requirement: Gateway is tried first for NTP sync
Every sync round (at boot, hourly, and on an interface change) SHALL ask the device's current default gateway first, with its IP read fresh from the active network interface at the time of the request rather than cached. Sources SHALL be asked one at a time, so that every answer is attributed to the source that gave it.

#### Scenario: Router answers NTP on its gateway address
- **WHEN** the device's default gateway responds to NTP requests
- **THEN** the device synchronises its clock against the gateway, without any manual configuration

#### Scenario: Gateway changes between sync attempts
- **WHEN** the device's gateway IP changes (DHCP lease renewal, static IP reconfiguration, or reconnecting to a different network) between one sync attempt and the next
- **THEN** the next round uses the new gateway IP, with no stale state left over from the previous network

### Requirement: Public defaults remain as fallback
A round SHALL go on to two public NTP servers - `pool.ntp.org` (hostname), then a Cloudflare NTP IP address (DNS-independent) - when a source does not answer within 10 seconds, when its answer is rejected, or when the clock is not verified yet (see Clock verification). The round SHALL end as soon as an answer agrees with a verified clock, or when every source was asked once.

#### Scenario: Gateway does not run NTP, internet is reachable
- **WHEN** the gateway does not respond to NTP requests but the device has normal internet access
- **THEN** the device synchronises its clock against one of the two public fallback servers

#### Scenario: Unconfigured/never-changed device keeps working
- **WHEN** a device is freshly provisioned or updated to this behavior with no other changes
- **THEN** it still successfully syncs on any network with internet access, exactly as before this change

### Requirement: Clock verification
The clock SHALL count as verified by NTP when two different NTP sources agree within 10 seconds, and as verified by the cloud when it agrees with, or was set from, the cloud time. A verification SHALL lapse 24 hours after the last agreement with a source other than the one the clock was last set from; a cloud verification is renewed only by the cloud. A clock kept across a soft reset, or set manually, SHALL NOT count as verified, nor as one of the two sources.

An NTP answer more than 10 seconds off the clock SHALL NOT step a clock verified by the cloud, and SHALL step a clock verified by NTP only when a different NTP source agrees with that answer. While the clock is not verified, any answer that passes the time floor SHALL set it, except that the gateway alone SHALL NOT step a clock that a public server set or agreed with in the last 24 hours. Every refused answer SHALL make the round ask the next source; the WARNING for refused answers is limited to one per 24 hours. A round that ends with two unverified sources in disagreement SHALL be repeated after 60 seconds, at most 5 times in a row.

#### Scenario: One wrong answer from an otherwise good source
- **WHEN** the clock is verified and one NTP answer is 34 minutes ahead
- **THEN** the clock is not stepped, and the next source is asked in the same round

#### Scenario: Gateway is wrong at a cold boot
- **WHEN** the gateway sets the clock to a wrong time and the two public servers agree on another one
- **THEN** the clock ends the round on the time of the public servers

#### Scenario: Two sources disagree and the third does not answer
- **WHEN** the clock is not verified, the gateway and `pool.ntp.org` disagree, and the Cloudflare server does not answer
- **THEN** the clock follows `pool.ntp.org`, and the round is repeated after 60 seconds until two sources agree or the retries run out

#### Scenario: Only the gateway is reachable
- **WHEN** no other time source can be reached
- **THEN** the gateway's answers set the clock, as before clock verification existed

#### Scenario: Slowly drifting gateway
- **WHEN** the gateway's clock drifts by less than 10 seconds per hour, so every answer agrees with a clock that follows it
- **THEN** the verification lapses within 24 hours, the other sources are asked, and the clock is corrected

### Requirement: Cloud clock check
While connected to AWS IoT the device SHALL compare its clock with the server time, on every connection and then hourly, using the `timestamp` of a `jobs/get` response requested with its own client token. A response that took more than 10 seconds SHALL be discarded, and an unanswered request SHALL be repeated after 10 minutes. The jobs listed in that response SHALL be ignored. A clock more than 10 seconds off SHALL be set to the cloud time.

#### Scenario: Every NTP source on the network is wrong
- **WHEN** the network redirects every NTP request to one wrong server, and the device connects to AWS IoT
- **THEN** the clock is set to the cloud time, and the following NTP answers do not step it back

#### Scenario: Pending job during a clock check
- **WHEN** a clock check response lists a queued or in-progress job
- **THEN** the device does not request or start that job because of it

### Requirement: Clock diagnostics in the info shadow
The `info` shadow SHALL report a read-only `clock` object: `source` (which source last set the clock), `verified_by` (`none`, `ntp` or `cloud`), `cloud_skew_s` (clock minus cloud time at the last check, before any correction) and `last_refused` (source, `skew_s` and `unix` time of the last refused answer). It SHALL be reported again when the verification or the skew changes, when the clock is stepped, and with the WARNING for a refused answer.

#### Scenario: Which server is wrong can be read remotely
- **WHEN** the gateway answered 34 minutes ahead and was refused
- **THEN** the `info` shadow shows `last_refused` with source `gateway` and a `skew_s` of about 2040

### Requirement: No configuration surface
NTP server selection SHALL NOT be exposed as user-configurable state anywhere - no NVS persistence, no REST endpoint, no web UI field, and no writable AWS IoT device shadow field. The only related reported state is the read-only `clock` object of the `info` shadow.

#### Scenario: No REST endpoint exists for NTP servers
- **WHEN** a client queries the device's REST API for NTP server configuration
- **THEN** no such endpoint exists; NTP server selection is not part of any configuration API

#### Scenario: No shadow delta can alter NTP behaviour
- **WHEN** an AWS IoT shadow delta is applied for any registered shadow
- **THEN** it SHALL NOT change NTP server selection, since no writable shadow field exists for it

### Requirement: Time floor
The device SHALL NOT let an NTP or cloud answer step the clock when it is more than 60 seconds earlier than the time floor, or when it carries an all-zero transmit timestamp (RFC 4330; lwIP decodes it as 2036-02-07T06:28:16Z) or a time outside the valid range (2001-09-09 to 2100-01-01; lwIP decodes answers up to 2104), whatever the floor. The floor at boot SHALL be the later of the firmware's source commit time (build floor) and the floor persisted in NVS; with neither, no floor applies. An answer that sets the clock SHALL raise the floor to the time it carries, but never above a ceiling of the boot floor plus the uptime. A raised floor SHALL be persisted by the energy save task within its save interval; while the meter has failed to start (no energy save task) it is not persisted, and the next boot starts from the last persisted floor. A manual time set SHALL only lower the floor, never raise it, and SHALL keep the ceiling at or below the time set. A factory reset SHALL clear the persisted floor.

#### Scenario: Wrong-but-plausible past answer is rejected
- **WHEN** the floor is in 2026 and an NTP server answers with a 2023 time
- **THEN** the clock is not stepped, and the next source is asked right away

#### Scenario: Zero transmit timestamp is rejected
- **WHEN** an unsynchronized server answers with an all-zero transmit timestamp
- **THEN** the clock is not stepped, even when no floor applies

#### Scenario: Answer past 2100 is rejected
- **WHEN** an NTP server answers with a time lwIP decodes past 2100-01-01
- **THEN** the clock is not stepped, even when no floor applies

#### Scenario: A consistently fast source cannot poison the floor
- **WHEN** every NTP answer is ahead of real time by the same amount, across several syncs
- **THEN** the persisted floor stays at or below real time, and after a reboot a genuine answer is accepted

#### Scenario: A single future answer heals at the next sync
- **WHEN** one NTP answer far in the future steps a clock that is not verified, and the next one is genuine
- **THEN** the genuine answer is accepted and steps the clock back

#### Scenario: Manual set undoes a wrong floor
- **WHEN** the floor is later than real time and the time is set manually to real time
- **THEN** the floor drops to the time set and genuine NTP answers are accepted again; a build floor later than real time applies again after a reboot

#### Scenario: No build floor and nothing persisted
- **WHEN** the firmware has no commit time and NVS holds no floor
- **THEN** every answer in the valid range except the zero transmit one steps the clock, as before the floor existed

