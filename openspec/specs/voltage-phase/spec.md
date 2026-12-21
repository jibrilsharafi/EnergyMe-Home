# voltage-phase Specification

## Purpose
A device-level voltage phase: the line the meter's single voltage input V1 is wired to. Every channel, channel 0 included, is rotated from it into its own line (`meter-reading-integrity`), so channel 0's CT can sit on any line. This capability covers the setting, its storage, the one-time migration from channel 0, backup and restore, the local REST interface, CT polarity re-arm on change, the waveform phase fields, the web UI base and the channel 0 split-phase rule.
## Requirements
### Requirement: Device voltage phase setting
The device SHALL keep a voltage phase with the values `PHASE_1`, `PHASE_2` and `PHASE_3` only, persisted as NVS key `voltage_phase` (u8) in `ade7953_ns` with default `PHASE_1`, separate from the ADE7953 calibration configuration. Any other value (0, `PHASE_SPLIT_240`, anything above 3, a non-integer) SHALL be refused and leave the stored and applied value unchanged. Until the boot load has run (`begin()` can fail before it while the web server and MQTT keep running), every value SHALL be refused and nothing SHALL be written. Setting the current value SHALL be a no-op with no NVS write and no CT polarity re-arm when that value is already stored; when the boot could not store it, setting the current value SHALL store it without re-arming any channel. A new value SHALL be persisted before it is applied; if persisting fails, the stored and applied value SHALL stay unchanged and the setter SHALL report failure. Once persisted, the new value SHALL be applied even if the CT polarity re-arm cannot take the channel lock; the re-arm SHALL then run at the next reading, the device SHALL log an error, and the setter SHALL report success. Concurrent writers SHALL be serialized so that after every setter call the stored and applied value are equal. Resetting the ADE7953 calibration or a channel SHALL NOT change the voltage phase; a factory reset SHALL remove it, and so SHALL a restore of a backup without it that restores channel 0's phase (backup requirement below).

#### Scenario: Valid value persisted and applied
- **WHEN** the voltage phase is set to 2 on a device at 1
- **THEN** the device stores 2, applies it from the next reading on, and still reports 2 after a reboot

#### Scenario: Split-phase refused
- **WHEN** the voltage phase is set to 4 (`PHASE_SPLIT_240`)
- **THEN** the device refuses it with a warning and the stored and applied value stay unchanged

#### Scenario: Write before the boot load refused
- **WHEN** `begin()` failed before the voltage phase load, NVS holds 3, and the voltage phase is set to 1
- **THEN** the setter refuses it with a warning and NVS still holds 3

#### Scenario: Same value is a no-op
- **WHEN** the voltage phase is set to the value it already has and that value is stored in NVS
- **THEN** the device writes nothing to NVS and re-arms no channel

#### Scenario: Unstored value stored by an equal write
- **WHEN** the boot could not write the migrated voltage phase 3 to NVS and the voltage phase is then set to 3
- **THEN** the device writes 3 to NVS, re-arms no channel and reports success

#### Scenario: Persist failure changes nothing
- **WHEN** the voltage phase is set to 2 on a device at 1 and the NVS write fails
- **THEN** the setter reports failure with an error log, and the stored and applied value stay 1

#### Scenario: Channel lock timeout after the persist
- **WHEN** the voltage phase is set to 2 on a device at 1, the NVS write succeeds and the channel lock cannot be taken within its timeout
- **THEN** the device stores and applies 2, logs an error, reports success, and the next reading re-arms every active non-split channel

#### Scenario: Calibration and channel resets keep it
- **WHEN** the ADE7953 calibration is reset to defaults, or channel 0 is reset to its default configuration
- **THEN** the voltage phase keeps its value

### Requirement: One-time migration from channel 0
At boot, after the channel configuration is loaded and before the meter reading task starts, the device SHALL load the voltage phase, telling an absent key from a stored one by the key's presence, not by a read default. When the key is absent, the device SHALL set the voltage phase to channel 0's phase as loaded (after the split-phase coercion of channel 0), or to `PHASE_1` if that is not 1..3, persist it and log the migration. When the key is present but does not hold a u8 in 1..3 (0 included, or a key of another type), the device SHALL log a warning with the stored value, derive the voltage phase the same way and replace the key with it as a u8. When a valid key is present the device SHALL use it and SHALL NOT re-derive it from channel 0. If the NVS namespace cannot be opened, the device SHALL log an error, use the derived value in RAM only and write nothing. If the migration write fails, the device SHALL log an error and use the derived value until it is stored by a later setter call or boot. Neither the load nor the migration SHALL re-arm CT polarity detection.

