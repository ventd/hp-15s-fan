# Changelog

All notable changes to `hp-consumer-fan` are recorded here. Format
loosely follows [Keep a Changelog](https://keepachangelog.com/en/1.1.0/).
Versions are date-stamped at tag time.

## [0.2.0] — 2026-05-22

### Changed

- Renamed driver and repo from `hp-15s-fan` to `hp-consumer-fan` to
  capture the multi-board scope. Kernel-visible identifiers updated:
  - module name: `hp_consumer_fan`
  - hwmon `name`: `hp_consumer_fan`
  - DKMS package: `hp-consumer-fan`
  - `DRIVER_NAME` / platform device: `hp_consumer_fan`
  - source file: `hp-15s-fan.c` → `hp-consumer-fan.c`
- The 8A20 (15s-fq5xxx) board entry, behavior, and EC register layout
  are unchanged. Existing 0.1.0 DKMS users will see the new
  `hp_consumer_fan` hwmon name instead of `hp_15s_fan` after upgrade.

### Added

- `docs/board-classification.md`: survey of HP consumer laptops
  evaluated for inclusion, with per-board bucket reasoning and the
  process for adding new entries.
- Negative classification of the HP Pavilion x360 14-cd0xxx (board
  8486) as "closed" — EC firmware analysis confirmed no userspace
  fan-control path is reachable on F.42. Documented so future
  investigators can skip the multi-session reverse-engineering.

## [0.1.0] — 2026-05-21

### Added

- Initial driver for HP Laptop 15s-fq5xxx (board 8A20), shipped as
  `hp-15s-fan`. Implements `pwm1` / `pwm1_enable` / `fan1_input` /
  `temp1_input` via direct `acpi_ec_read` / `acpi_ec_write` on EC
  offsets `0x2C` (unlock), `0x2E` (PWM period), `0x58` (temp),
  `0xB0/B1` (tach period), `0xF4` (SFAN).
- DKMS packaging.
- Bench-validated against the 8A20 reference board on BIOS F.22.
