# ota-download-resilience Specification

## Purpose
Defines how the firmware behaves when an OTA download fails: how many times and on what schedule the download is retried, when retrying is abandoned as pointless, and what diagnostic detail a failed job execution reports back to AWS IoT.
## Requirements
### Requirement: Failed OTA downloads are retried on an exponential backoff

At each start of a job (see "An OTA job starts again after a restart, whatever ended the previous start") the system SHALL attempt the OTA download up to 3 times. Between attempts it SHALL wait an exponentially increasing delay, starting at 2 minutes, doubling each attempt, and capped at 15 minutes, giving delays of 2 and 4 minutes. The system SHALL NOT abandon the schedule on an elapsed-time budget. A retry SHALL reuse the presigned URL from the job document without requesting a new one. On the first attempt that succeeds, the system SHALL stop retrying and proceed with the existing post-download flow unchanged.

The system SHALL stop retrying early when the server refused the request with a 4xx HTTP status, since that outcome cannot change on a later attempt with the same URL. If it was the first attempt of the start, whose URL was new, the job SHALL be reported as `FAILED` immediately; otherwise the URL has expired, and the next start gets a new one. The system SHALL stop retrying without a final status when the MQTT module is shutting down, since the job starts again after the boot. It SHALL stop retrying, and report the failure immediately, when a fully received image was rejected deterministically (`signature_invalid`, `pubkey_parse_error`, `image_incompatible:<verdict>`, `finish_failed`), since the same artifact fails identically on every retry. A restart of the MQTT task on its own, such as a cloud-services configuration change, SHALL NOT abandon the schedule.

#### Scenario: First attempt succeeds

- **WHEN** the first download attempt completes successfully
- **THEN** no retry is scheduled and the system proceeds to reboot for validation as before

#### Scenario: Transient failure recovers on a later attempt

- **WHEN** an early download attempt fails and a later attempt within the same start succeeds
- **THEN** the job execution is not reported as `FAILED`, and the system proceeds to reboot for validation

#### Scenario: All attempts fail

- **WHEN** all the attempts of the last start fail
- **THEN** the job execution is reported as `FAILED` once, after the final attempt

#### Scenario: Presigned URL expires partway through the schedule

- **WHEN** an attempt is refused with a 4xx status because the presigned URL has expired
- **THEN** the remaining attempts are abandoned, and the job starts again after a restart with a new URL, or is reported as `FAILED` with the HTTP status if that was its last start

#### Scenario: MQTT task restarts during a backoff wait

- **WHEN** the MQTT task is stopped and started again, without the module being shut down, while a backoff wait is in progress
- **THEN** the retry schedule continues rather than being abandoned

### Requirement: A failed OTA download reports device-side diagnostics

When reporting an OTA job execution as `FAILED` after a download failure, the system SHALL include device-side diagnostics that cannot be derived server-side, as discrete name-value pairs in the job execution status details: the platform error name from the failing download call, the HTTP status of the response, download progress in bytes received against total content length, the internal-heap figures (free, minimum free, and largest contiguous allocation), the number of attempts made, device uptime, and WiFi signal strength. Values SHALL be captured at the moment the final attempt fails, not after the retry loop unwinds. The `reason` detail SHALL be kept: it SHALL hold `download_failed` for a generic download failure, `no_memory` when the OTA task could not be created, and `incomplete_download` when the connection closed before the full image was received (a truncated transfer, retried like any other download failure). The internal-heap figures SHALL be reported for every retryable failure, where they are sampled; a deterministic post-download rejection (`signature_invalid`, `pubkey_parse_error`, `image_incompatible:<verdict>`, `finish_failed`) SHALL omit them rather than report zeros. A transient local failure after the full image arrived during signature verification (`hash_buffer_unavailable`, `partition_error`, `invalid_image_length`, `partition_read_error`, `hash_error`) is retryable and does report them. The number of pairs SHALL stay within the job service's limit with headroom. The system SHALL NOT include data the job already carries or that is derivable server-side, such as the target firmware version, its checksum, the job identifier, or the device identifier.

Because the platform's download call reports every 4xx and 5xx response as the same generic error, the HTTP status SHALL be the field that distinguishes a server refusal from a transport or memory failure. Byte progress SHALL be reported only for a response that actually carried firmware; for any other response the system SHALL report progress as unavailable rather than describing the error body's length as a completed download.

#### Scenario: Download fails from internal heap exhaustion

- **WHEN** the final download attempt fails because a TLS or AES buffer could not be allocated
- **THEN** the `FAILED` status details carry the platform error name, the heap figures at failure, the attempt count, and the byte progress reached

#### Scenario: Download fails from an unreachable host

- **WHEN** the final download attempt fails because the host could not be resolved or connected
- **THEN** the `FAILED` status details carry a platform error name distinguishing this from a heap failure

