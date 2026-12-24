# meter-reading-integrity Specification

## Purpose
TBD - created by archiving change harden-meter-energy-window-glitches. Update Purpose after archive.
## Requirements
### Requirement: Non-destructive energy-register reads

The system SHALL read the ADE7953 active, reactive, and apparent energy registers **without read-with-reset** (`LCYCMODE` bit 6 `RSTREAD` cleared). In line cycle accumulation mode the hardware latches a full accumulation window into each energy register at every `CYCEND` and holds it until the next `CYCEND`, so a non-destructive read always returns the last complete window regardless of when or how often the register is read.

#### Scenario: Register read twice within one line-cycle window

- **WHEN** an energy register is read a second time before the next `CYCEND`
- **THEN** it returns the same full-window value as the first read, not zero

#### Scenario: Read timing jitter does not corrupt the value

- **WHEN** a channel read happens at a variable offset after `CYCEND` (early or late within the window)
- **THEN** the value returned is the last complete latched window, unaffected by the read offset

#### Scenario: Genuine no-load still reads zero

- **WHEN** the channel is below the hardware no-load threshold
- **THEN** the energy register reads zero (the no-load feature is independent of the read-with-reset setting)

### Requirement: Contaminated post-switch window discarded by skipping, not by reset

After a multiplexer channel switch, the system SHALL discard the contaminated accumulation window by skipping at least one line-cycle window rather than by issuing a reset read. The next `CYCEND` overwrites the register with a clean full window on the settled channel, which is the window that is read and published.

#### Scenario: Reading after a mux switch

- **WHEN** the multiplexer switches to a new channel
- **THEN** the window spanning the switch is skipped and the first fully-settled window on the new channel is the one read and published

#### Scenario: Late mux switch

- **WHEN** the `CYCEND` that would end the skip arrives less than half a window after the switch
- **THEN** the window that is opening may still hold part of the previous channel, so it is skipped as well

### Requirement: Energy integration is not double-counted on repeated reads

Because published readings can repeat within a window once reads are non-destructive, the system SHALL integrate accumulated energy (Wh) using the actual elapsed time since the last accepted read, so a repeated read within a window does not double-count energy.

#### Scenario: Two reads within one window

- **WHEN** a channel is read twice within one window (elapsed times summing to about one window)
- **THEN** the integrated energy for that window is counted once (proportional to actual elapsed time), not doubled

### Requirement: Load changes inside a window are published

The energy registers average the whole accumulation window while `IRMS` follows the load within a fraction of it, so the two disagree whenever a load switches inside the window. The system SHALL NOT discard a reading because its energy-derived apparent power differs from `voltage x IRMS`. Only a reading that could not be read, or that falls outside the physical limits of the hardware, is invalid.

#### Scenario: Load switching off inside the window

- **WHEN** a load switches off inside the accumulation window, so the energy-derived apparent power is well above `voltage x IRMS` at the end of it
- **THEN** the reading is accepted and published unchanged, and no failure is recorded

#### Scenario: Register read fails

- **WHEN** one of the registers of a reading cannot be read or verified over SPI
- **THEN** the whole reading is discarded, and the channel does not publish zero

#### Scenario: Sample time changed

- **WHEN** the sample time changes while a window is running
- **THEN** the windows that may still have the previous length are ignored, on every channel

### Requirement: Every channel is rotated from the device voltage phase into its own line
Every channel is integrated against the single voltage input V1, which sits on the device voltage phase (`voltage-phase` capability). For each channel k with a phase in 1..3, channel 0 included, the system SHALL turn the latched active/reactive energy pair into the channel's own line by `R_k = angle(phase_k) - angle(voltagePhase) + 180 * reverse_k` degrees, with `angle(PHASE_1) = 0`, `angle(PHASE_2) = -120` and `angle(PHASE_3) = +120` (IEC positive sequence), so that `S_k = e^{j R_k} * (P1 + j Q1)`. The base SHALL be the device voltage phase, never channel 0's phase. A split-phase 240 V channel SHALL take `R_k = 180 * reverse_k` and its 2x voltage multiplier only. Apparent energy and current SHALL NOT be rotated. A channel whose phase is 1..3 and differs from the voltage phase is off-phase, channel 0 included, and SHALL get the IRMS no-load gate of off-phase channels. One reading SHALL use a single voltage phase value for its whole computation.

#### Scenario: Channel 0 CT off the voltage line
- **WHEN** the voltage phase is 1, channel 0's CT sits on the line labelled 2 with reversed leads, channel 0 is configured at phase 2 with `reverse` true, and the circuit carries a resistive load
- **THEN** the raw pair, which reads about -60 degrees (|PF| about 0.5), is turned by `-120 + 180 = +60` degrees and channel 0 publishes positive active power with a power factor near 1

#### Scenario: Voltage phase change turns every non-split channel
- **WHEN** the voltage phase changes from 1 to 2 on a meter with active channels at phases 1, 2 and 3 and one split-phase 240 V channel
- **THEN** every channel with a phase in 1..3, channel 0 included, turns by +120 degrees and the split-phase channel's reading does not change

#### Scenario: Channel 0 phase write turns channel 0 only
- **WHEN** channel 0's phase changes from 1 to 2 while the voltage phase stays 1
- **THEN** channel 0 turns by -120 degrees and no other channel's reading changes

#### Scenario: Channel on the voltage phase
- **WHEN** a channel's phase equals the voltage phase
- **THEN** only `reverse` applies to it (`R_k = 180 * reverse_k`) and the off-phase no-load gate does not apply

#### Scenario: Off-phase channel 0 below the no-load current
- **WHEN** channel 0 is off-phase and its IRMS is below the off-phase no-load fraction of its CT rating
- **THEN** channel 0's powers, current and energies for that window are zero and nothing is booked in its accumulators

