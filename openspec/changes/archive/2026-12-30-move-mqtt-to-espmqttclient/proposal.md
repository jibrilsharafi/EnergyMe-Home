## Why

PubSubClient, last released in 2020, can only publish at QoS 0: a message written just before the link dropped counted as sent and was lost. Energy was protected by a custom probe (a ping after each publish, #317) that sat in front of every MQTT byte; power, grid and the rest had nothing (#318).

## What Changes

- The cloud client moves to [espMqttClient](https://github.com/bertmelis/espMqttClient) 1.7.3 (#361). Power, grid, energy, statistics, system info, crash and collector messages go at QoS 1: they count as delivered only when the broker confirms them, and are sent again after a reconnect. Logs, alarms, shadows, commands, jobs and tunnel stay at QoS 0.
- The local broker client (`CustomMqtt`) moves to the same library, still at QoS 0 (#362). Same settings, topic and payload.
- `lib/reliable_mqtt` wraps the library and is tested on the host. The ping probe, PubSubClient and StreamUtils are gone.
- Inbound messages can be up to 32 KB instead of 9.

## Capabilities

### Modified Capabilities

- `crash-reporting`: a record that the broker refuses again and again waits for the next boot

Other specs changed only in the wording (`iot-commands`, `iot-device-shadows`, `lan-gateway`).

## Impact

- `source/src/mqtt.cpp`, `source/src/custommqtt.cpp`, `source/lib/reliable_mqtt/`, `source/utils/patches/espMqttClient.patch`
- Duplicates are possible: a message whose confirmation is lost with the link is sent again. The cloud already merges them by timestamp.
