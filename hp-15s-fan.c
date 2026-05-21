// SPDX-License-Identifier: GPL-2.0
/*
 * HP Laptop 15s-fq5xxx fan control driver
 *
 * Exposes a hwmon interface (pwm1, fan1_input, temp1_input) on top of
 * the ACPI EC. Reverse engineered against board 8A20, BIOS F.22.
 *
 * The fan-control surface on this HP firmware is:
 *
 *   EC[0x2C]  unlock — write 0x08 to enable manual PWM (any non-default
 *                       value re-locks fan control; restore to 0xFF on
 *                       module unload to hand back to BIOS curve).
 *   EC[0x2E]  pwm    — period value (smaller = faster fan).
 *                       Empirically: RPM ≈ 9300 / period.
 *                       Only accepts writes while EC[0x2C] != 0xFF.
 *   EC[0xB0]  RPM1   — tach period low byte (independent reading).
 *   EC[0xB1]  RPM2   — tach period high byte.
 *                       Period = (RPM2 << 8) | RPM1. RPM = 480000/period.
 *                       This matches DSDT \_SB.PC00.LPCB.EC0.FRSP().
 *   EC[0x58]  CPU temp in °C (direct decimal, no offset).
 *   EC[0xF4]  SFAN   — BIOS "fan state hint" (0=auto, 0x02=off). Other
 *                       values land in the BIOS curve enum but are
 *                       ignored on this firmware. NOT a duty register.
 *
 * The existing NBFC profile for this board (CarlosGS) targeted EC[0xF4]
 * with values 0x33..0x40 — those are no-ops on F.22. The correct
 * surface (EC[0x2C] unlock + EC[0x2E] period) was discovered by
 * cross-referencing the eq2/eq3 sibling NBFC profiles'
 * RegisterWriteConfigurations and confirmed empirically.
 *
 * All EC R/W goes through the kernel's acpi_ec_read/acpi_ec_write,
 * which serialise with the ACPI EC driver's own transactions. Works
 * under kernel Lockdown=integrity because we never touch /dev/port.
 *
 * DMI-matched against HP / board 8A20.
 */

#include <linux/acpi.h>
#include <linux/dmi.h>
#include <linux/hwmon.h>
#include <linux/init.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/platform_device.h>

#define DRIVER_NAME	"hp_15s_fan"

/*
 * Per-board EC layout. New HP models go in `hp_boards[]` below, each
 * with its own DMI match and reverse-engineered register set.
 *
 * Control protocol on this HP firmware family:
 *
 *   1. To take control: write `unlock_val` to `reg_unlock`. The EC
 *      then accepts writes to `reg_pwm` (a period byte; smaller =
 *      faster fan).
 *   2. To release control: write `unlock_lock` to `reg_unlock`, then
 *      write SFAN_AUTO to `reg_sfan`. BIOS curve takes over.
 *   3. For full off: write SFAN_OFF (0x02) to `reg_sfan` with
 *      `reg_unlock` at its locked value.
 *
 * Tach (`reg_rpm_lo`/`reg_rpm_hi`) is a 16-bit period (480000/period =
 * RPM). Temperature (`reg_temp`) is direct decimal °C.
 *
 * SFAN values that ARE meaningful on this firmware family (per DSDT
 * \_SB.PC00.LPCB.EC0.FSSP method):
 */
#define SFAN_AUTO	0x00	/* release back to BIOS curve */
#define SFAN_OFF	0x02	/* BIOS-mediated "fan off" */

struct hp_board_info {
	const char *name;	/* for kernel log */
	u8 reg_unlock;		/* EC offset of unlock/lock byte */
	u8 unlock_val;		/* value to unlock manual control */
	u8 unlock_lock;		/* value to re-lock (BIOS owns) */
	u8 reg_pwm;		/* EC offset of period byte; smaller = faster */
	u8 pwm_period_fast;	/* period value at maximum RPM */
	u8 pwm_period_slow;	/* period value at minimum (still spinning) RPM */
	u8 reg_sfan;		/* EC offset of BIOS "fan state hint" */
	u8 reg_rpm_lo;		/* EC offset of tach period low byte */
	u8 reg_rpm_hi;		/* EC offset of tach period high byte */
	u8 reg_temp;		/* EC offset of CPU temp (direct °C) */
	const char *frsp_path;	/* optional ACPI path to FRSP() */
};

