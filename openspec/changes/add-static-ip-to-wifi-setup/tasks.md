## 1. Setup-page static IP request

- [x] 1.1 Host-tested setup defaults and safety policy in `lib/wifi_provisioning` (subnet default, DNS from gateway, `fallbackToDhcp` forced on)
- [x] 1.2 Optional collapsed **Advanced: static IP** block in `wifi-setup.html`
- [x] 1.3 Credentials endpoint accepts `useStaticIp` plus the static fields, validates them through the existing network-configuration validation, and queues the config with the credentials
- [x] 1.4 WiFi task saves and applies the config only after the credential write succeeds, before the first association attempt
- [x] 1.5 Swagger and setup manual updated
- [x] 1.6 The credential handoff rejects malformed or concurrent submissions, and static setup resets per-boot health state and moves an overlapping setup AP before applying the address

## 2. Ethernet static IP in the same request (Home Pro)

- [x] 2.1 Shared static-IP field parsing for the WiFi and Ethernet blocks
- [x] 2.2 Host-tested decision for a request that carries an Ethernet block (`decideEthernetSetup`)
- [x] 2.3 Credentials endpoint validates the `ethernet` block with `CustomEth` before queuing credentials, saves it after, then restarts
- [x] 2.4 `ethernetAvailable` in the setup device info and an Ethernet advanced section on the setup page, shown on products with Ethernet only
- [x] 2.5 Swagger and setup manual updated

## 3. Verification

- [x] 3.1 `pio test -e native` from WSL
- [x] 3.2 `uv run --locked pytest utils/tests`
- [x] 3.3 `pio run` for `esp32s3-dev`, `esp32s3-prod`, `esp32s3-dev-pro`, `esp32s3-prod-pro`
- [x] 3.4 Code-review and simplification agents on the branch diff; findings triaged
- [x] 3.5 Dev-device e2e on the Home Pro (Ethernet, 2.9.1 dev build) and Home through the authenticated twin of the endpoint: 13 invalid `ethernet` blocks return 400 with nothing saved and no restart; a static block is stored and applied after one restart with the WiFi credentials already persisted; an explicit DHCP block clears it; a request without the block does not restart; the Home refuses the block with 400
- [x] 3.6 The real `wifi-setup.html` served by the Home Pro driven in headless Chrome: the Ethernet section shows on the Pro and stays hidden on the Home, a closed section sends no `ethernet` key, an empty field is refused client-side, a filled section sends the block, and the submission moved the Pro to the static address after its restart
- [x] 3.7 Through the real setup SoftAP on a factory-reset Home Pro with the cable unplugged: the Ethernet block through the open route (5 invalid blocks refused with 400, a static block accepted from the real page), the static address live on the wire after the restart, and the open route closed again (401) once provisioned. A wired-commissioned Pro keeps its AP behind full auth, so the open route never opens there
- [x] 3.8 WiFi side with a real SSID on the Home Pro through the setup page: a static IP associates on the first attempt (`Static IP configured` logged before `Starting WiFi association attempt`, config stored with `fallbackToDhcp = true`, no restart), and the DHCP path leaves the stored configuration unchanged with no restart
- [ ] 3.9 Wrong-subnet fallback to DHCP on a WiFi-only device. Not reproducible on a wired Pro: the internet probe follows the Ethernet default route, so the check passes and recovery never fires
