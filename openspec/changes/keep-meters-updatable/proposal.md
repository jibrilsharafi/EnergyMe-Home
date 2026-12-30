## Why

A meter that no longer takes updates from the cloud can only be fixed by going there. It is the worst failure of this project (see "Highest risk" in `AGENTS.md`), and there were several ways to get to it:

- the OTA task needed 12 KB of internal RAM in one block, which a Home Pro often does not have: the update ended with a log line (#364);
- a server that goes silent during the download blocked that update and every later one (#364);
- between about 14 KB and 1 KB of free internal RAM the meter runs, but its cloud session drops at the first large message: no job and no `restart` command arrives (#366);
- a firmware that leaves too little memory at every boot could not be replaced remotely, whatever restarted the meter (#366).

## What Changes

In #365:

- Every start of a job is counted in NVS. If it does not install the firmware, whatever the reason, the meter restarts and starts it again, at most three times, then reports the job as `FAILED`.
- The second start runs in an update boot: web server, Modbus TCP, local MQTT and InfluxDB stay off, which leaves about twice the free memory.
- The maintenance task restarts a meter whose update does not go forward for 5 minutes, or that gets no answer about its jobs for 24 hours. A timer that needs no free memory watches the maintenance task.

In #367:

- The meter restarts when, since the connection last held, the largest free block that TLS can use has been below 8 KB for a total of 10 minutes. Not in the first 30 minutes of uptime.
- After this restart, after those for silence or for memory below the minimum, and after a crash while cut off from the cloud, the next boot is an update boot.
- A new firmware that crashes or runs out of memory before it is validated is reported as `FAILED` (`unstable_after_update`).

## Capabilities

### Modified Capabilities

- `ota-download-resilience`: starts of a job, update boot, restarts for silence and for lack of memory
- `ntp-time-sync`: the request that checks the clock is now also the periodic request of the jobs

## Impact

- `source/src/mqtt.cpp`, `source/include/mqtt.h`: starts of a job, update boot, `supervise()`
- `source/src/bootrecovery.cpp`: tells whether the last boot ended in a crash
- `source/src/utils.cpp`: restarts for memory below the minimum, failsafe timer
- No change to the cloud side or to the job document. `FAILED` jobs can have the new reason `unstable_after_update`.
