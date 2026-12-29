## ADDED Requirements

### Requirement: Secrets in MQTT credentials
The `secret` resolver SHALL also expand for the `mqtt` module, whose only templated fields are the connect `username` and `password`, under the same name, target binding, MAC and placeholder limits as for `http`. No other field of an `mqtt` request SHALL be expanded.

#### Scenario: Password from the store
- **WHEN** `mqtt_publish` carries `password: "${secret:broker}"` and the secret is bound to that broker and port
- **THEN** the broker receives the stored value and no log or result holds it

#### Scenario: Secret of another target
- **WHEN** the secret is bound to another address or port
- **THEN** the request is `REJECTED` with `SECRET_TARGET_MISMATCH` and no socket opens

## MODIFIED Requirements

### Requirement: Secret resolver in the template expansion stage
The firmware SHALL provide one resolver named `secret`, marked sensitive, for the template expansion stage of the `gateway-modules` capability, and SHALL NOT parse placeholders anywhere else. It SHALL reach the engine only through the per-call resolver chain: the one-shot command adapter SHALL pass the `secret` resolver alone, and the collector of add-lan-collector SHALL append it to its own chain when it expands a job step. It SHALL never be registered globally; only its result scrub is registered, with the executor. `${secret:<name>}` SHALL follow the engine grammar unchanged: `<name>` is the engine `arg`, up to 3 chained encodings (`|url`, `|json`, `|b64`) apply left to right, `$${` produces a literal `${` with no lookup, a malformed placeholder or an unknown encoding is `REJECTED` with `BAD_TEMPLATE`, and untemplated fields (header names, `method`, `body_b64`, `payload_b64`, Modbus fields, tunnel args) are taken literally without lookup. A missing `arg` (`${secret}`) fails the name rule. The resolver SHALL use the request context the executor passes (module, target IPv4, effective port as the executor resolved it, e.g. the op defaults 80 for `http_request`, 443 for `https_request` and 1883 for `mqtt_publish`) and SHALL resolve only when the module is `http`, `https` or `mqtt`, whether the request comes from a one-shot op (`http_request`, `https_request`, `mqtt_publish`) or a collector step, and the target equals the slot's bound target. A `secret` placeholder SHALL NOT appear in an HTTP path, which is matched against write grants and sent in the request line, so a refusal there would reveal the value: a path whose expansion is sensitive SHALL be `REJECTED` with `BAD_TEMPLATE` before any socket opens (header values and the body are the places for credentials). It SHALL fail, in this order, with these resolver-supplied reasonCodes, all `REJECTED` before any socket opens: an `arg` that does not match the secret name rule is `BAD_TEMPLATE`; a 9th `secret` placeholder in one request is `BAD_TEMPLATE`; any other module (in practice the templated `tcp` text `payload`) is `SECRET_MODULE_NOT_ALLOWED`; an unknown name is `SECRET_NOT_FOUND`; an IP or port mismatch is `SECRET_TARGET_MISMATCH`. The target MAC is not the resolver's concern: the executor applies `Target MAC binding` to the request (next requirement). Resolved values SHALL NOT be re-scanned. The engine's post-expansion limit check (path rules, header value rules, 5760-byte single-send limit) applies to the expanded request and fails with `BAD_ARGS` and a fixed description. One-shot commands and the scheduled jobs of add-lan-collector SHALL reach secrets only through this resolver.

#### Scenario: Form login with an encoded password
- **WHEN** an `http_request` to the bound `192.168.1.50:80` has body `user=admin&pass=${secret:xweb_admin|url}` and the value is `a&b c`
- **THEN** the target receives `user=admin&pass=a%26b%20c`

#### Scenario: Basic auth header
- **WHEN** a header value is `Basic ${secret:meter_basic|b64}` and the value is `admin:pw`
- **THEN** the target receives `Authorization: Basic YWRtaW46cHc=`

#### Scenario: Chained encodings
- **WHEN** a body to the bound target contains `${secret:xweb_admin|url|b64}` and the value is `a b`
- **THEN** the target receives `YSUyMGI=` (base64 of `a%20b`)

#### Scenario: Secret in a raw TCP payload
- **WHEN** a `tcp_request` or a collector `tcp` step to the bound `192.168.1.50:80` has text `payload` `${secret:xweb_admin}`
- **THEN** the request is `REJECTED` with `SECRET_MODULE_NOT_ALLOWED`, no socket opens and no value is read from NVS

#### Scenario: Untemplated field sent literally
- **WHEN** an `http_request` `body_b64` decodes to bytes containing `${secret:xweb_admin}`, or a header name contains it
- **THEN** those bytes are sent unchanged and no secret is looked up

#### Scenario: Escaped placeholder
- **WHEN** a body contains `$${secret:xweb_admin}`
- **THEN** the target receives the literal text `${secret:xweb_admin}` and no secret is looked up

