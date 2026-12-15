## Why

Field case, 2026-12-08: a customer network accepts WiFi association but its DHCP never leases an address to new clients. The setup page only asks for SSID and password, so the device can never get on the network. The static IPv4 fields exist only in the Configuration page, reachable after the device is already online; the workaround was a phone hotspot with the same SSID to get in and set the static IP.

## What Changes

- The WiFi setup page gains a collapsed **Advanced: static IP** section: IP address, subnet mask (default `255.255.255.0`), gateway, optional DNS (defaults to the gateway). DHCP stays the default.
- `POST /api/v1/network/wifi/credentials` accepts an optional `useStaticIp` block. It is validated with the existing network-configuration validation, then saved into the existing `WifiConfiguration` in NVS together with the credentials, and applied before the first association attempt.
- A static IP set during setup always keeps `fallbackToDhcp = true`. The boot-fail backstop is unchanged. A failed provisioning attempt still returns to the setup AP.
- On products with Ethernet (Home Pro) the same request accepts an optional `ethernet` block with the same fields, so a wired-only network without DHCP can be provisioned during setup too. It is validated by the Ethernet configuration module and saved into `EthConfiguration`. Ethernet addressing is applied at boot, so this is the one setup path that restarts the device. A product without Ethernet refuses the block.
- Swagger and the setup manual cover the new fields.

## Capabilities

### Modified Capabilities
- `wifi-provisioning`: the setup page can supply a static IPv4 configuration for the first association attempt, with DHCP auto-recovery always on, and on products with Ethernet a static IPv4 configuration for the Ethernet port.