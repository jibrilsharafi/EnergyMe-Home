## 1. Pure logic (`source/lib/channel_groups`)

- [x] 1.1 The group rule and the settle of a write against its end state, with Unity tests in `test_channel_groups`

## 2. Firmware

- [x] 2.1 One group rule for the single, bulk and shadow writes; one write at a time between the web server and MQTT tasks
- [x] 2.2 `channels` delta written as one change
- [ ] 2.3 `pio run` for `esp32s3-dev` and `esp32s3-dev-pro`, full `pio test -e native`

## 3. Bench (dev Home meter, through the `channels` shadow)

- [ ] 3.1 A group changes role, and back
- [ ] 3.2 A channel switched on with the group's new role in one delta
- [ ] 3.3 One channel of the group with an invalid phase and a new label on another channel: the group stays, the label applies
- [ ] 3.4 `PUT /api/v1/ade7953/channels` and `PATCH /api/v1/ade7953/channel` still accept and refuse as before
