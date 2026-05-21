# hp-consumer-fan

Linux hwmon kernel module for fan control on HP consumer laptops whose
EC firmware exposes a usable direct PWM register but whose BIOS+WMI
surface refuses to expose `pwm1` to userspace.

Started as `hp-15s-fan` for board 8A20 (HP Laptop 15s-fq5xxx). Now
structured as a multi-board driver: each supported HP model contributes
a `struct hp_board_info` row + DMI match.

See [`docs/board-classification.md`](docs/board-classification.md) for
the full survey of HP consumer laptops we've evaluated — including the
ones whose EC firmware refuses every userspace fan-control path
(documented but deliberately NOT in this driver's DMI table so it stays
out of their way).

## Supported boards

| board | model | unlock | PWM register | RPM telemetry |
|---|---|---|---|---|
| `8A20` | HP Laptop 15s-fq5xxx | `EC[0x2C] = 0x08` | `EC[0x2E]` period byte | `EC[0xB0/B1]` tach period |

## Why this exists

The 15s-fq5xxx is the canonical case: `hp-wmi` registers a `pwm1_enable`
hwmon node, but the underlying WMI BIOS method on F.22 refuses every
write. The existing NBFC profile (`HP Laptop 15s-fq5xxx.json`, Author:
CarlosGS) targets the `EC[0xF4]` SFAN register with values 0x33..0x40 —
but on F.22 those writes are silently ignored. Verified empirically:
applying the existing profile and stress-loading the CPU produced no
fan ramp, and the laptop thermal-shutdown.

The real surface is in EC RAM:

| EC offset | Purpose |
|---|---|
| `0x2C` | Unlock register: write `0x08` to take manual control; `0xFF` to release back to BIOS curve |
| `0x2E` | PWM period byte: smaller = faster fan. `RPM ≈ 9300 / period` |
| `0x58` | CPU temperature in °C (direct decimal) |
| `0xB0` / `0xB1` | Fan tach period (low/high). `RPM = 480000 / period` |
| `0xF4` | BIOS "fan state hint": `0x00`=auto, `0x02`=off. Other values are no-ops |

Cross-referenced against the `15s-eq2xxx` / `15s-eq3xxx` sibling NBFC
profiles, both of which use the same `EC[0x2C]` unlock pattern with
slightly different magic values (0x08 vs 0x14). Both work on the 8A20;
0x08 gave the widest proportional range in testing.

## What this driver provides

`/sys/class/hwmon/hwmonN/` with:

| Node | Direction | Behavior |
|---|---|---|
| `pwm1` | RW | 0..255 PWM. 0 = re-lock + SFAN_OFF (BIOS holds fan off); 1..255 = unlock + period write |
| `pwm1_enable` | RW | `0`=full off, `1`=manual (we own PWM), `2`=auto (BIOS owns) |
| `fan1_input` | R | RPM via EC tach period |
| `temp1_input` | R | CPU temp in millidegrees C from EC[0x58] |

hwmon `name` is `hp_consumer_fan`.

DMI-matched against the supported-board table. Adding a new HP board is
data-only: append a `struct hp_board_info` entry and a matching
`dmi_system_id` in the driver. See
[`docs/board-classification.md`](docs/board-classification.md) for the
required research / bench validation before merging a new entry.

## Working under Secure Boot

This driver uses the kernel's `acpi_ec_read` / `acpi_ec_write`
internals, which are NOT blocked by Lockdown LSM (only userspace
`/dev/port` and `iopl` are). So once the module is signed (via DKMS +
the user's MOK), it loads and works under `lockdown=integrity` with
Secure Boot on — no firmware toggle required.

## Status — needs per-board hardware validation

Each entry needs:

- DSDT disassembly to confirm the EC field map
- Cross-reference with the matching NBFC profile (if one exists)
- Bench validation: PWM sweep + RPM response + thermal headroom

The 8A20 entry is the only one currently bench-validated.

## Building

```bash
make                # builds against the running kernel's headers
sudo make install   # installs to /lib/modules/<rel>/extra
sudo modprobe hp-consumer-fan
```

DKMS:

```bash
sudo dkms add .
sudo dkms install hp-consumer-fan/0.2.0
```

## License

GPL-2.0.
