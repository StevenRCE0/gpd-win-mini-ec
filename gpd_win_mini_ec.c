// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * gpd_win_mini_ec - Unified ITE IT5570E EC driver for GPD Win Mini
 *
 * Exclusively owns I/O ports 0x4E/0x4F under a single mutex so fan control
 * (compatible with drivers/hwmon/gpd-fan.c) and keyboard backlight control
 * never race.
 *
 * Exposes /sys/class/leds/gpd::kbd_backlight (with LED_BRIGHT_HW_CHANGED) for
 * native UPower / GNOME Quick Settings / gsd-power integration, while keeping
 * the EC's hardcoded 30s countdown timer (0x03E1) topped up so the desktop
 * environment manages idle blanking and Fn+Space stays synced with the OSD.
 *
 * Verified EC registers on GPD Win Mini (ITE IT5570E):
 *   0x2000..0x2002: ITE chip ID (0x55, 0x70) and version
 *   0x03E1: keyboard backlight idle countdown (seconds, 0..255; EC resets to 30)
 *   0x03E2: keyboard backlight target PWM brightness (0=off, 0x7F=dim, 0xFF=bright)
 *   0x1803: PWM DCR1 (hardware duty cycle for keyboard backlight)
 *   0x1611: GPCRA1 pin control (0x00=PWM1 active, 0x40=GPIO output off)
 *   0x0478..0x0479: fan RPM (big-endian u16)
 *   0x047A: fan PWM control (0=auto, 1..244=manual)
 */

#include <linux/dmi.h>
#include <linux/hwmon.h>
#include <linux/io.h>
#include <linux/ioport.h>
#include <linux/jiffies.h>
#include <linux/leds.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/platform_device.h>
#include <linux/sysfs.h>
#include <linux/workqueue.h>

#define DRIVER_NAME		"gpd_win_mini_ec"
#define EC_ADDR_PORT		0x4E
#define EC_DATA_PORT		0x4F

#define EC_REG_CHIP_ID1		0x2000
#define EC_REG_CHIP_ID2		0x2001
#define EC_REG_CHIP_VER		0x2002

#define EC_REG_FAN_RPM_HI	0x0478
#define EC_REG_FAN_RPM_LO	0x0479
#define EC_REG_FAN_PWM		0x047A
#define FAN_PWM_MAX		244

#define EC_REG_GPCRA1		0x1611
#define EC_REG_DCR1		0x1803

#define POLL_INTERVAL_MS	500
#define EC_TIMER_RELOAD		0x1E	/* 30 seconds */
#define EC_TIMER_LOW_WATER	15	/* reload once <= 15s left */

static bool write_enable = true;
module_param(write_enable, bool, 0644);
MODULE_PARM_DESC(write_enable, "Allow EC RAM writes (default: 1)");

static bool force;
module_param(force, bool, 0444);
MODULE_PARM_DESC(force, "Bypass DMI board check (default: 0)");

static unsigned int timer_reg = 0x03E1;
module_param(timer_reg, uint, 0644);
MODULE_PARM_DESC(timer_reg, "EC XRAM address of kbd backlight countdown timer (default: 0x03E1)");

static unsigned int bright_reg = 0x03E2;
module_param(bright_reg, uint, 0644);
MODULE_PARM_DESC(bright_reg, "EC XRAM address of kbd backlight brightness (default: 0x03E2)");

static unsigned int keepalive_default = 1;
module_param_named(keepalive, keepalive_default, uint, 0444);
MODULE_PARM_DESC(keepalive, "Keep EC 30s timer topped up while backlight enabled so OS/DE manages idle (default: 1)");

struct gpd_ec_data {
	struct device *dev;
	struct mutex lock;
	struct led_classdev led;
	struct delayed_work poll_work;
	bool keepalive;
	u8 last_bright;
	u8 chip_id1;
	u8 chip_id2;
	u8 chip_ver;
	u8 fan_pwm_mode; /* 0=full, 1=manual, 2=auto */
	u8 fan_pwm_cached;
};

static struct platform_device *gpd_ec_pdev;

static u8 ecram_read_unlocked(u16 offset)
{
	outb(0x2E, EC_ADDR_PORT);
	outb(0x11, EC_DATA_PORT);
	outb(0x2F, EC_ADDR_PORT);
	outb((offset >> 8) & 0xFF, EC_DATA_PORT);

	outb(0x2E, EC_ADDR_PORT);
	outb(0x10, EC_DATA_PORT);
	outb(0x2F, EC_ADDR_PORT);
	outb(offset & 0xFF, EC_DATA_PORT);

	outb(0x2E, EC_ADDR_PORT);
	outb(0x12, EC_DATA_PORT);
	outb(0x2F, EC_ADDR_PORT);
	return inb(EC_DATA_PORT);
}

