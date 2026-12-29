## ADDED Requirements

### Requirement: MQTT publish op
The `gateway` command envelope SHALL accept `op` `mqtt_publish`, alone or as a `batch` step, with `{ip, port (default 1883), mac, topic, payload (optional text) or payload_b64, qos (0 or 1, default 1), retain (optional, default false), client_id (optional, 1-23 of [0-9a-zA-Z_-], default "emgw-<device id>"), username (optional), password (optional, needs a username), timeout_ms}`. `topic` SHALL be 1-128 bytes of UTF-8 text without control characters (U+0000-U+001F, U+007F-U+009F), `+` or `#`, and SHALL NOT start with `$`. The payload SHALL be 0-4096 bytes and is sent literally; an empty one is valid (it clears a retained message). `username` and `password` SHALL be at most 128 bytes each once expanded. The device SHALL connect with MQTT 3.1.1 and a clean session, publish once and disconnect, all within `timeout_ms`.

On success the result SHALL carry `sent: true` and `acknowledged`, true at QoS 1, where the broker confirmed that it received the publish, and false at QoS 0. MQTT 3.1.1 has no negative acknowledgement, so a broker may confirm a publish that its own access list then drops. `client_id` is the caller's choice: a broker disconnects the older client when two use the same one, and only the default is certain not to clash with the meter's own MQTT integration. Failures SHALL be:
- `MQTT_REFUSED` with the broker's reason when the connect is refused; nothing is published.
- `NO_REPLY` when the broker closes the connection, and `TIMEOUT` when it does not answer in time. The description says whether the publish had already been sent.
- `BAD_RESPONSE` when the target does not speak MQTT.

#### Scenario: Lamp switched through a broker
- **WHEN** a grant admits `zigbee2mqtt/lamp/set` on the broker and `mqtt_publish` sends `{"state":"ON"}` to it
- **THEN** a subscriber receives the payload and the result carries `acknowledged: true`

#### Scenario: Wrong password
- **WHEN** the broker refuses the credentials
- **THEN** the device publishes `FAILED` with `MQTT_REFUSED` and sends no publish

#### Scenario: Wildcard topic
- **WHEN** `topic` is `home/+/set`
- **THEN** the device publishes `REJECTED` with `BAD_ARGS` and opens no connection

### Requirement: Reason descriptions are printable ASCII
Every `reasonDescription` the gateway publishes SHALL hold printable ASCII only, with each other byte replaced by `?`. A description may quote a path or topic from the command, and AWS IoT refuses the whole response when it holds a control or invisible character, which would leave the command without an answer.

#### Scenario: Invisible character in a refused topic
- **WHEN** an ungranted `mqtt_publish` topic holds U+200B
- **THEN** the device publishes `REJECTED` with `WRITE_NOT_ALLOWED` and `???` in place of the character
