## Choice of the library

| Library | Sends again by itself | Why not |
|---|---|---|
| **espMqttClient** | yes, also after a reconnect, and reports every confirmation | chosen |
| esp-mqtt (ESP-IDF) | only for 30 seconds, then drops the message without saying so; fixed in the prebuilt core | loses data in a longer outage |
| PsychicMqttClient | as esp-mqtt, which it wraps | archived project |
| coreMQTT (AWS) | keeps track of the confirmations, the resend is up to us | more code of ours |
| arduino-mqtt, ArduinoMqttClient | no | same |
| pubsubclient3 | no: it receives the confirmation and ignores it | needs a change upstream |
| our own | - | a solved protocol to write and maintain, on meters already in the field |

All of them keep the messages in RAM, so the offline energy buffer on flash is still needed.

## Decisions

- **One QoS 1 message in flight at a time.** AWS does not guarantee the order of the confirmations.
- **A limit on the resends.** A message that the broker refuses by closing the connection cannot keep a meter offline.
- **Packets in PSRAM**, through a small patch of the library, so that a publish needs no internal heap for them.
- **The wrapper always hands over the whole payload.** Version 1.7.3 writes one byte past its transmit buffer when it sends 16 KB or more in pieces (found by the address sanitizer).
- **A task ends on its own.** Switching a client off no longer deletes its task while it is connecting.

## Cost

About 1.5 KB of internal heap less than before (Home 22.8% free against 23.3%, Home Pro 17.6% against 18.1%). The largest free block is not smaller.