static void ecram_write_unlocked(u16 offset, u8 val)
{
	outb(0x2E, EC_ADDR_PORT);
	outb(0x11, EC_DATA_PORT);
	outb(0x2F, EC_ADDR_PORT);
	outb((offset >> 8) & 0xFF, EC_DATA_PORT);

	outb(0x2E, EC_ADDR_PORT);
	outb(0x10, EC_DATA_PORT);
	outb(0x2F, EC_ADDR_PORT);
	outb(offset & 0xFF, EC_DATA_PORT);

	outb(0x2E, EC_ADDR_PORT);
	outb(0x12, EC_DATA_PORT);
	outb(0x2F, EC_ADDR_PORT);
	outb(val, EC_DATA_PORT);
}

static u8 ecram_read(struct gpd_ec_data *d, u16 offset)
{
	u8 val;

	mutex_lock(&d->lock);
	val = ecram_read_unlocked(offset);
	mutex_unlock(&d->lock);
	return val;
}

static int ecram_write(struct gpd_ec_data *d, u16 offset, u8 val)
{
	if (!write_enable)
		return -EACCES;
	/* Only permit writes to EC SRAM (0x0000..0x0FFF) */
	if (offset > 0x0FFF)
		return -EINVAL;

	mutex_lock(&d->lock);
	ecram_write_unlocked(offset, val);
	mutex_unlock(&d->lock);
	return 0;
}

static int gpd_read_fan_rpm(struct gpd_ec_data *d)
{
	u8 hi, lo;

	mutex_lock(&d->lock);
	hi = ecram_read_unlocked(EC_REG_FAN_RPM_HI);
	lo = ecram_read_unlocked(EC_REG_FAN_RPM_LO);
	mutex_unlock(&d->lock);
	return ((int)hi << 8) | lo;
}

/* ---- Periodic Fn+Space sync + EC timer keepalive ---- */

static void gpd_poll_work_fn(struct work_struct *work)
{
	struct gpd_ec_data *d = container_of(to_delayed_work(work),
					     struct gpd_ec_data, poll_work);
	u8 cur_bright = 0;
	bool hw_changed = false;

	if (timer_reg <= 0x0FFF && bright_reg <= 0x0FFF) {
		mutex_lock(&d->lock);
		cur_bright = ecram_read_unlocked(bright_reg);

		/* Detect physical Fn+Space changes and notify UPower / desktop */
		if (cur_bright != d->last_bright) {
			d->last_bright = cur_bright;
			hw_changed = true;
		}

		/* Top up EC's 30s countdown while enabled so OS/DE manages idle */
		if (READ_ONCE(d->keepalive) && write_enable && cur_bright != 0) {
			if (ecram_read_unlocked(timer_reg) <= EC_TIMER_LOW_WATER)
				ecram_write_unlocked(timer_reg, EC_TIMER_RELOAD);
		}
		mutex_unlock(&d->lock);
	}

	if (hw_changed)
		led_classdev_notify_brightness_hw_changed(&d->led, cur_bright);

	schedule_delayed_work(&d->poll_work, msecs_to_jiffies(POLL_INTERVAL_MS));
}

/* ---- LED classdev (/sys/class/leds/gpd::kbd_backlight) ---- */

static enum led_brightness gpd_led_get(struct led_classdev *cdev)
{
	struct gpd_ec_data *d = container_of(cdev, struct gpd_ec_data, led);

	if (bright_reg > 0x0FFF)
		return 0;
	return ecram_read(d, bright_reg);
}

static int gpd_led_set_blocking(struct led_classdev *cdev,
				enum led_brightness value)
{
	struct gpd_ec_data *d = container_of(cdev, struct gpd_ec_data, led);
	u8 v = clamp_t(unsigned int, value, 0, 255);

	if (!write_enable)
		return -EACCES;
	if (bright_reg > 0x0FFF || timer_reg > 0x0FFF)
		return -EINVAL;

	mutex_lock(&d->lock);
	ecram_write_unlocked(bright_reg, v);
	d->last_bright = v;
	if (v > 0)
		ecram_write_unlocked(timer_reg, EC_TIMER_RELOAD);
	/* Instant PWM update when pin is already in PWM mode (EC enforces lid/S0) */
	if (ecram_read_unlocked(EC_REG_GPCRA1) == 0x00)
		ecram_write_unlocked(EC_REG_DCR1, v);
	mutex_unlock(&d->lock);
	return 0;
}

