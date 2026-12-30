## MODIFIED Requirements

### Requirement: Cloud clock check
While connected to AWS IoT the device SHALL compare its clock with the server time, on every connection and then hourly, using the `timestamp` of a `jobs/get` response requested with its own client token. A response that took more than 10 seconds SHALL be discarded, and an unanswered request SHALL be repeated after 10 minutes. It is the same request that keeps the device updatable (capability `ota-download-resilience`), so the jobs listed in the response SHALL be handled. A clock more than 10 seconds off SHALL be set to the cloud time.

#### Scenario: Every NTP source on the network is wrong
- **WHEN** the network redirects every NTP request to one wrong server, and the device connects to AWS IoT
- **THEN** the clock is set to the cloud time, and the following NTP answers do not step it back
