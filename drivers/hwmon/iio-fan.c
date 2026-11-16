// SPDX-License-Identifier: GPL-2.0-only
/*
 * Fan with its speed set by an IIO output channel
 *
 * The fan speed is a hwmon pwm value from 0 to 255, scaled onto the
 * channel's raw range, so 255 is the channel's full scale. An optional
 * "fan" supply is turned off at 0.
 */

#include <linux/hwmon.h>
#include <linux/iio/consumer.h>
#include <linux/math.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/platform_device.h>
#include <linux/property.h>
#include <linux/regulator/consumer.h>
#include <linux/thermal.h>

#define IIO_FAN_MAX_PWM		255

struct iio_fan {
	struct iio_channel *chan;
	struct regulator *supply;
	/* Serializes speed changes from hwmon, thermal and PM. */
	struct mutex lock;
	int max_raw;
	bool powered;
	u8 pwm;
	u8 suspended_pwm;
	u32 *levels;
	unsigned int max_state;
	unsigned long state;
};

static int iio_fan_set(struct iio_fan *fan, u8 pwm)
{
	int ret;

	lockdep_assert_held(&fan->lock);

	if (!pwm && fan->supply) {
		if (fan->powered) {
			ret = regulator_disable(fan->supply);
			if (ret)
				return ret;
			fan->powered = false;
		}
		fan->pwm = 0;
		return 0;
	}

	/* Set the speed before the supply, so the fan starts at it. */
	ret = iio_write_channel_raw(fan->chan,
				    DIV_ROUND_CLOSEST(pwm * fan->max_raw,
						      IIO_FAN_MAX_PWM));
	if (ret)
		return ret;

	if (fan->supply && !fan->powered) {
		ret = regulator_enable(fan->supply);
		if (ret)
			return ret;
		fan->powered = true;
	}

	fan->pwm = pwm;
	return 0;
}

/* The cooling state that matches a speed set through hwmon. */
static void iio_fan_update_state(struct iio_fan *fan, u8 pwm)
{
	unsigned int i;

	if (!fan->levels)
		return;

	for (i = 0; i < fan->max_state; i++)
		if (pwm < fan->levels[i + 1])
			break;

	fan->state = i;
}

static int iio_fan_read(struct device *dev, enum hwmon_sensor_types type,
			u32 attr, int channel, long *val)
{
	struct iio_fan *fan = dev_get_drvdata(dev);

	if (type != hwmon_pwm || attr != hwmon_pwm_input)
		return -EOPNOTSUPP;

	guard(mutex)(&fan->lock);
	*val = fan->pwm;
	return 0;
}

static int iio_fan_write(struct device *dev, enum hwmon_sensor_types type,
			 u32 attr, int channel, long val)
{
	struct iio_fan *fan = dev_get_drvdata(dev);
	int ret;

	if (type != hwmon_pwm || attr != hwmon_pwm_input)
		return -EOPNOTSUPP;

	if (val < 0 || val > IIO_FAN_MAX_PWM)
		return -EINVAL;

	guard(mutex)(&fan->lock);
	ret = iio_fan_set(fan, val);
	if (ret)
		return ret;

	iio_fan_update_state(fan, val);
	return 0;
}

static umode_t iio_fan_is_visible(const void *data,
				  enum hwmon_sensor_types type,
				  u32 attr, int channel)
{
	if (type == hwmon_pwm && attr == hwmon_pwm_input)
		return 0644;

	return 0;
}

static const struct hwmon_ops iio_fan_hwmon_ops = {
	.is_visible = iio_fan_is_visible,
	.read = iio_fan_read,
	.write = iio_fan_write,
};

static const struct hwmon_channel_info * const iio_fan_info[] = {
	HWMON_CHANNEL_INFO(pwm, HWMON_PWM_INPUT),
	NULL
};

static const struct hwmon_chip_info iio_fan_chip_info = {
	.ops = &iio_fan_hwmon_ops,
	.info = iio_fan_info,
};

static int iio_fan_get_max_state(struct thermal_cooling_device *cdev,
				 unsigned long *state)
{
	struct iio_fan *fan = cdev->devdata;

	*state = fan->max_state;
	return 0;
}

static int iio_fan_get_cur_state(struct thermal_cooling_device *cdev,
				 unsigned long *state)
{
	struct iio_fan *fan = cdev->devdata;

	guard(mutex)(&fan->lock);
	*state = fan->state;
	return 0;
}

static int iio_fan_set_cur_state(struct thermal_cooling_device *cdev,
				 unsigned long state)
{
	struct iio_fan *fan = cdev->devdata;
	int ret;

	if (state > fan->max_state)
		return -EINVAL;

	guard(mutex)(&fan->lock);
	if (state == fan->state)
		return 0;

	ret = iio_fan_set(fan, fan->levels[state]);
	if (ret)
		return ret;

	fan->state = state;
	return 0;
}

static const struct thermal_cooling_device_ops iio_fan_cooling_ops = {
	.get_max_state = iio_fan_get_max_state,
	.get_cur_state = iio_fan_get_cur_state,
	.set_cur_state = iio_fan_set_cur_state,
};