/* ---- Platform sysfs attributes ---- */

static ssize_t kbd_status_show(struct device *dev,
			       struct device_attribute *attr, char *buf)
{
	struct gpd_ec_data *d = dev_get_drvdata(dev);
	u8 tval, bval, dcr1, gpcra1, fpwm;
	int rpm;

	mutex_lock(&d->lock);
	tval = timer_reg <= 0x0FFF ? ecram_read_unlocked(timer_reg) : 0;
	bval = bright_reg <= 0x0FFF ? ecram_read_unlocked(bright_reg) : 0;
	dcr1 = ecram_read_unlocked(EC_REG_DCR1);
	gpcra1 = ecram_read_unlocked(EC_REG_GPCRA1);
	rpm = ((int)ecram_read_unlocked(EC_REG_FAN_RPM_HI) << 8) |
	      ecram_read_unlocked(EC_REG_FAN_RPM_LO);
	fpwm = ecram_read_unlocked(EC_REG_FAN_PWM);
	mutex_unlock(&d->lock);

	return sysfs_emit(buf,
		"chip_id=0x%02X%02X ver=0x%02X write_enable=%d keepalive=%d\n"
		"timer_reg=0x%04X val=%u (0x%02X)\n"
		"bright_reg=0x%04X val=%u (0x%02X)\n"
		"dcr1(0x1803)=%u (0x%02X) gpcra1(0x1611)=0x%02X\n"
		"fan_rpm=%d fan_pwm(0x047A)=%u\n",
		d->chip_id1, d->chip_id2, d->chip_ver, write_enable, d->keepalive,
		timer_reg, tval, tval,
		bright_reg, bval, bval,
		dcr1, dcr1, gpcra1,
		rpm, fpwm);
}
static DEVICE_ATTR_RO(kbd_status);

static ssize_t kbd_timer_show(struct device *dev,
			      struct device_attribute *attr, char *buf)
{
	struct gpd_ec_data *d = dev_get_drvdata(dev);

	if (timer_reg > 0x0FFF)
		return -EINVAL;
	return sysfs_emit(buf, "%u\n", ecram_read(d, timer_reg));
}

static ssize_t kbd_timer_store(struct device *dev,
			       struct device_attribute *attr,
			       const char *buf, size_t count)
{
	struct gpd_ec_data *d = dev_get_drvdata(dev);
	unsigned int val;
	int ret;

	ret = kstrtouint(buf, 0, &val);
	if (ret)
		return ret;
	if (val > 255)
		val = 255;

	ret = ecram_write(d, timer_reg, (u8)val);
	return ret ? ret : count;
}
static DEVICE_ATTR_RW(kbd_timer);

static ssize_t kbd_keepalive_show(struct device *dev,
				  struct device_attribute *attr, char *buf)
{
	struct gpd_ec_data *d = dev_get_drvdata(dev);

	return sysfs_emit(buf, "%u\n", READ_ONCE(d->keepalive) ? 1 : 0);
}

static ssize_t kbd_keepalive_store(struct device *dev,
				   struct device_attribute *attr,
				   const char *buf, size_t count)
{
	struct gpd_ec_data *d = dev_get_drvdata(dev);
	bool enable;
	int ret;

	ret = kstrtobool(buf, &enable);
	if (ret)
		return ret;
	if (enable && !write_enable)
		return -EACCES;

	WRITE_ONCE(d->keepalive, enable);
	return count;
}
static DEVICE_ATTR_RW(kbd_keepalive);

static struct attribute *gpd_ec_attrs[] = {
	&dev_attr_kbd_status.attr,
	&dev_attr_kbd_timer.attr,
	&dev_attr_kbd_keepalive.attr,
	NULL,
};

static const struct attribute_group gpd_ec_group = {
	.attrs = gpd_ec_attrs,
};

static const struct attribute_group *gpd_ec_groups[] = {
	&gpd_ec_group,
	NULL,
};

/* ---- hwmon (drop-in replacement for gpd_fan on G1617-01/02) ---- */

static umode_t gpd_hwmon_is_visible(const void *drvdata,
				    enum hwmon_sensor_types type,
				    u32 attr, int channel)
{
	if (type == hwmon_fan && attr == hwmon_fan_input)
		return 0444;
	if (type == hwmon_pwm &&
	    (attr == hwmon_pwm_input || attr == hwmon_pwm_enable))
		return 0644;
	return 0;
}