#### Scenario: Upgrade changes no reading
- **WHEN** a meter on 2.7.x with channel 0 at phase 2 and other channels at phases 1, 2 and 3 boots 2.8.0 for the first time
- **THEN** the voltage phase is stored as 2 before the first reading, and every channel's active power, reactive power and power factor match the 2.7.x readings

#### Scenario: Stored key wins after a downgrade and re-upgrade
- **WHEN** a meter with voltage phase 2 is downgraded to 2.7.x, channel 0's phase is changed to 3 there, and the meter is upgraded again
- **THEN** the voltage phase is still 2 and only channel 0's own rotation reflects the new phase

#### Scenario: Out-of-range stored value
- **WHEN** the stored `voltage_phase` holds 7 at boot and channel 0 is at phase 3
- **THEN** the device logs a warning, sets and persists the voltage phase 3, and uses it from the first reading

#### Scenario: Stored zero is not absent
- **WHEN** the stored `voltage_phase` holds 0 at boot and channel 0 is at phase 2
- **THEN** the device logs a warning with the value 0 (not an informational migration), sets and persists the voltage phase 2

#### Scenario: Namespace cannot be opened
- **WHEN** the NVS namespace holding a valid `voltage_phase` of 2 cannot be opened at boot and channel 0 is at phase 3
- **THEN** the device logs an error, uses 3 in RAM for that boot and leaves the stored 2 untouched

#### Scenario: Fresh device and factory reset
- **WHEN** a device boots with no `voltage_phase` key and channel 0 at its default phase
- **THEN** the voltage phase is `PHASE_1` and is persisted

#### Scenario: Reboot arms nothing
- **WHEN** a meter with a stored voltage phase of 3 reboots
- **THEN** no channel has CT polarity detection armed by the voltage phase load

### Requirement: Configuration backup and restore carry the voltage phase
The configuration backup SHALL include `ade7953_ns.voltage_phase` with its type and value. Restoring a backup that contains the key SHALL restore that value; a restored value outside 1..3 (0 included) or of another type SHALL be handled at the next boot like any invalid stored value. A backup that does not contain the key was taken before the setting existed, when channel 0's phase was the rotation base: when restoring it writes channel 0's phase, the restore SHALL remove the stored voltage phase, so the boot that follows migrates it from the restored channel 0 and the backup reads as it did when it was taken, also on a factory-reset device. A backup with neither the key nor channel 0's phase SHALL leave the stored voltage phase unchanged.

#### Scenario: Backup contains the key
- **WHEN** a configuration backup is downloaded from a 2.8.0 device with voltage phase 2
- **THEN** its `nvs.ade7953_ns.voltage_phase` entry is `{"type": "u8", "value": 2}`

#### Scenario: Restore with the key
- **WHEN** that backup is restored on the same device after the voltage phase was changed to 1
- **THEN** after the restore reboot the voltage phase is 2

#### Scenario: Restore without the key migrates from the backup's channel 0
- **WHEN** a 2.7.x backup with channel 0 at phase 1 is restored on a 2.8.0 device whose voltage phase is 2
- **THEN** after the restore reboot the voltage phase is 1, migrated from the restored channel 0 with an informational log, and every channel reads as it did on 2.7.x

#### Scenario: Old backup on a factory-reset device
- **WHEN** a 2.8.0 device is factory reset, boots (storing voltage phase 1), and then a 2.7.x backup with channel 0 at phase 3 is restored
- **THEN** after the restore reboot channel 0 is at phase 3 and the voltage phase is 3

#### Scenario: Restore without the key nor channel 0's phase
- **WHEN** a backup with neither `ade7953_ns.voltage_phase` nor `channels_ns.phase_0` is restored on a device whose voltage phase is 2
- **THEN** after the restore reboot the voltage phase is still 2

#### Scenario: Hand-edited backup with an invalid value
- **WHEN** a backup whose `nvs.ade7953_ns.voltage_phase` is `{"type": "u8", "value": 7}` and whose channel 0 is at phase 2 is restored
- **THEN** the restore boot logs a warning and the voltage phase is 2, derived from the restored channel 0 and persisted

### Requirement: Local REST interface for the voltage phase
The authenticated local REST API SHALL expose `GET /api/v1/ade7953/voltage-phase`, returning `{"voltagePhase": n}` once the value is stored in NVS and HTTP 503 before that (boot load not run, or a failed migration write), and `PUT /api/v1/ade7953/voltage-phase` with body `{"voltagePhase": n}`. A PUT whose `voltagePhase` is not an integer 1..3, or is missing, SHALL get HTTP 400 and change nothing. HTTP 500 SHALL be returned only when the setter refuses a valid value (before the boot load) or cannot persist it, and then nothing has changed. A local change SHALL reach the `meter` shadow's reported state through the existing drift detection.