/*
 * pwm1_enable modes — match the hwmon convention used elsewhere in
 * drivers/platform/x86 (legion, dell-smm-hwmon, thinkpad-acpi):
 *   0 — fan fully off (we hold SFAN=OFF)
 *   1 — manual (userspace writes pwm1; we map to SFAN)
 *   2 — automatic (release: SFAN=AUTO, BIOS owns the fan)
 */
#define MODE_FULL_OFF	0
#define MODE_MANUAL	1
#define MODE_AUTO	2
#define MODE_DEFAULT	MODE_AUTO	/* safe handoff at load */

struct hp15s_fan {
	const struct hp_board_info *board;
	struct mutex lock;
	acpi_handle frsp_handle;	/* resolved at probe; NULL if no FRSP */
	u8 pwm_cached;			/* last value we wrote, 0..255 */
	u8 mode;			/* MODE_* */
};

/*
 * Map hwmon PWM (0..255) onto the board's PWM-period range.
 *
 * On this firmware family the EC stores a period value at reg_pwm
 * where SMALLER = FASTER fan. So pwm=255 maps to the fast end of the
 * period range, pwm=1 to the slow end. pwm=0 is the special "fan off"
 * case handled separately (we re-lock and use SFAN_OFF).
 */
static u8 pwm_to_period(const struct hp_board_info *b, u8 pwm)
{
	unsigned int slow = b->pwm_period_slow;
	unsigned int fast = b->pwm_period_fast;
	unsigned int range = (slow > fast) ? (slow - fast) : 0;

	/* pwm=255 -> period=fast (smallest = max RPM)
	 * pwm=1   -> period=slow (largest = min running RPM)
	 */
	if (range == 0)
		return fast;
	return slow - DIV_ROUND_CLOSEST((unsigned int)(pwm - 1) * range, 254);
}

/* Inverse for readback: convert observed period back to a PWM 0..255. */
static u8 period_to_pwm(const struct hp_board_info *b, u8 period)
{
	unsigned int slow = b->pwm_period_slow;
	unsigned int fast = b->pwm_period_fast;
	unsigned int range = (slow > fast) ? (slow - fast) : 0;

	if (range == 0 || period > slow || period < fast)
		return 0;
	return 1 + DIV_ROUND_CLOSEST((unsigned int)(slow - period) * 254, range);
}

/*
 * Apply the cached PWM under the current mode. Caller holds data->lock.
 *
 * Mode transitions:
 *   MANUAL   -> unlock EC + write period to reg_pwm
 *   AUTO     -> re-lock EC + SFAN_AUTO  (BIOS curve owns the fan)
 *   FULL_OFF -> re-lock EC + SFAN_OFF   (BIOS holds fan off)
 */
static int hp15s_apply(struct hp15s_fan *data)
{
	const struct hp_board_info *b = data->board;
	int err;

	switch (data->mode) {
	case MODE_FULL_OFF:
		err = ec_write(b->reg_unlock, b->unlock_lock);
		if (err)
			return err;
		return ec_write(b->reg_sfan, SFAN_OFF);

	case MODE_MANUAL:
		err = ec_write(b->reg_unlock, b->unlock_val);
		if (err)
			return err;
		return ec_write(b->reg_pwm,
				pwm_to_period(b, data->pwm_cached));

	case MODE_AUTO:
	default:
		err = ec_write(b->reg_unlock, b->unlock_lock);
		if (err)
			return err;
		return ec_write(b->reg_sfan, SFAN_AUTO);
	}
}

/*
 * Call \_SB.PC00.LPCB.EC0.FRSP() to read the current fan RPM. The
 * method does the (480000 / period) divide internally and returns
 * an integer in RPM. Returns 0 if FRSP wasn't found at probe.
 */
static int hp15s_read_rpm(struct hp15s_fan *data, unsigned int *rpm)
{
	unsigned long long out = 0;
	acpi_status st;

	if (!data->frsp_handle) {
		/* Fallback: compute from EC bytes ourselves. */
		const struct hp_board_info *b = data->board;
		u8 lo, hi;
		int err;
		u16 period;

		err = ec_read(b->reg_rpm_lo, &lo);
		if (err)
			return err;
		err = ec_read(b->reg_rpm_hi, &hi);
		if (err)
			return err;
		period = ((u16)hi << 8) | lo;
		*rpm = period ? (480000U / period) : 0;
		return 0;
	}
	st = acpi_evaluate_integer(data->frsp_handle, NULL, NULL, &out);
	if (ACPI_FAILURE(st))
		return -EIO;
	*rpm = (unsigned int)out;
	return 0;
}

/* ───── hwmon ops ───── */

