## 1. Start an update again after a restart (#365)

- [x] 1.1 Count the starts of a job in NVS, restart and start again, `FAILED` after three
- [x] 1.2 Update boot for the second start
- [x] 1.3 Checks in the maintenance task (update stuck for 5 minutes, no answer for 24 hours, missing MQTT task) and failsafe timer (15 minutes)
- [x] 1.4 OTA task from 12 KB to 8 KB of stack: it uses about 4

## 2. Restart a meter that lacks the memory to stay connected (#367)

- [x] 2.1 Restart after 10 minutes in total below 8 KB without a held connection, from 30 minutes of uptime
- [x] 2.2 Update boot after that restart, after those for silence or for memory below the minimum, and after a crash while cut off from the cloud
- [x] 2.3 `FAILED` with `unstable_after_update` for a new firmware that crashes or runs out of memory before it is validated

## How the tests were made

On the two bench meters, Home and Home Pro. Faults, blocked memory and shorter times come from bench-only builds that are not in the repository; the logic under test is the same. "Real job" means a job created in the dev cloud, with an image signed with the dev key and downloaded from S3.

## 3. Tests of #365, injected faults (2026-12-30)

- [x] 3.1 No free block when the job arrives, both meters: restart, update boot, installed
- [x] 3.2 No free block at every start, Home Pro: three starts, `FAILED`, normal boot
- [x] 3.3 No memory even for the task that restarts the meter, Home Pro: the timer restarts it
- [x] 3.4 Server silent during the download, both: attempt failed, then installed
- [x] 3.5 Cable unplugged during the download, Home Pro: three attempts failed, restart, installed
- [x] 3.6 Crash at every start, Home: three starts, `FAILED`, no factory reset
- [x] 3.7 OTA task stuck, Home: restart, update boot
- [x] 3.8 OTA task stuck and maintenance task stopped, Home: the timer restarts it, installed
- [x] 3.9 Job that does not come back in the update boot, Home: normal boot, the job goes on there
- [x] 3.10 `FAILED` status lost on the way, Home: reported again, not started again
- [x] 3.11 MQTT task not created at boot, Home Pro: created a minute later
- [x] 3.12 No answer from the cloud, or a job listed that never arrives, both: restart after the limit (shortened)
- [x] 3.13 Setup that hangs at every boot, Home Pro: three hangs, rolled back, settings kept
- [x] 3.14 Refused URL (403), wrong signature, both: `FAILED`, normal boot
- [x] 3.15 Cloud `restart` command with a largest free block of 1.4 KB, Home Pro: `SUCCEEDED`, restarted in 10 s

## 4. Tests of #365 with real jobs and real times (2026-12-30)

- [x] 4.1 Clean install, both: `SUCCEEDED`
- [x] 4.2 Fragmented memory, the case of #364, Home Pro: restart, job received again, `SUCCEEDED`
- [x] 4.3 Update stuck, real 5 minutes, Home: restart after almost 6 minutes, `SUCCEEDED`
- [x] 4.4 Update stuck and maintenance task stopped, real 15 minutes, Home Pro: the timer restarts it, installed
- [x] 4.5 Crash at every start, Home Pro: three starts, `FAILED`, no factory reset
- [x] 4.6 Wrong signature, both: `FAILED`, not installed
- [x] 4.7 Memory blocked at 30, 24, 17, 14, 7 and under 1 KB, Home: always updated in the end, but deaf to the cloud from 14 KB down until the restart for silence. This is what led to #366; table in `design.md`
- [ ] 4.8 No answer from the cloud for the real 24 hours, Home Pro: started 2026-12-30 11:50 UTC, restart expected 2026-12-31 about 11:51 UTC

## 5. Tests of the drafts of #367, real jobs (2026-12-30, Home)

The rules changed between the drafts, for the reasons in 5.6 and 5.7. The tests with the final rules are in group 6. "Uptime shortened" means 1 minute instead of 30.