#### Scenario: Read the voltage phase
- **WHEN** an authenticated client sends `GET /api/v1/ade7953/voltage-phase` on a device at voltage phase 3
- **THEN** the response is HTTP 200 with `{"voltagePhase": 3}`

#### Scenario: Set the voltage phase
- **WHEN** an authenticated client sends `PUT` with `{"voltagePhase": 2}`
- **THEN** the response is HTTP 200, the voltage phase is 2, and within about 3 s the `meter` shadow reports `voltage_phase: 2`

#### Scenario: Invalid body refused
- **WHEN** a `PUT` carries `{"voltagePhase": 4}`, `{"voltagePhase": 0}`, `{"voltagePhase": "2"}` or no `voltagePhase`
- **THEN** the response is HTTP 400 and the voltage phase and every reading stay unchanged

### Requirement: Changing the voltage phase re-arms CT polarity detection
When the voltage phase changes, the device SHALL, once the new value is persisted and applied and under the channel lock, re-arm CT polarity detection on every active channel whose rotation changes, which is every active channel that is not split-phase 240 V, channel 0 included: detection armed, vote and conducting-read counters zeroed, and a priority read requested for multiplexed channels. If the channel lock cannot be taken within its timeout, the next reading SHALL perform the same re-arm. Inactive and split-phase channels SHALL NOT be armed. The re-arm SHALL NOT depend on the channel role: the vote sees the rotated active power before any load or PV clamp, so a bidirectional channel that exports while the voltage phase changes can flip its `reverse` (design D4). The device SHALL log the old and new value and the number of channels re-armed.

#### Scenario: Active non-split channels re-armed
- **WHEN** the voltage phase changes from 1 to 2 on a meter with channels 0 and 5 active at phase 1, channel 6 active at split-phase 240 V and channel 7 inactive
- **THEN** detection is armed on channels 0 and 5 only, and the log reports 2 channels re-armed

#### Scenario: Right frame confirms the CTs
- **WHEN** the new voltage phase makes every armed channel read positive active power while conducting
- **THEN** no `reverse` flag changes

#### Scenario: Wrong frame flips and recovers
- **WHEN** a wrong voltage phase makes an armed channel that conducts in the import direction read negative active power for the vote threshold, and the right value is set afterwards while it still imports
- **THEN** the channel's `reverse` flips and is persisted, and after the right value is set the channel is re-armed and flips back

### Requirement: Channel 0 cannot be split-phase 240 V
Channel 0's reading supplies V1, the voltage every channel is integrated against, so the device SHALL refuse `PHASE_SPLIT_240` for channel 0 on every write path (REST, web UI, `channels` shadow) and SHALL coerce a stored channel 0 value of `PHASE_SPLIT_240` to `PHASE_1` at load with a warning. Channels other than 0 SHALL keep accepting `PHASE_SPLIT_240`.

#### Scenario: Write refused
- **WHEN** a `channels` delta or a REST channel update sets channel 0's phase to 4
- **THEN** the write is refused with a warning and channel 0 keeps its phase

#### Scenario: Stored value coerced
- **WHEN** channel 0's stored phase is 4 at boot
- **THEN** channel 0 loads as phase 1 with a warning, and a missing voltage phase migrates from that coerced value

### Requirement: Waveform capture reports the voltage phase
The waveform capture JSON SHALL report `voltagePhase` from the device voltage phase setting, `currentPhase` from the captured channel's phase, and `phaseShiftDegrees` as `angle(currentPhase) - angle(voltagePhase)` when the channel is off-phase (its phase is 1..3 and differs from the voltage phase) and 0 otherwise. `reverse` SHALL NOT enter the shift.

#### Scenario: Channel 0 off the voltage line
- **WHEN** channel 0 at phase 1 is captured with voltage phase 2
- **THEN** the JSON reports `voltagePhase: 2`, `currentPhase: 1` and `phaseShiftDegrees: 120`

#### Scenario: Split-phase channel never shifted
- **WHEN** a split-phase 240 V channel is captured with voltage phase 2
- **THEN** `phaseShiftDegrees` is 0

#### Scenario: Channel on the voltage phase
- **WHEN** a channel at phase 3 is captured with voltage phase 3
- **THEN** `phaseShiftDegrees` is 0

### Requirement: Web UI channel page uses the voltage phase as its base
The channel configuration page SHALL read the voltage phase from the device and use it, not channel 0's phase, as the base for deciding whether the install is three-phase and for the live phase preview. The page SHALL show the voltage phase as the phase of the device's own L wire in a selector that sets it, asking for confirmation with a warning that the change re-runs the reversed-CT detection on every active channel. Channel 0 SHALL get the same phase preview as every other channel. If the voltage phase cannot be read, the page SHALL show it as unavailable and hide the phase previews instead of assuming a base. Channel 0's phase selector SHALL offer phases 1 to 3 only.

