# hp-15s-fan

Linux hwmon kernel module for fan control on HP Laptop 15s-fq5xxx
(board 8A20, AMI BIOS F.22+).

This board's fan-control surface isn't exposed by `hp-wmi` (every
write to `pwm1_enable` returns `-EINVAL` on this firmware) and the
upstream NBFC profile uses a register set that has no effect on
F.22 firmware. This driver implements the actual two-register
protocol that does work, reverse-engineered against this exact
device.

## Why this exists

`hp-wmi` registers a `pwm1_enable` hwmon node on this board, but
the underlying WMI BIOS method on F.22 refuses every write. The
existing NBFC profile (`HP Laptop 15s-fq5xxx.json`, Author:
CarlosGS) targets the EC[0xF4] SFAN register with values 0x33..0x40
— but on F.22 those writes are silently ignored. Verified
empirically: applying the existing profile and stress-loading the
CPU produced no fan ramp, and the laptop thermal-shutdown.

The real surface is in EC RAM:

| EC offset | Purpose |
|---|---|
| `0x2C` | Unlock register: write `0x08` to take manual control; `0xFF` to release back to BIOS curve |
| `0x2E` | PWM period byte: smaller = faster fan. `RPM ≈ 9300 / period` |
| `0x58` | CPU temperature in °C (direct decimal) |
| `0xB0` / `0xB1` | Fan tach period (low/high). `RPM = 480000 / period` |
| `0xF4` | BIOS "fan state hint": `0x00`=auto, `0x02`=off. Other values are no-ops |

Cross-referenced against the `15s-eq2xxx` / `15s-eq3xxx` sibling
NBFC profiles, both of which use the same `EC[0x2C]` unlock pattern
with slightly different magic values (0x08 vs 0x14). Both work on
the 8A20; 0x08 gave the widest proportional range in testing.

## What this driver provides

`/sys/class/hwmon/hwmonN/` with:

| Node | Direction | Behavior |
|---|---|---|
| `pwm1` | RW | 0..255 PWM. 0 = re-lock + SFAN_OFF (BIOS holds fan off); 1..255 = unlock + period write |
| `pwm1_enable` | RW | `0`=full off, `1`=manual (we own PWM), `2`=auto (BIOS owns) |
| `fan1_input` | R | RPM via EC tach period |
| `temp1_input` | R | CPU temp in millidegrees C from EC[0x58] |

DMI-matched against `sys_vendor=HP` + `board_name=8A20`. Adding a
new HP board is data-only: append a `struct hp_board_info` entry
and a matching `dmi_system_id` in `hp_boards[]`.

## Working under Secure Boot

This driver uses the kernel's `acpi_ec_read` / `acpi_ec_write`
internals, which are NOT blocked by Lockdown LSM (only userspace
`/dev/port` and `iopl` are). So once the module is signed (via
DKMS + the user's MOK), it loads and works under
`lockdown=integrity` with Secure Boot on — no firmware toggle
required.

## Status — needs hardware validation

Reverse-engineered against ONE board (8A20, F.22). The register
offsets are board-specific. Before shipping more board entries,
each one needs:

- DSDT disassembly to confirm the EC field map
- Cross-reference with the matching NBFC profile (if one exists)
- Bench validation: PWM sweep + RPM response + thermal headroom

## Building

```bash
make                # builds against the running kernel's headers
sudo make install   # installs to /lib/modules/<rel>/extra
sudo modprobe hp-15s-fan
```

DKMS:

```bash
sudo dkms add .
sudo dkms install hp-15s-fan/0.1.0
```

## License

GPL-2.0.