static umode_t hp15s_is_visible(const void *drv, enum hwmon_sensor_types t,
				u32 attr, int chan)
{
	switch (t) {
	case hwmon_fan:
	case hwmon_temp:
		return 0444;
	case hwmon_pwm:
		switch (attr) {
		case hwmon_pwm_input:
		case hwmon_pwm_enable:
			return 0644;
		default:
			return 0;
		}
	default:
		return 0;
	}
}

static int hp15s_read(struct device *dev, enum hwmon_sensor_types t,
		      u32 attr, int chan, long *val)
{
	struct hp15s_fan *data = dev_get_drvdata(dev);
	int err = 0;

	mutex_lock(&data->lock);
	switch (t) {
	case hwmon_fan: {
		unsigned int rpm = 0;

		err = hp15s_read_rpm(data, &rpm);
		if (!err)
			*val = rpm;
		break;
	}
	case hwmon_temp: {
		u8 temp_c = 0;
		err = ec_read(data->board->reg_temp, &temp_c);
		if (!err)
			*val = (long)temp_c * 1000;	/* hwmon: millidegrees C */
		break;
	}
	case hwmon_pwm:
		switch (attr) {
		case hwmon_pwm_input: {
			u8 cur = 0;
			err = ec_read(data->board->reg_pwm, &cur);
			if (!err) {
				if (data->mode == MODE_MANUAL)
					*val = data->pwm_cached;
				else
					*val = period_to_pwm(data->board, cur);
			}
			break;
		}
		case hwmon_pwm_enable:
			*val = data->mode;
			break;
		default:
			err = -EOPNOTSUPP;
		}
		break;
	default:
		err = -EOPNOTSUPP;
	}
	mutex_unlock(&data->lock);
	return err;
}

static int hp15s_write(struct device *dev, enum hwmon_sensor_types t,
		       u32 attr, int chan, long val)
{
	struct hp15s_fan *data = dev_get_drvdata(dev);
	int err = 0;

	if (t != hwmon_pwm)
		return -EOPNOTSUPP;

	mutex_lock(&data->lock);
	switch (attr) {
	case hwmon_pwm_input:
		if (val < 0 || val > 255) {
			err = -EINVAL;
			break;
		}
		data->pwm_cached = val;
		if (data->mode == MODE_MANUAL)
			err = hp15s_apply(data);
		break;
	case hwmon_pwm_enable:
		if (val < 0 || val > 2) {
			err = -EINVAL;
			break;
		}
		data->mode = val;
		err = hp15s_apply(data);
		break;
	default:
		err = -EOPNOTSUPP;
	}
	mutex_unlock(&data->lock);
	return err;
}

static const struct hwmon_ops hp15s_hwmon_ops = {
	.is_visible = hp15s_is_visible,
	.read = hp15s_read,
	.write = hp15s_write,
};

static const struct hwmon_channel_info *hp15s_info[] = {
	HWMON_CHANNEL_INFO(fan,  HWMON_F_INPUT),
	HWMON_CHANNEL_INFO(pwm,  HWMON_PWM_INPUT | HWMON_PWM_ENABLE),
	HWMON_CHANNEL_INFO(temp, HWMON_T_INPUT),
	NULL,
};

static const struct hwmon_chip_info hp15s_chip_info = {
	.ops = &hp15s_hwmon_ops,
	.info = hp15s_info,
};

/* ───── Board table ───── */

/*
 * Each entry pairs a DMI match with an EC layout. Adding a new HP
 * board is data-only: append a struct hp_board_info, append a matching
 * dmi_system_id pointing at it via driver_data, validate on hardware,
 * ship.
 *
 * Sources for each entry (mandatory before adding):
 *   1. Disassembled DSDT confirming EC field offsets.
 *   2. NBFC profile from ventd internal/hwdb/nbfc/configs/HP *.json
 *      for SFAN min/max gradient.
 *   3. At least one round of bench-validated pwm sweep on real
 *      hardware.
 */

static const struct hp_board_info hp_board_15s_fq5 = {
	.name		 = "HP Laptop 15s-fq5xxx (board 8A20)",
	.reg_unlock	 = 0x2C,
	.unlock_val	 = 0x08,  /* eq2-style: gave widest proportional range */
	.unlock_lock	 = 0xFF,  /* default reset value at boot */
	.reg_pwm	 = 0x2E,  /* period byte: smaller = faster */
	.pwm_period_fast = 0x0C,  /* empirically ~776 RPM at 28 °C */
	.pwm_period_slow = 0x51,  /* empirically ~117 RPM */
	.reg_sfan	 = 0xF4,
	.reg_rpm_lo	 = 0xB0,
	.reg_rpm_hi	 = 0xB1,
	.reg_temp	 = 0x58,  /* CPU temp, direct decimal °C */
	.frsp_path	 = NULL,  /* FRSP not found at PC00 path on F.22 */
};