#### Scenario: Download refused with an error status

- **WHEN** the download is refused with a 4xx or 5xx response
- **THEN** the `FAILED` status details carry that HTTP status, and progress is reported as unavailable rather than as a completed transfer

#### Scenario: Existing reason value preserved

- **WHEN** a generic download failure (transport, TLS, memory, HTTP refusal) is reported
- **THEN** the `reason` detail still holds `download_failed`

#### Scenario: Truncated download

- **WHEN** the final attempt ends with the connection closed before the full image was received
- **THEN** the `reason` detail holds `incomplete_download`

#### Scenario: Deterministic post-download rejection omits heap figures

- **WHEN** a job fails because the fully received image was rejected deterministically, such as an invalid signature or an image-descriptor mismatch
- **THEN** the retry schedule is abandoned, and the status details carry the rejection's own reason and no `heapFreeMinMax` key

### Requirement: An OTA job starts again after a restart, whatever ended the previous start

The device SHALL count the starts of a job in persistent storage, together with the job identifier, saving the count of a start before acting on the job, so that it also covers a crash, a power cut or any other reboot. A start that ends without installing the firmware, for any cause that a new start can change (no memory for the OTA task, failed downloads, an expired URL), SHALL end in a restart of the device, with the job left `IN_PROGRESS` with reason `restarting_to_retry` and the diagnostics of the failure.

A job SHALL start at most three times, then be reported as `FAILED` with the cause, so that it can be sent again. A start whose count cannot be saved SHALL be the last one. A job that is delivered again after its third start, or after it was reported as `FAILED`, SHALL NOT start: it SHALL be reported as `FAILED` with reason `interrupted`. An execution that has already ended in the cloud SHALL be ignored.

The boot after the first start SHALL be an update boot: the web server, Modbus TCP, the local MQTT client and the InfluxDB client do not run, which leaves their memory to the update. An update boot SHALL happen once per count, also if the job does not come back, and SHALL end in a restart as soon as the cloud answers that there are no jobs. It SHALL NOT happen when the cloud services are disabled, and SHALL NOT replace a recovery boot.

So that the cloud can replace a firmware that never leaves enough memory, there SHALL also be an update boot:

- after the device restarted because it had no answer from the cloud or not enough memory;
- after a boot that lasted at least 3 minutes and ended in a crash, or in a restart that nobody asked for, while the device was not connected to the cloud. Shorter boots belong to the boot recovery.

Such an update boot SHALL NOT change the count of a job under way, and SHALL NOT follow another update boot or interrupt the starts of a job.

A job that still waits for its final status in an update boot SHALL be reported without the stability period, which would leave no time for the next job. If that update boot is not one of the starts of a job, the firmware crashed or ran out of memory before it was validated: the job SHALL be reported as `FAILED` with reason `unstable_after_update`.

A job that has already started SHALL NOT start again while one more crash would take the boot recovery to a rollback or a factory reset: it SHALL wait for the boot to be stable.

The count SHALL be cleared when its job ends without a failure, when the device reboots into the new firmware, and when the cloud answers that there are no jobs. If the cloud lists several jobs, the one that has already started SHALL come first. Once the new firmware is activated, no failure SHALL prevent the reboot into it.

#### Scenario: Internal RAM is fragmented when the job arrives

- **WHEN** a job is accepted and no free block can hold the stack of the OTA task
- **THEN** the device restarts into an update boot and downloads the firmware there

#### Scenario: Power cut during the download

- **WHEN** the device loses power during the first start of a job
- **THEN** it comes back in an update boot, and the job starts again

#### Scenario: Every start fails

- **WHEN** the third start ends without installing the firmware
- **THEN** the job is reported as `FAILED` with the cause, and the device stays in a normal boot

#### Scenario: The download crashes the device

- **WHEN** a job has started, and two boots in a row have ended in a crash
- **THEN** the job starts again only after the boot is stable
- **AND** after its third start it is reported as `FAILED` with reason `interrupted`

#### Scenario: The final status gets lost

- **WHEN** the device reports a job as `FAILED`, the message does not arrive, and the cloud sends the job again
- **THEN** the device reports it as `FAILED` again, without a new start

#### Scenario: The job was cancelled meanwhile

- **WHEN** the cloud answers an update boot that there are no jobs
- **THEN** the device restarts into a normal boot

#### Scenario: The device crashes while cut off from the cloud

- **WHEN** the device, not connected to the cloud, crashes after 10 minutes
- **THEN** the next boot is an update boot

#### Scenario: The new firmware never leaves enough memory

- **WHEN** a new firmware leaves too little memory to stay connected, and another job is sent
- **THEN** the device restarts into an update boot and installs the firmware of that job

### Requirement: An OTA job that does not go forward ends in a restart

