# Configuration

The clock exposes its configuration through the serial console. This keeps Wi‑Fi credentials and display preferences out of the firmware binary and lets you reconfigure the device in place.

## Wi‑Fi

```text
wifi <ssid> [<password>]
```

- Stores the SSID and optional password persistently.
- If a network is open, the firmware will probe common captive-portal URLs as part of the connection check.
- Password-protected networks are skipped for the portal probe.

## Hostname

```text
hostname <name>
```

Set the device hostname. If no name is provided, the firmware resets the value to the default `pico-clock` hostname.

## MAC randomization

```text
macrandom on|off
```

When `on`, the firmware replaces the Wi-Fi MAC with a random address before connecting. The address has the locally administered bit set and the multicast bit clear, so it cannot collide with factory-assigned MACs of other devices. It is generated once per boot. The default is `on`; `macrandom` with no argument restores the default. Changes apply on the next boot.

Older configuration formats are not loaded. After upgrading from an older format, re-enter Wi-Fi credentials and other settings.

## Date display mode

```text
date on|auto|off
```

- `on`: always show the date beneath the time.
- `auto`: only show the date around midnight.
- `off`: keep the traditional time-only display.

## Example session

```text
wifi OfficeWiFi mypassword
hostname kitchen-clock
date auto
```

After saving these settings, reboot the device or restart the networking flow to apply them.

Use `status` to inspect the saved configuration and `help` to list the available serial commands.
