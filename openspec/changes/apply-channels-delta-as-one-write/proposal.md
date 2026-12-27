## Why

A `channels` delta that changes the role of a whole group is refused on every channel: each one is validated against its siblings as they still are, so the first fails on the second and the second on the first. When one of the channels is also being switched on, part of the delta applies and the rest does not. The local bulk route (`PUT /api/v1/ade7953/channels`) has validated against the end state since 2.9.0, but only for the web server task.

## What Changes

- A `channels` delta is written as one change: each channel is validated on its own, then the group rule is checked on the configuration the whole delta leads to.
- A channel that cannot stand there keeps its current configuration, and so do the ones that relied on it. A group changes role whole or not at all; unrelated channels of the same delta are still applied. Not all-or-nothing, because the ack clears the whole delta: one bad field would lose every change queued while the device was offline.
- One group rule for every write path: active channels with the same group label have the same role. An inactive channel is no longer checked against its group when it is written, a channel that keeps its state, label and role is not either, and switching one on through `PATCH /api/v1/ade7953/channel` now is.
- The check and the write are one step for the web server and MQTT tasks, so two writes at the same time cannot split a group.
- A blocked write that would disable channel 0 no longer reports a role change, which reset the channel's energy and history.

## Capabilities

### Modified Capabilities
- `iot-device-shadows`: ADDED "A channels delta applies as one write".

## Impact

- `source/lib/channel_groups` (new, host-tested), `source/src/ade7953.cpp`, `source/src/shadow.cpp`.
- No change to the shadow, REST or MQTT formats.