- [x] 5.1 14 KB free, job waiting: the job arrives but there is no memory for its task; restart, update boot, installed
- [x] 5.2 10 KB free, job waiting, uptime shortened: connection lost, restart after about 12 minutes, update boot, installed
- [x] 5.3 7 KB free, job waiting, uptime shortened: restart after 10 minutes, update boot, installed
- [x] 5.4 Firmware that leaves 12 KB at every boot, installed by a job: replaced from the cloud by the next job in about 6 minutes
- [x] 5.5 New firmware that leaves 7 KB at every boot, real 30 minutes: restart, reported as `FAILED` 44 minutes after its start, the next job installed in the same update boot and `SUCCEEDED`. The task that restarts the meter could not be created: the failsafe timer did it
- [x] 5.6 FOUND A DEFECT: at a fixed 7 KB the restart sometimes never came, because it also waited for a failed allocation. Condition removed
- [x] 5.7 FOUND A DEFECT: the firmware of 5.4 crashed twice in the Wi-Fi driver before the 30 minutes and started again in the same state. Update boot after a crash added
- [x] 5.8 Internet cut for 17 minutes with enough memory: no restart

## 6. Tests of the final rules of #367 (2026-12-30, Home)

Real jobs. The internet is cut by pointing the meter to a gateway that does not exist, with the LAN still working.

- [x] 6.1 Crash after 5 minutes while cut off, with a job waiting (before the last review fixes, which do not change the rules): update boot, installed, `SUCCEEDED`
- [x] 6.2 Crash before 3 minutes while cut off: normal boot
- [x] 6.3 Crash after 3 minutes while connected: normal boot
- [x] 6.4 Crash at every start of a job: three starts, `FAILED`, no factory reset, the next job installed and `SUCCEEDED`
- [x] 6.5 7 KB free with a job waiting, uptime shortened: restart after 10 minutes, update boot, installed, `SUCCEEDED`
- [x] 6.6 Internet cut with 7 KB free, uptime shortened: restart after 10 minutes, update boot, normal boot about a minute later because the cloud answers that there are no jobs
- [x] 6.7 Internet cut with 14 KB free in total, uptime shortened: as 6.6. The largest DMA block was 4.6 KB, below the limit of 8, so this is the expected result and not a test of enough memory: that is 6.12
- [x] 6.8 New firmware that loses the internet and crashes after 4 minutes, before it is validated, with another job waiting: update boot, `FAILED` (`unstable_after_update`) as soon as the internet is back, the next job installed in the same boot and `SUCCEEDED`
- [x] 6.9 Final firmware, without test code, installed by a real job and `SUCCEEDED`
- [x] 6.10 Bench test on the Home with the final firmware (cloud restart, boot, crashes, mains voltage, cloud logs): passed
- [x] 6.11 1242 unit tests on the host, builds of the four environments in CI
- [x] 6.12 Internet cut for 70 minutes, almost all of them with 24 KB free in total and a largest DMA block of 11 KB, uptime shortened: no restart
- [x] 6.13 Internet cut and no answer from the cloud, limit shortened from 24 hours to 5 minutes: restart, update boot, normal boot about a minute later because there are no jobs
- [x] 6.14 Fast memory leak, 60 KB in 2 minutes: the connection holds almost to the end, then a crash for lack of memory while writing to flash. Normal boot, as it should be: the meter was still connected at the last check, and a restart gives the memory back
- [x] 6.15 Slower memory leak, 60 KB in 4 minutes: the memory check at 1 KB restarts the meter, update boot, normal boot because there are no jobs. The task that restarts the meter could not be created: the failsafe timer did it

## 7. Final rules on the Home Pro, after 4.8

- [ ] 7.1 Cable unplugged, Wi-Fi out of the way too: no needless restart, reconnects
- [ ] 7.2 7 KB free with a job waiting
- [ ] 7.3 Final firmware installed by a real job
- [ ] 7.4 Bench test on both meters

## 8. Review

- [x] 8.1 Two reviews of #367, one adversarial and one for simplification, repeated after every change of the rules. Findings fixed, or listed with the reason in `design.md`
