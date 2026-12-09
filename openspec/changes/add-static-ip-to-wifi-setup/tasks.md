## 1. Setup-page static IP request

- [x] 1.1 Host-tested setup defaults and safety policy in `lib/wifi_provisioning` (subnet default, DNS from gateway, `fallbackToDhcp` forced on)
- [x] 1.2 Optional collapsed **Advanced: static IP** block in `wifi-setup.html`
- [x] 1.3 Credentials endpoint accepts `useStaticIp` plus the static fields, validates them through the existing network-configuration validation, and queues the config with the credentials
- [x] 1.4 WiFi task saves and applies the config only after the credential write succeeds, before the first association attempt
- [x] 1.5 Swagger and setup manual updated
- [x] 1.6 The credential handoff rejects malformed or concurrent submissions, and static setup resets per-boot health state and moves an overlapping setup AP before applying the address

## 2. Verification

- [x] 2.1 `pio test -e native` from WSL
- [x] 2.2 `uv run --locked pytest utils/tests`
- [x] 2.3 `pio run` for `esp32s3-dev`, `esp32s3-prod`, `esp32s3-dev-pro`, `esp32s3-prod-pro`
- [x] 2.4 Code-review and simplification agents on the branch diff; findings triaged
- [ ] 2.5 Dev-device e2e: static IP provisioning, wrong-subnet fallback to DHCP, DHCP path unchanged (exact steps in the PR)