static int iio_fan_get_cooling_levels(struct device *dev, struct iio_fan *fan)
{
	int num, ret, i;

	if (!device_property_present(dev, "cooling-levels"))
		return 0;

	num = device_property_count_u32(dev, "cooling-levels");
	if (num <= 0)
		return dev_err_probe(dev, num ?: -EINVAL,
				     "invalid cooling-levels\n");

	fan->levels = devm_kcalloc(dev, num, sizeof(*fan->levels), GFP_KERNEL);
	if (!fan->levels)
		return -ENOMEM;

	ret = device_property_read_u32_array(dev, "cooling-levels",
					     fan->levels, num);
	if (ret)
		return dev_err_probe(dev, ret, "cannot read cooling-levels\n");

	for (i = 0; i < num; i++)
		if (fan->levels[i] > IIO_FAN_MAX_PWM)
			return dev_err_probe(dev, -EINVAL,
					     "cooling level %u above %u\n",
					     fan->levels[i], IIO_FAN_MAX_PWM);

	fan->max_state = num - 1;
	return 0;
}

static void iio_fan_power_off(void *data)
{
	struct iio_fan *fan = data;

	guard(mutex)(&fan->lock);
	if (fan->powered) {
		regulator_disable(fan->supply);
		fan->powered = false;
	}
}

static int iio_fan_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct thermal_cooling_device *cdev;
	struct device *hwmon;
	struct iio_fan *fan;
	int ret;

	fan = devm_kzalloc(dev, sizeof(*fan), GFP_KERNEL);
	if (!fan)
		return -ENOMEM;

	platform_set_drvdata(pdev, fan);

	ret = devm_mutex_init(dev, &fan->lock);
	if (ret)
		return ret;

	fan->chan = devm_iio_channel_get(dev, NULL);
	if (IS_ERR(fan->chan))
		return dev_err_probe(dev, PTR_ERR(fan->chan),
				     "cannot get the speed channel\n");

	ret = iio_read_max_channel_raw(fan->chan, &fan->max_raw);
	if (ret)
		return dev_err_probe(dev, ret,
				     "cannot read the speed channel's range\n");
	if (fan->max_raw <= 0)
		return dev_err_probe(dev, -EINVAL,
				     "speed channel has no range\n");

	fan->supply = devm_regulator_get_optional(dev, "fan");
	if (IS_ERR(fan->supply)) {
		ret = PTR_ERR(fan->supply);
		if (ret != -ENODEV)
			return dev_err_probe(dev, ret, "cannot get fan-supply\n");
		fan->supply = NULL;
	}

	ret = iio_fan_get_cooling_levels(dev, fan);
	if (ret)
		return ret;

	/* Full speed until the thermal framework or user space says otherwise. */
	scoped_guard(mutex, &fan->lock) {
		ret = iio_fan_set(fan, IIO_FAN_MAX_PWM);
		fan->state = fan->max_state;
	}
	if (ret)
		return dev_err_probe(dev, ret, "cannot start the fan\n");

	ret = devm_add_action_or_reset(dev, iio_fan_power_off, fan);
	if (ret)
		return ret;

	hwmon = devm_hwmon_device_register_with_info(dev, "iiofan", fan,
						     &iio_fan_chip_info, NULL);
	if (IS_ERR(hwmon))
		return dev_err_probe(dev, PTR_ERR(hwmon),
				     "cannot register the hwmon device\n");

	if (IS_ENABLED(CONFIG_THERMAL) && fan->levels) {
		cdev = devm_thermal_of_cooling_device_register(dev, 0, "iio-fan",
							       fan,
							       &iio_fan_cooling_ops);
		if (IS_ERR(cdev))
			return dev_err_probe(dev, PTR_ERR(cdev),
					     "cannot register the cooling device\n");
	}

	return 0;
}

static int iio_fan_suspend(struct device *dev)
{
	struct iio_fan *fan = dev_get_drvdata(dev);
	int ret;

	guard(mutex)(&fan->lock);
	fan->suspended_pwm = fan->pwm;
	ret = iio_fan_set(fan, 0);
	if (ret)
		fan->suspended_pwm = 0;
	return ret;
}

static int iio_fan_resume(struct device *dev)
{
	struct iio_fan *fan = dev_get_drvdata(dev);

	guard(mutex)(&fan->lock);
	return iio_fan_set(fan, fan->suspended_pwm);
}

static DEFINE_SIMPLE_DEV_PM_OPS(iio_fan_pm, iio_fan_suspend, iio_fan_resume);

static const struct of_device_id iio_fan_of_match[] = {
	{ .compatible = "io-channel-fan" },
	{ }
};
MODULE_DEVICE_TABLE(of, iio_fan_of_match);

static struct platform_driver iio_fan_driver = {
	.probe = iio_fan_probe,
	.driver = {
		.name = "iio-fan",
		.pm = pm_sleep_ptr(&iio_fan_pm),
		.of_match_table = iio_fan_of_match,
	},
};
module_platform_driver(iio_fan_driver);

MODULE_AUTHOR("Joseph Telaak <joseph@telaak.dev>");
MODULE_DESCRIPTION("Fan with its speed set by an IIO output channel");
MODULE_LICENSE("GPL");
MODULE_IMPORT_NS("IIO_CONSUMER");
