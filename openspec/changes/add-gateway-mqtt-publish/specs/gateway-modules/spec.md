## ADDED Requirements

### Requirement: MQTT module
The executor SHALL provide a module `mqtt` that publishes one message to a LAN broker. Every request SHALL be classed write whatever `access` or `declared_read` says, so it needs a write grant and, on-link, the target `mac`. Grants for `mqtt` SHALL list 1-4 topics of at most 48 bytes, valid as publish topics, matched exactly or as a prefix when the last byte is `*`, or `["*"]` for the whole broker. The result `address` SHALL be the topic, `proto_status` the broker's connect return code. LAN collector jobs SHALL NOT use the module.

#### Scenario: Topic outside the grant
- **WHEN** the only grant for the broker allows `home/lamp/*` and a publish targets `home/lock/set`
- **THEN** it is `REJECTED` with `WRITE_NOT_ALLOWED` and no socket opens

#### Scenario: Collector job
- **WHEN** a collector job set names module `mqtt`
- **THEN** the set is refused with `BAD_JOB`
