## ADDED Requirements

### Requirement: Batch op
The `gateway` command envelope SHALL accept `op` `batch` with `{steps, stop_on_error (optional, default true)}`, where `steps` is an array of 1-8 objects `{op, args (optional object), delay_ms (optional, 0-5000, default 0)}`. The step `op` SHALL be one of `ping`, `http_request`, `https_request`, `tls_probe`, `modbus_read`, `modbus_write`, `udp_send`, `tcp_request`, `wifi_scan`, `discover`, `udp_listen` or `mdns_query`. The device SHALL check the shape of every step before running the first one, and SHALL reject the whole command with `BAD_ARGS`, naming the step, when any is malformed, and also when the delays add up to more than 30 s. Steps SHALL run in order in the gateway task under one gateway slot, each after its `delay_ms`, and each SHALL apply the same argument validation, target rules, write grants, MAC binding and timeout as the same primitive sent alone. Each step that does not succeed SHALL be logged at WARNING with the execution id, its index, op and reasonCode.

The `result` SHALL carry `steps_run` and, for each step run, `s<index>_status`, `s<index>_code` and `s<index>_reason` when the step has a reason, and every result key of the primitive prefixed with `s<index>_` and with its attribute unchanged. The values of all steps together SHALL be capped at 7 KB: a value that does not fit SHALL be left out on its own and its step SHALL carry `s<index>_omitted: true`, so a step always keeps its status and, when they fit, its small values such as `status_code`. Later steps still run.

The command SHALL publish `SUCCEEDED` when every step succeeded, and otherwise `FAILED`, still with the `result`, with reasonCode:
- `STEP_FAILED`, naming the first step that did not succeed. With `stop_on_error` true no later step runs.
- `GATEWAY_DISABLED` when the gateway was switched off before a step started.
- `BATCH_TIMEOUT` when a step would start more than 30 s after the batch began.
- `STOPPING` when a restart was accepted before a step started. The MQTT task usually stops before it can publish this, so the execution times out in the cloud; no further step runs either way.

#### Scenario: Two Modbus blocks in one command
- **WHEN** a `batch` runs two `modbus_read` steps that both succeed
- **THEN** the device publishes `SUCCEEDED` with `steps_run: "2"`, `s0_values` and `s1_values`

#### Scenario: Stop at the first failure
- **WHEN** the second of three steps gets no connection
- **THEN** the device publishes `FAILED` with `STEP_FAILED`, the result carries the first step's values and `s1_code: "CONNECT_FAILED"`, and the third step does not run

#### Scenario: Ungranted write inside a batch
- **WHEN** a step is a `modbus_write` with no matching write grant
- **THEN** that step is `REJECTED` with `WRITE_NOT_ALLOWED` and opens no connection

#### Scenario: Malformed step
- **WHEN** the last step names `batch`, `net_scan` or `secret_set`
- **THEN** the device publishes `REJECTED` with `BAD_ARGS` and runs none of the steps

#### Scenario: Switched off half way
- **WHEN** the gateway is disabled locally while the first step is running
- **THEN** that step completes, no other step starts and the device publishes `FAILED` with `GATEWAY_DISABLED`