#### Scenario: Malformed placeholder
- **WHEN** a path contains `${secret:xweb_admin|hex}`, `${secret:xweb_admin` or `${secret:XWEB}`
- **THEN** the request is `REJECTED` with `BAD_TEMPLATE` and no socket opens

#### Scenario: Too many secret placeholders
- **WHEN** one request contains 9 `secret` placeholders
- **THEN** the request is `REJECTED` with `BAD_TEMPLATE`

#### Scenario: Expansion exceeds the send limit
- **WHEN** a request of 5600 bytes before expansion grows past 5760 bytes after expanding a 256-byte value with `|url`
- **THEN** the device rejects it with `BAD_ARGS` and sends nothing

#### Scenario: Value containing a token is not re-expanded
- **WHEN** a stored value is the literal text `${secret:other}`
- **THEN** the target receives that text unchanged

### Requirement: Secrets expand only toward their bound target
A `secret` placeholder SHALL expand only when the module is `http`, `https` or `mqtt` and the target IPv4 and effective port from the resolver context (after op defaults, 80 for `http_request`, 443 for `https_request`, 1883 for `mqtt_publish`) equal the slot's bound target exactly. The check SHALL run inside the resolver on the same parse that performs the expansion. Any IP or port mismatch SHALL reject the whole request with `SECRET_TARGET_MISMATCH` before any connection, naming the secret but not its target or value. Because DHCP renumbering can hand the bound IP to another host, every request that expands a secret SHALL then follow `gateway-modules` `Target MAC binding`, whatever its access class (a GET with a Basic or token header included), with the `mac` the request carries (the one-shot `mac` argument or the collector job target): an on-link request without `mac` SHALL be `REJECTED` with `SECRET_TARGET_MISMATCH` and reason_detail `MAC_REQUIRED` after expansion and before any socket opens; a request carrying `mac` to an off-link target SHALL be `REJECTED` with `SECRET_TARGET_MISMATCH` and `TARGET_MAC_CHANGED` before any socket opens; with `mac` on an on-link target the executor SHALL compare it once with the ARP entry after the TCP connect and before the first byte (for `https` before the ClientHello) and refuse a missing or different entry with `SECRET_TARGET_MISMATCH` and `TARGET_MAC_CHANGED`, sending no byte and zeroizing the expanded buffer. These reasonCodes apply when the request needs a MAC only because it expands a secret; a request that also needs it as a write keeps the `WRITE_NOT_ALLOWED` code of `Target MAC binding`. A routed (off-link) target matches by IP and port only, an accepted residual. On-link status is decided at run time, never at set time.

#### Scenario: Same IP, other port
- **WHEN** `xweb_admin` is bound to `192.168.1.50:80` and an `http_request` to `192.168.1.50:8080` references it
- **THEN** the device rejects it with `SECRET_TARGET_MISMATCH` and opens no connection

#### Scenario: Default port matches
- **WHEN** an `http_request` without `port` targets `192.168.1.50`, carries the XWEB MAC and references `xweb_admin` bound to port 80
- **THEN** the token expands, and the request is sent once the ARP compare matches that MAC

#### Scenario: Attempt to send a secret elsewhere
- **WHEN** an `http_request` to `192.168.1.99:80` references `xweb_admin`
- **THEN** the device rejects it with `SECRET_TARGET_MISMATCH`

#### Scenario: Renumbered target on a polled GET
- **WHEN** `meter_basic` is bound to `192.168.1.60:80`, the meter is renumbered by DHCP and a host with MAC `00:aa:bb:cc:dd:ee` takes `192.168.1.60`, and an `http_request` GET (one-shot or collector step) to `192.168.1.60:80` carrying `mac` `00:11:22:33:44:55` has `Authorization: Basic ${secret:meter_basic|b64}`
- **THEN** the device connects, finds the different ARP entry, publishes `REJECTED` with `SECRET_TARGET_MISMATCH` and `TARGET_MAC_CHANGED`, and sends no byte, so the credential never reaches the new host

#### Scenario: On-link request without a MAC
- **WHEN** a request to on-link `192.168.1.60:80` without `mac` references `meter_basic`
- **THEN** the request is `REJECTED` with `SECRET_TARGET_MISMATCH` and `MAC_REQUIRED`, and no socket opens

#### Scenario: Routed target without a MAC
- **WHEN** `site_api` is bound to `10.20.0.5:80`, the device reaches `10.20.0.5` through its default gateway and the request carries no `mac`
- **THEN** the token expands on IP and port matching alone

#### Scenario: Request MAC toward a routed target
- **WHEN** a subnet change makes the target off-link and a request referencing a secret still carries `mac`
- **THEN** the request is `REJECTED` with `SECRET_TARGET_MISMATCH` and `TARGET_MAC_CHANGED` before any socket opens

#### Scenario: HTTPS on the bound port
- **WHEN** `meter_token` is bound to `192.168.1.70:443` and an enabled `https_request` without `port` to `192.168.1.70`, carrying its MAC, references it
- **THEN** the placeholder expands inside the TLS plaintext, after the ARP compare passed before the ClientHello