A download that receives no data for 60 seconds SHALL be treated as a failed attempt: the HTTP client would wait forever for a server that went silent. When a job makes no progress for 5 minutes, waits between attempts excluded, or an update boot starts no job in that time, the device SHALL restart.

#### Scenario: The network goes away in silence

- **WHEN** the connection stops delivering data in the middle of the download, without being closed
- **THEN** the attempt fails after 60 seconds, and the job goes on as after any other failed attempt

#### Scenario: The OTA task is stuck

- **WHEN** the OTA task makes no progress for 5 minutes
- **THEN** the device restarts, and the job starts again

### Requirement: The device does not stay unreachable for updates

While connected, the device SHALL ask the cloud for its jobs on every connection and then hourly, every 10 minutes without an answer, and every minute while a job has to start again. A job listed in any answer SHALL be handled, so that one lost message only delays it. An answer that lists jobs SHALL count as an answer only once a job itself arrives.

With the cloud services enabled and the network link up, a device that gets no answer to that request for 24 hours SHALL restart, whatever the cause: no connection, a missing or stuck task, a lost subscription, a job that is listed and never arrives. A refused login SHALL be retried like any other failed connection. When the MQTT task should be running and is not, the device SHALL try to create it again at every maintenance check.

The device SHALL restart much earlier when, since the connection last held for a whole minute, the largest free block of internal memory was below 8 KB for a total of 10 minutes. It SHALL NOT do so in its first 30 minutes of uptime, so that a restart that does not help is not repeated too often, nor during an update, which has its own deadline. An internet outage with so little memory SHALL count too: no connection works without memory, so the device cannot tell the two apart.

These checks SHALL run in the maintenance task, and a timer SHALL restart the device when that task has not run its checks for 15 minutes, or when an accepted restart does not complete. The timer SHALL be created at the start of the boot, so that it needs no free memory when it fires, and its restart SHALL NOT wait for any other task.

A restart by the timer that nobody asked for SHALL count as a failed boot for the boot recovery, and a boot SHALL count as stable only once the maintenance task runs, so that a firmware that always hangs during the boot is rolled back.

#### Scenario: The job message gets lost

- **WHEN** a job is sent and the device does not process its message
- **THEN** the job starts after the next answer to the periodic request

#### Scenario: Connected but deaf

- **WHEN** the device publishes its data but receives no answer about its jobs for 24 hours
- **THEN** it restarts

#### Scenario: Not enough memory to stay connected

- **WHEN** the device has been up for 30 minutes, and for 10 minutes the connection has not held for lack of internal memory
- **THEN** the device restarts, looks for a job in an update boot, and without one goes back to a normal boot

#### Scenario: Internet outage

- **WHEN** the internet is not reachable, and the largest free block of internal memory is 8 KB or more
- **THEN** the device does not restart for lack of memory

#### Scenario: Internet outage with little memory

- **WHEN** the internet is not reachable, and the largest free block of internal memory is below 8 KB for a total of 10 minutes
- **THEN** the device restarts as when it lacks the memory to stay connected, not before 30 minutes of uptime

#### Scenario: Little memory but connected

- **WHEN** little internal memory is free and the connection holds
- **THEN** the device does not restart

#### Scenario: No memory for the MQTT task at boot

- **WHEN** the MQTT task cannot be created during the boot
- **THEN** it is created at a later maintenance check, without a restart, if the memory allows it

#### Scenario: A new firmware hangs during the boot

- **WHEN** a firmware hangs before the end of the boot, at every boot
- **THEN** the timer restarts the device each time, and the boot recovery rolls it back as in a crash loop

#### Scenario: Restart command without free memory

- **WHEN** a restart is requested and there is no memory for the task that stops the services
- **THEN** the timer restarts the device

### Requirement: The retry backoff schedule is computed by a host-testable module

The backoff delay for a given attempt number SHALL be produced by a pure computation that depends on no hardware, network, or framework facility, so that the schedule can be verified by host-run unit tests. Given an attempt number, an initial delay, a maximum delay, and a multiplier, it SHALL return the initial delay scaled by the multiplier raised to one less than the attempt number, clamped to the maximum, and SHALL return zero for attempt zero. It SHALL NOT overflow or wrap for any attempt number.

#### Scenario: Schedule matches the specified delays

- **WHEN** the delay is computed for attempts 1 through 5 with a 2 minute initial delay, a multiplier of 2, and a 15 minute cap
- **THEN** the delays are 2, 4, 8, 15 and 15 minutes

#### Scenario: Attempt zero has no delay

- **WHEN** the delay is computed for attempt 0
- **THEN** the result is zero

#### Scenario: Large attempt numbers clamp rather than overflow

- **WHEN** the delay is computed for an attempt number large enough to overflow the scaled value
- **THEN** the result is the maximum delay

