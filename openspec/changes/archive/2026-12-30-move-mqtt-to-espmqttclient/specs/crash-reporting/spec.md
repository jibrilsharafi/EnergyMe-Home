## MODIFIED Requirements

### Requirement: One crash is published as one MQTT message
The system SHALL publish each archived crash record to the crash topic as a single message containing `crashId`, `timestamp`, `unixTime`, `firmwareVersion`, a `crashInfo` object carrying the frozen metadata, and the base64 encoding of the gzipped dump in `coreDump` with `coreDumpEncoding` set to `"gzip+base64"`, alongside `coreDumpRawSize` and `coreDumpCompressedSize`. The published fields SHALL be the stored metadata document verbatim plus the dump, so a record's representation over MQTT and over the local HTTP API cannot diverge. `timestamp` is when the record was archived; `unixTime` is when it was published. The system SHALL NOT emit `messageType`, `chunkIndex`, `totalChunks` or any multi-message sequence. The system SHALL publish it at QoS 1 and delete an archived record only once the broker has confirmed it, and SHALL publish at most one record per publish cycle.

The crash publish request SHALL be re-armed on an interval while records remain, in the same way as the other periodic publishers, rather than only from the success path of a previous publish. A transient failure SHALL therefore cost one interval; it SHALL NOT stop crash publishing until the device reboots. After `CRASH_PUBLISH_MAX_FAILURES` consecutive publishes that the broker did not confirm, the system SHALL log a warning and wait for the next boot, so a record the broker refuses by closing the connection cannot keep dropping the session.

#### Scenario: Successful publish
- **WHEN** an archived crash record is published successfully
- **THEN** exactly one message is sent on the crash topic and both files for that record are deleted

#### Scenario: Failed publish
- **WHEN** the publish fails for any reason
- **THEN** the record's files remain on disk and the publish is retried on a later cycle

#### Scenario: Several records queued
- **WHEN** more than one archived record exists at publish time
- **THEN** the oldest is published, and the remainder follow on subsequent cycles

#### Scenario: Transient failure does not stall the queue
- **WHEN** a publish fails and the device stays up without rebooting
- **THEN** the crash publish is re-armed once the interval elapses and the same record is retried

### Requirement: Publish payload size is guarded
The system SHALL verify, before publishing, that the base64-encoded dump plus the surrounding JSON fits within `65535 - topicLength - 2` bytes, and SHALL abort the publish with an error log while retaining the record if it does not. This bound comes from the 64 KiB coredump partition: a dump that does not fit it did not compress. It is narrower than AWS IoT Core's 128 kB publish limit.

A record rejected by this guard can never become publishable, so the system SHALL step over it and attempt the next-oldest record rather than retrying it. Retrying it would leave it permanently at the head of the queue, and no later crash would ever reach the cloud. The number of records stepped over in one cycle SHALL be bounded.

#### Scenario: Oversized payload
- **WHEN** a record's encoded payload would exceed the publishable size
- **THEN** no publish is attempted for it, an error is logged, and the record is retained on disk

#### Scenario: Oversized record does not block the queue
- **WHEN** the oldest archived record cannot fit one publish and a newer record can
- **THEN** the newer record is published, and the oversized one stays on disk for retrieval over the local HTTP API

#### Scenario: Typical compressed payload
- **WHEN** a record whose dump compresses to roughly 12 kB is published
- **THEN** the size check passes and the message is sent