static int gpd_hwmon_read(struct device *dev, enum hwmon_sensor_types type,
			  u32 attr, int channel, long *val)
{
	struct gpd_ec_data *d = dev_get_drvdata(dev);

	if (type == hwmon_fan && attr == hwmon_fan_input) {
		*val = gpd_read_fan_rpm(d);
		return 0;
	}
	if (type == hwmon_pwm && attr == hwmon_pwm_enable) {
		*val = d->fan_pwm_mode;
		return 0;
	}
	if (type == hwmon_pwm && attr == hwmon_pwm_input) {
		if (d->fan_pwm_mode == 2)
			return -EOPNOTSUPP;
		*val = d->fan_pwm_cached;
		return 0;
	}
	return -EOPNOTSUPP;
}

static int gpd_hwmon_write(struct device *dev, enum hwmon_sensor_types type,
			   u32 attr, int channel, long val)
{
	struct gpd_ec_data *d = dev_get_drvdata(dev);
	u8 scaled;
	int ret;

	if (type != hwmon_pwm)
		return -EOPNOTSUPP;

	if (attr == hwmon_pwm_enable) {
		if (val == 2) {
			ret = ecram_write(d, EC_REG_FAN_PWM, 0x00);
			if (!ret)
				d->fan_pwm_mode = 2;
			return ret;
		}
		if (val == 0) {
			ret = ecram_write(d, EC_REG_FAN_PWM, FAN_PWM_MAX);
			if (!ret) {
				d->fan_pwm_mode = 0;
				d->fan_pwm_cached = 255;
			}
			return ret;
		}
		if (val == 1) {
			scaled = max_t(u8, 1, (u8)((d->fan_pwm_cached * FAN_PWM_MAX) / 255));
			ret = ecram_write(d, EC_REG_FAN_PWM, scaled);
			if (!ret)
				d->fan_pwm_mode = 1;
			return ret;
		}
		return -EINVAL;
	}

	if (attr == hwmon_pwm_input) {
		if (d->fan_pwm_mode != 1)
			return -EOPNOTSUPP;
		val = clamp_val(val, 0, 255);
		scaled = max_t(u8, 1, (u8)((val * FAN_PWM_MAX) / 255));
		ret = ecram_write(d, EC_REG_FAN_PWM, scaled);
		if (!ret)
			d->fan_pwm_cached = val;
		return ret;
	}

	return -EOPNOTSUPP;
}

static const struct hwmon_channel_info *const gpd_hwmon_info[] = {
	HWMON_CHANNEL_INFO(fan, HWMON_F_INPUT),
	HWMON_CHANNEL_INFO(pwm, HWMON_PWM_INPUT | HWMON_PWM_ENABLE),
	NULL,
};

static const struct hwmon_ops gpd_hwmon_ops = {
	.is_visible = gpd_hwmon_is_visible,
	.read = gpd_hwmon_read,
	.write = gpd_hwmon_write,
};

static const struct hwmon_chip_info gpd_hwmon_chip_info = {
	.ops = &gpd_hwmon_ops,
	.info = gpd_hwmon_info,
};

/* ---- Platform driver ---- */

static const struct dmi_system_id gpd_dmi_table[] = {
	{
		.ident = "GPD Win Mini (G1617-01)",
		.matches = {
			DMI_MATCH(DMI_SYS_VENDOR, "GPD"),
			DMI_MATCH(DMI_PRODUCT_NAME, "G1617-01"),
		},
	},
	{
		.ident = "GPD Win Mini 2025 (G1617-02)",
		.matches = {
			DMI_MATCH(DMI_SYS_VENDOR, "GPD"),
			DMI_MATCH(DMI_PRODUCT_NAME, "G1617-02"),
		},
	},
	{ }
};
MODULE_DEVICE_TABLE(dmi, gpd_dmi_table);