static const struct dmi_system_id hp15s_dmi_table[] = {
	{
		.ident = "HP Laptop 15s-fq5xxx (board 8A20)",
		.matches = {
			DMI_MATCH(DMI_SYS_VENDOR, "HP"),
			DMI_MATCH(DMI_BOARD_NAME, "8A20"),
		},
		.driver_data = (void *)&hp_board_15s_fq5,
	},
	/* Future boards land here. */
	{}
};
MODULE_DEVICE_TABLE(dmi, hp15s_dmi_table);

/* Resolved at init from dmi_first_match(). */
static const struct hp_board_info *matched_board;

/* ───── platform driver ───── */

static struct platform_device *hp15s_pdev;

static int hp15s_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct hp15s_fan *data;
	struct device *hwmon_dev;
	acpi_status st;

	data = devm_kzalloc(dev, sizeof(*data), GFP_KERNEL);
	if (!data)
		return -ENOMEM;

	mutex_init(&data->lock);
	data->mode = MODE_DEFAULT;
	data->board = matched_board;

	/* Locate the board's FRSP() ACPI method for telemetry. Failure is
	 * non-fatal: fall back to manual RPM math from the EC period bytes.
	 */
	data->frsp_handle = NULL;
	if (data->board->frsp_path) {
		st = acpi_get_handle(NULL,
				(acpi_string)data->board->frsp_path,
				&data->frsp_handle);
		if (ACPI_FAILURE(st)) {
			dev_info(dev, "FRSP() not found at %s, falling back to manual RPM math\n",
				 data->board->frsp_path);
			data->frsp_handle = NULL;
		}
	}

	platform_set_drvdata(pdev, data);

	hwmon_dev = devm_hwmon_device_register_with_info(dev, "hp_15s_fan",
							 data, &hp15s_chip_info,
							 NULL);
	if (IS_ERR(hwmon_dev))
		return PTR_ERR(hwmon_dev);

	dev_info(dev, "registered hwmon for %s (unlock @ EC[0x%02x]=0x%02x, pwm @ EC[0x%02x] period %02x..%02x)\n",
		 data->board->name, data->board->reg_unlock,
		 data->board->unlock_val, data->board->reg_pwm,
		 data->board->pwm_period_fast, data->board->pwm_period_slow);
	return 0;
}

static void hp15s_remove(struct platform_device *pdev)
{
	struct hp15s_fan *data = platform_get_drvdata(pdev);

	/* Hand the fan back to BIOS curve on unload. */
	mutex_lock(&data->lock);
	data->mode = MODE_AUTO;
	hp15s_apply(data);
	mutex_unlock(&data->lock);
}

static struct platform_driver hp15s_driver = {
	.driver = {
		.name = DRIVER_NAME,
	},
	.probe = hp15s_probe,
	.remove = hp15s_remove,
};

static int __init hp15s_init(void)
{
	const struct dmi_system_id *match;
	int err;

	match = dmi_first_match(hp15s_dmi_table);
	if (!match) {
		pr_info(DRIVER_NAME ": board not in supported list; not loading\n");
		return -ENODEV;
	}
	matched_board = match->driver_data;
	pr_info(DRIVER_NAME ": matched %s\n", matched_board->name);

	err = platform_driver_register(&hp15s_driver);
	if (err)
		return err;

	hp15s_pdev = platform_device_register_simple(DRIVER_NAME, -1, NULL, 0);
	if (IS_ERR(hp15s_pdev)) {
		platform_driver_unregister(&hp15s_driver);
		return PTR_ERR(hp15s_pdev);
	}

	return 0;
}

static void __exit hp15s_exit(void)
{
	platform_device_unregister(hp15s_pdev);
	platform_driver_unregister(&hp15s_driver);
}

module_init(hp15s_init);
module_exit(hp15s_exit);

MODULE_AUTHOR("PhoenixDnB <alexhaddow@outlook.com>");
MODULE_DESCRIPTION("HP Laptop 15s-fq5xxx fan control via ACPI EC + FRSP");
MODULE_LICENSE("GPL v2");
MODULE_ALIAS("dmi:*svnHP*:rn8A20*");
