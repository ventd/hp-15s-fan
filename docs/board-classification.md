# HP consumer-laptop fan control — board classification

Survey of HP consumer laptops evaluated for inclusion in `hp-consumer-fan`.
Each entry lists what was tried, what worked, and whether the board
qualifies for a DMI-matched table row.

Bucket meanings (informal):

- **EC-direct** — driver writes `pwm1` via an unlocked EC register; full
  hwmon `pwm1` / `fan1_input` / `temp1_input` surface. *This is what
  this driver implements.*
- **STDH-method** — driver writes `pwm1` via the DSDT `\STDH(Package)`
  method. Discovered on some boards but **no board confirmed to actually
  respond at runtime** — STDH appears to be a vestigial factory-test
  stub on every HP we've inspected.
- **mode-toggle** — stock `hp_wmi_sensors` already exposes
  `pwm1_enable` accepting `{0, 2}` (off / auto). No additional surface
  this driver could add. *Stay out — use stock `hp_wmi_sensors`.*
- **closed** — EC firmware refuses every userspace fan-control path. No
  driver can help. *Documented here so the next person doesn't repeat
  the investigation.*

## Supported in this driver

### HP Laptop 15s-fq5xxx — board 8A20 — **EC-direct**

| | |
|---|---|
| DMI | `sys_vendor=HP`, `board_name=8A20` |
| BIOS verified | F.22 |
| Bucket | EC-direct |
| Unlock reg | `EC[0x2C]` ← write `0x08` |
| PWM reg | `EC[0x2E]` (period byte; smaller = faster) |
| PWM range | period `0x0C` (max RPM) to `0x51` (min running) |
| RPM telemetry | `EC[0xB0/B1]` tach period; `RPM = 480000/period` |
| Temp | `EC[0x58]` direct decimal °C |
| Status | Bench-validated; ships in `hp_dmi_table` |
| Notes | Existing NBFC profile from CarlosGS targets `EC[0xF4]` SFAN with 0x33..0x40 — silently ignored on F.22. Sibling 15s-eq2/eq3 NBFC profiles confirmed the `EC[0x2C]` unlock pattern; 0x08 vs 0x14 both work, 0x08 gave widest range. |

## Evaluated, not added to this driver

### HP Pavilion x360 14-cd0xxx — board 8486 — **closed**

| | |
|---|---|
| DMI | `sys_vendor=HP`, `board_name=8486` |
| BIOS verified | F.42 (2023-04-27) |
| Bucket | closed |
| Stock `hp_wmi_sensors` | exposes `pwm1_enable` accepting `{0, 2}` only. `pwm1_enable=1` returns `-EINVAL` (HP BIOS capability bit absent) |
| Direct EC writes | Silently rejected on `EC[0x94]` FAN1, `EC[0x93]` FSH1, `EC[0x97]` FAN2, even after every plausible "unlock" sequence we found |
| DSDT `\STDH({0x23, 1, pwm})` | Returns success but no observable runtime effect — vestigial factory stub |
| ENE EC firmware analysis | Full 8 MB plaintext BIOS dumped via `flashrom --programmer internal`, 512 KB EC firmware extracted, Ghidra+r2 reverse-engineered. A parameterised "set FAN2 PWM" command (`port 0x66 << 0x90; port 0x62 << pwm`) was found at file offset `0x1c10d` — but it lives in **bank-1 upper-half code** that the runtime firmware never maps. The image contains zero bank-switch register writes that could activate it from userspace. Cluster B is dormant code reachable only via hardware-strap-controlled service mode. |
| Live-test 2026-05-21 | `ec-cmd 0x90 0xFF/0xC0/0x80/0x40` and `ec-cmd 0x80` left EC[0x97] unchanged at `0x00` — confirms cluster B is unreachable |
| Status | **Closed unsuccessful.** No driver to ship. Use stock `hp_wmi_sensors` for the `{0, 2}` toggle. |
| Evidence | `/home/phoenix/bios-rev/hp-pavilion-x360/ghidra-ec/EC-CMD-PROTOCOL.md` (off-tree, on the workstation) — full byte-level protocol + bank-mapping analysis |

Reason this is in the docs rather than as a DMI-matched stub row: stock
`hp_wmi_sensors` already exposes the `{0, 2}` toggle for this board.
Loading `hp_consumer_fan` for it would either duplicate that node or
add no nodes at all. Either way it's noise. Better to let
`hp_wmi_sensors` own the board cleanly and capture the negative result
here so the next investigator (or next-gen ENE-Haru-based HP) starts
from a known baseline.

## Process for adding a new board entry

Before adding a `struct hp_board_info` + `dmi_system_id` row:

1. **DSDT disassembly** confirming the EC field offsets. Watch for
   `\STDH`-style indirection vs. direct EC fields.
2. **NBFC sibling profiles** — if HP has shipped a similar laptop, an
   NBFC profile likely exists. Use it as a starting hypothesis for
   `reg_pwm` / `reg_sfan` / unlock magic.
3. **Live verification:**
   - Direct `ec_write()` to the candidate `reg_pwm` produces audible
     fan response within a 15 s window of CPU stress.
   - PWM sweep across the documented `pwm_period_fast`..`pwm_period_slow`
     range shows a monotonic RPM response (read via the candidate tach
     registers, cross-checked against an ACPI FRSP/RPMD-style method if
     present).
   - Re-lock + `SFAN_AUTO` releases control back to BIOS curve cleanly
     (no fan stall, no thermal runaway).
4. **Safety harness during validation** — cap any stress burst at 15 s,
   abort at 80 °C, save probe outputs to persistent storage (not
   `/tmp`).
5. **Add the entry** with all six fields populated, a precise DMI
   match (vendor + board_name minimum; product_name only if board_name
   is shared across SKUs with different EC layouts), and a one-line
   note in this file under "Supported in this driver".

For boards that turn out to be **closed**: append to "Evaluated, not
added to this driver" with the bucket reasoning and the evidence trail.
That negative result is just as valuable as a working entry.