static int gpd_ec_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct gpd_ec_data *d;
	struct device *hwmon_dev;
	int ret;

	d = devm_kzalloc(dev, sizeof(*d), GFP_KERNEL);
	if (!d)
		return -ENOMEM;

	d->dev = dev;
	mutex_init(&d->lock);
	INIT_DELAYED_WORK(&d->poll_work, gpd_poll_work_fn);
	d->fan_pwm_mode = 2; /* auto */
	d->fan_pwm_cached = 128;

	if (!devm_request_region(dev, EC_ADDR_PORT, 2, DRIVER_NAME)) {
		dev_err(dev, "I/O ports 0x%02X-0x%02X busy (unload gpd_fan first)\n",
			EC_ADDR_PORT, EC_DATA_PORT);
		return -EBUSY;
	}

	mutex_lock(&d->lock);
	d->chip_id1 = ecram_read_unlocked(EC_REG_CHIP_ID1);
	d->chip_id2 = ecram_read_unlocked(EC_REG_CHIP_ID2);
	d->chip_ver = ecram_read_unlocked(EC_REG_CHIP_VER);
	d->last_bright = bright_reg <= 0x0FFF ? ecram_read_unlocked(bright_reg) : 0;
	mutex_unlock(&d->lock);

	if (d->chip_id1 != 0x55) {
		dev_err(dev, "Unexpected EC chip ID 0x%02X%02X (expected 0x55xx)\n",
			d->chip_id1, d->chip_id2);
		return -ENODEV;
	}

	platform_set_drvdata(pdev, d);

	d->led.name = "gpd::kbd_backlight";
	d->led.max_brightness = 255;
	d->led.brightness = d->last_bright;
	d->led.flags = LED_BRIGHT_HW_CHANGED;
	d->led.brightness_get = gpd_led_get;
	d->led.brightness_set_blocking = gpd_led_set_blocking;

	ret = devm_led_classdev_register(dev, &d->led);
	if (ret)
		return ret;

	hwmon_dev = devm_hwmon_device_register_with_info(dev, "gpdfan", d,
							 &gpd_hwmon_chip_info,
							 NULL);
	if (IS_ERR(hwmon_dev))
		return PTR_ERR(hwmon_dev);

	WRITE_ONCE(d->keepalive, keepalive_default && write_enable);
	schedule_delayed_work(&d->poll_work, msecs_to_jiffies(POLL_INTERVAL_MS));

	dev_info(dev, "ITE IT%02X%02X (ver 0x%02X) ready | write_enable=%d keepalive=%d timer=0x%04X bright=0x%04X\n",
		 d->chip_id1, d->chip_id2, d->chip_ver, write_enable, d->keepalive,
		 timer_reg, bright_reg);
	return 0;
}

static void gpd_ec_remove(struct platform_device *pdev)
{
	struct gpd_ec_data *d = platform_get_drvdata(pdev);

	WRITE_ONCE(d->keepalive, false);
	cancel_delayed_work_sync(&d->poll_work);
}

static int gpd_ec_suspend(struct device *dev)
{
	struct gpd_ec_data *d = dev_get_drvdata(dev);

	cancel_delayed_work_sync(&d->poll_work);
	return 0;
}

static int gpd_ec_resume(struct device *dev)
{
	struct gpd_ec_data *d = dev_get_drvdata(dev);

	schedule_delayed_work(&d->poll_work, msecs_to_jiffies(POLL_INTERVAL_MS));
	return 0;
}

static DEFINE_SIMPLE_DEV_PM_OPS(gpd_ec_pm_ops, gpd_ec_suspend, gpd_ec_resume);

static struct platform_driver gpd_ec_driver = {
	.probe = gpd_ec_probe,
	.remove = gpd_ec_remove,
	.driver = {
		.name = DRIVER_NAME,
		.dev_groups = gpd_ec_groups,
		.pm = pm_sleep_ptr(&gpd_ec_pm_ops),
	},
};

static int __init gpd_ec_init(void)
{
	int ret;

	if (!force && !dmi_check_system(gpd_dmi_table))
		return -ENODEV;

	ret = platform_driver_register(&gpd_ec_driver);
	if (ret)
		return ret;

	gpd_ec_pdev = platform_device_register_simple(DRIVER_NAME, -1, NULL, 0);
	if (IS_ERR(gpd_ec_pdev)) {
		ret = PTR_ERR(gpd_ec_pdev);
		platform_driver_unregister(&gpd_ec_driver);
		return ret;
	}
	return 0;
}

static void __exit gpd_ec_exit(void)
{
	platform_device_unregister(gpd_ec_pdev);
	platform_driver_unregister(&gpd_ec_driver);
}

module_init(gpd_ec_init);
module_exit(gpd_ec_exit);

MODULE_AUTHOR("gpd-win-mini-ec contributors");
MODULE_DESCRIPTION("GPD Win Mini ITE IT5570E EC driver (fan + keyboard backlight)");
MODULE_LICENSE("GPL");
MODULE_VERSION("0.1.0");
