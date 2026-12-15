## MODIFIED Requirements

### Requirement: Credential changes do not restart the device

Changing the WiFi SSID or password SHALL apply without a restart. Changing the static IP configuration from the Configuration page SHALL continue to require a restart. A static IP submitted with the WiFi credentials during initial setup SHALL be applied without a restart, before the first association attempt, while the STA is disconnected for the credential update.

#### Scenario: SSID change from the UI

- **WHEN** the user submits new WiFi credentials
- **THEN** the device associates to the new network without restarting, and reports the outcome through a status endpoint

### Requirement: New credentials can always be stored, including on a device that cannot associate

Submitting credentials SHALL store them regardless of the current association state. A device that cannot reach its network is precisely the device whose credentials need correcting, so the retry activity of that state SHALL NOT block the write.

#### Scenario: Correcting credentials on a device in AP-assist

- **WHEN** the user submits new credentials to a device that is repeatedly failing to associate
- **THEN** any association in flight is stopped first so the driver accepts the write, and the new credentials are stored and attempted

#### Scenario: The driver rejects the write

- **WHEN** the credential write is refused by the WiFi driver
- **THEN** the failure is retried once, and if it still fails the device SHALL report it through the status endpoint rather than leaving the caller with the success response the request already received

#### Scenario: Static IP change

- **WHEN** the user changes the static IP configuration from the Configuration page
- **THEN** the device persists it and restarts to apply it, because reconfiguring a live netif races lwIP

## ADDED Requirements

### Requirement: The setup page can provision a static IPv4 address

The WiFi setup page SHALL offer an optional, collapsed static-IP section. When it is not used, DHCP SHALL remain the default and the stored network configuration SHALL NOT change. When it is used, the submitted address SHALL be validated by the same rules as the Configuration page, persisted in the existing `WifiConfiguration`, and applied before the first association attempt. The device SHALL keep DHCP auto-recovery enabled for a static IP set during setup, and the existing boot-fail backstop SHALL remain unchanged.

#### Scenario: Static IP submitted during setup

- **WHEN** an installer opens the advanced section and submits valid IP, subnet and gateway values with the WiFi credentials
- **THEN** the configuration is stored with `useStaticIp = true` and `fallbackToDhcp = true`, and the first association attempt uses that address

#### Scenario: Advanced section left collapsed

- **WHEN** the installer submits WiFi credentials without opening the static-IP section
- **THEN** the request carries `useStaticIp = false`, the device uses DHCP, and the stored network configuration is not modified

#### Scenario: Invalid static IP submitted during setup

- **WHEN** the static-IP block has an invalid IP, gateway or subnet
- **THEN** the request is rejected with 400 and neither the credentials nor the network configuration are saved

#### Scenario: Static IP overlaps the setup AP subnet

- **WHEN** the submitted static IP shares a subnet with the live setup SoftAP
- **THEN** the SoftAP is torn down before the static address is applied and re-raised on a non-overlapping subnet, or remains down if no safe subnet is available

#### Scenario: Static IP fails to reach the network

- **WHEN** a static IP set during setup cannot reach the network
- **THEN** DHCP auto-recovery and the boot-fail backstop can both return the device to DHCP, and a failed association returns to the setup AP as before

### Requirement: The setup page can provision a static IPv4 address for the Ethernet port

On products with Ethernet, the setup request SHALL accept an optional `ethernet` block carrying `useStaticIp` and the same address fields. It SHALL be validated by the Ethernet configuration module before the WiFi credentials are queued, so a bad block saves nothing. A block with `useStaticIp = false` SHALL clear a stored static Ethernet address. Without the block the stored Ethernet configuration SHALL NOT change. A product without Ethernet SHALL refuse the block with 400 instead of ignoring it.

#### Scenario: Ethernet static IP submitted during setup

- **WHEN** an installer on a Home Pro opens the Ethernet advanced section and submits valid IP, subnet and gateway with the WiFi credentials
- **THEN** the Ethernet configuration is stored with `useStaticIp = true` and the device restarts to apply it

#### Scenario: Invalid Ethernet block

- **WHEN** the `ethernet` block has an invalid address or is not an object
- **THEN** the request is rejected with 400 and neither the WiFi credentials nor the Ethernet configuration are saved

#### Scenario: Ethernet block on a product without Ethernet

- **WHEN** the request carries an `ethernet` block on a Home
- **THEN** it is rejected with 400 and nothing is saved