#### Scenario: Voltage phase shown
- **WHEN** the channel page loads on a device with voltage phase 3
- **THEN** the voltage phase selector above the channel columns shows 3

#### Scenario: Voltage phase set from the page
- **WHEN** the user picks 2 in the voltage phase selector and confirms the warning
- **THEN** the page PUTs voltage phase 2, shows the stored value, and re-reads the channel configuration

#### Scenario: Voltage phase change cancelled
- **WHEN** the user picks another value and cancels the warning
- **THEN** nothing is sent and the selector returns to the stored value

#### Scenario: Channel 0 preview on an off-line CT
- **WHEN** channel 0 is at phase 1 under load on a device with voltage phase 2
- **THEN** the page shows channel 0's candidates for phases 1, 2 and 3 instead of a "voltage reference" note

#### Scenario: Voltage phase unavailable
- **WHEN** the voltage phase request fails
- **THEN** the voltage phase is shown as unavailable, no phase preview is shown and the rest of the page works

### Requirement: Three-phase supply without neutral
The device SHALL keep a no-neutral setting, persisted as NVS key `no_neutral` (bool) in `ade7953_ns`, absent meaning off. When on, the meter's L is on the voltage phase and its N on the line that lags it (L1-L2, L2-L3, L3-L1), so V1 is that pair's line-to-line voltage. The setting SHALL be written together with the voltage phase, by the same setter and under the same rules (refused before the boot load, persisted before applied, no-op when unchanged). Turning it on SHALL be refused while any active channel is split-phase 240 V. A change SHALL re-arm CT polarity detection as a voltage phase change does. A factory reset SHALL remove it, and so SHALL a restore of a backup without it.

#### Scenario: Setting stored with the voltage phase
- **WHEN** the voltage phase is set to 3 with no neutral on a device at 1 without it
- **THEN** the device stores both, applies them from the next reading, and reports both after a reboot

#### Scenario: Split-phase channel blocks it
- **WHEN** no neutral is set on while channel 4 is active at split-phase 240 V
- **THEN** the device refuses it and nothing changes

### Requirement: Line current channels
Each channel SHALL carry a `lineCurrent` flag (NVS key `line_<n>`, absent meaning off), optional in the channel JSON both ways: a write without it keeps the stored value. With no neutral on, a channel with `lineCurrent` SHALL be measured against the line-to-neutral voltage of its line: its energy pair, apparent energy and voltage SHALL be scaled by 1/√3 and the pair rotated by -30 degrees right after the energy registers are read, and every published value SHALL follow. The device voltage SHALL stay V1. Every other channel, and every channel while no neutral is off, SHALL read exactly as before. With no neutral on, no write SHALL leave a channel active at split-phase 240 V, and a change of an active channel's `lineCurrent` SHALL re-arm its CT polarity detection like a phase change.

#### Scenario: Grid line on a 3x230 V office
- **WHEN** no neutral is on with voltage phase 3, grid CTs with `lineCurrent` on phases 3, 1 and 2, and the building draws 754 W at -480 var
- **THEN** the three channels sum to about 754 W and -480 var, each with its own capacitive power factor, and the device voltage stays about 236 V

#### Scenario: Load between two lines unchanged
- **WHEN** no neutral is on and a single-phase load without `lineCurrent` sits between L1 and L2 (phase 1)
- **THEN** its readings are those the same load gives with no neutral off

#### Scenario: Off reads as before
- **WHEN** no neutral is off and a channel has `lineCurrent` set
- **THEN** the channel reads exactly as a channel without it

### Requirement: Web UI for the supply without neutral
The setup page SHALL offer the setting as a single switch inside the three-phase supply choice, with no new step. While it is on, the voltage phase choice and single-phase circuits SHALL show line pairs (L1-L2, L2-L3, L3-L1). Three-phase circuits SHALL be saved with `lineCurrent` on their channels and single-phase circuits with it off, whatever the supply. The channel page SHALL show the same switch next to the voltage phase, and while it is on each channel's phase select SHALL offer the three lines (`lineCurrent` on) and the three pairs (`lineCurrent` off) instead of phases and split-phase 240 V.

#### Scenario: Setup with no neutral
- **WHEN** the installer picks three-phase, turns on "No neutral (3×230 V)", picks the pair L3-L1 and adds a three-phase grid circuit and a single-phase load on L1-L2
- **THEN** the device stores voltage phase 3 with no neutral, the grid channels with `lineCurrent` on phases 1 to 3, and the load on phase 1 without it

