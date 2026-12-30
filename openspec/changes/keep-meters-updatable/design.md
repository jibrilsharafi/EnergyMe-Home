## Context

Measured on the bench Home (about 60 KB of internal RAM free at rest) by blocking RAM on command and sending a real job from the dev cloud at each level, with the firmware of #365. The limit for silence was 10 minutes instead of 24 hours.

| RAM left free | What happens | The update |
|---|---|---|
| 30 KB | normal | downloaded at once |
| 24 KB | 3 downloads fail, then a restart | done after 7 minutes |
| 17 KB | the update task does not start, restart | done after 1 minute |
| 14 KB | the cloud session drops at the first large message, every 1.5 s | not received until the restart for silence |
| 7 KB | the connection to the cloud fails | not received until the restart for silence |
| under 1 KB | the existing memory check restarts the meter | done after 2 minutes |

## Decisions

**One remedy for every cause.** A restart, a limited number of times, then `FAILED`. No case for a single cause, so that unknown ones are covered too.

**A restart instead of a reserve of memory.** A reserve would take the memory from everything else all the time. The update boot has 70 to 80 KB free, and an update needs 25 to 30.

**What is measured is the largest DMA block.** TLS needs it for the hardware AES. `ESP.getMaxAllocHeap()` also counts about 7.6 KB of RTC memory, which TLS cannot use.

**The total of low memory is not lowered by a check with enough memory.** With a test firmware that takes too much memory the block moves between 6.7 and 8.5 KB from one check to the next, and with a decreasing total the restart would never come. A healthy meter is not affected: in the dev telemetry of December the block is below 8 KB in 0.059% of 42402 samples (Home) and in 0.024% of 33563 (Home Pro), these tests included.

**30 minutes of uptime.** They space out the restarts that do not help. They are also shorter than the 60 minutes after which the cloud gives up on a job, so a new firmware too short of memory to report anything is still reported as failed in time.

**A crash leads to an update boot only when cut off from the cloud, and after 3 minutes.** Earlier crashes belong to the boot recovery, which rolls back.

## Tried and dropped

- **An internet probe before the restart**, to leave the meter alone in an internet outage. With 10 KB free the probe itself fails for lack of memory.
- **A failed allocation as proof that memory is the cause.** With 7 KB free there is sometimes none: the session holds once, then TLS is not tried again, and the meter never restarted.

## Known limits

- With less than 8 KB free, an internet outage restarts the meter too, because the two cannot be told apart.
- A firmware that stays connected long enough to report its status after 5 minutes is reported as `SUCCEEDED`, even if it later loses the connection for lack of memory. It can still be updated.
- A manual upload from the web page can be interrupted by the restart for lack of memory. It can be repeated, and protecting it would let a stuck upload block the restart.
