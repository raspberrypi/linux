// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * SunFounder PiPower5 power supply driver
 *
 * Copyright (c) 2026 SunFounder
 *
 * The PiPower5 is an I2C power-management board.  This driver exposes the
 * battery through the power_supply class, input/output rails as hwmon
 * channels, the power button as an input device, and forwards confirmed MCU
 * shutdown requests through the normal kernel poweroff path.
 */

#include <linux/device.h>
#include <linux/err.h>
#include <linux/hwmon.h>
#include <linux/i2c.h>
#include <linux/input.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/power_supply.h>
#include <linux/reboot.h>
#include <linux/slab.h>
#include <linux/workqueue.h>

#define DRIVER_NAME "pipower5"

/* I2C register map */
#define REG_READ_INPUT_VOLTAGE 0
#define REG_READ_INPUT_CURRENT 2
#define REG_READ_OUTPUT_VOLTAGE 4
#define REG_READ_OUTPUT_CURRENT 6
#define REG_READ_BATTERY_VOLTAGE 8
#define REG_READ_BATTERY_CURRENT 10
#define REG_READ_BATTERY_PERCENTAGE 12
#define REG_READ_BATTERY_CAPACITY 13
#define REG_READ_POWER_SOURCE 15
#define REG_READ_IS_INPUT_PLUGGED_IN 16
#define REG_READ_IS_CHARGING 18
#define REG_READ_SHUTDOWN_REQUEST 20

#define REG_READ_POWER_BUTTON_STATE 154
#define REG_WRITE_POWER_BTN_STATE 12
#define REG_WRITE_SHUTDOWN_PERCENTAGE 9

/* Shutdown request values */
#define SHUTDOWN_REQUEST_NONE 0
#define SHUTDOWN_REQUEST_LOW_BATTERY 1
#define SHUTDOWN_REQUEST_BUTTON 2
#define SHUTDOWN_REQUEST_LOW_VOLTAGE 3

#define PIPOWER5_SHUTDOWN_CONFIRM_DEFAULT 3
#define PIPOWER5_POLL_INTERVAL 1000
#define PIPOWER5_BUTTON_POLL_INTERVAL 20

#define PIPOWER5_BATTERY_VOLTAGE_MIN_PLAUSIBLE 3000
#define PIPOWER5_BATTERY_VOLTAGE_MAX_PLAUSIBLE 9600
#define PIPOWER5_BATTERY_VOLTAGE_MAX_JUMP 2000
#define PIPOWER5_BATTERY_PCT_MAX_JUMP 20
#define PIPOWER5_BATTERY_MAX_VOLTAGE 8400
#define PIPOWER5_BATTERY_MIN_VOLTAGE 6000
#define PIPOWER5_BATTERY_FULL_CHARGE_MAH 2000
#define PIPOWER5_BATTERY_CAPACITY_MIN_MAH 500
#define PIPOWER5_BATTERY_CAPACITY_MAX_MAH 20000

#define PIPOWER5_DRIVER_VERSION "2.1.7"

static unsigned int shutdown_pct = 10;
static struct pipower5_device *pipower5_instance;

static unsigned int auto_shutdown = 1;
module_param(auto_shutdown, uint, 0644);
MODULE_PARM_DESC(auto_shutdown, "Honor MCU shutdown requests (default 1)");

static unsigned int shutdown_confirm = PIPOWER5_SHUTDOWN_CONFIRM_DEFAULT;
module_param(shutdown_confirm, uint, 0644);
MODULE_PARM_DESC(shutdown_confirm, "Consecutive identical shutdown requests needed (default 3)");

struct pipower5_device {
	struct i2c_client *client;
	struct mutex lock;
	struct power_supply *power_supply;
	struct input_dev *input_dev;
	struct delayed_work poll_work;
	struct delayed_work button_poll_work;

	bool status_initialized;
	bool shutdown_started;

	u16 input_voltage;
	u16 input_current;
	u16 output_voltage;
	u16 output_current;
	u16 battery_voltage;
	u16 battery_current;
	u8 battery_percentage;
	u8 power_source;
	u8 is_input_plugged_in;
	u8 is_charging;
	u8 shutdown_request;
	u8 shutdown_candidate;
	u8 shutdown_confirm_count;
	u32 design_capacity_mah;
};

static int pipower5_read_word(struct pipower5_device *priv, u8 reg)
{
	int ret;

	ret = i2c_smbus_read_word_data(priv->client, reg);
	if (ret < 0)
		dev_err_ratelimited(&priv->client->dev, "read word 0x%02x failed: %d\n", reg, ret);
	return ret;
}

static int pipower5_read_byte(struct pipower5_device *priv, u8 reg)
{
	int ret;

	ret = i2c_smbus_read_byte_data(priv->client, reg);
	if (ret < 0)
		dev_err_ratelimited(&priv->client->dev, "read byte 0x%02x failed: %d\n", reg, ret);
	return ret;
}

static int pipower5_write_byte(struct pipower5_device *priv, u8 reg, u8 value)
{
	int ret;

	ret = i2c_smbus_write_byte_data(priv->client, reg, value);
	if (ret < 0)
		dev_err_ratelimited(&priv->client->dev,
				    "write 0x%02x to 0x%02x failed: %d\n", value, reg, ret);
	return ret;
}

static int pipower5_set_shutdown_percentage(const char *val, const struct kernel_param *kp)
{
	unsigned int pct;
	int ret;

	(void)kp;
	ret = kstrtouint(val, 0, &pct);
	if (ret)
		return ret;
	if (pct > 100)
		return -EINVAL;
	if (pipower5_instance) {
		mutex_lock(&pipower5_instance->lock);
		ret = pipower5_write_byte(pipower5_instance, REG_WRITE_SHUTDOWN_PERCENTAGE, pct);
		mutex_unlock(&pipower5_instance->lock);
		if (ret)
			return ret;
	}
	shutdown_pct = pct;
	return 0;
}

static const struct kernel_param_ops pipower5_shutdown_pct_ops = {
	.set = pipower5_set_shutdown_percentage,
	.get = param_get_uint,
};
module_param_cb(shutdown_percentage, &pipower5_shutdown_pct_ops, &shutdown_pct, 0644);
MODULE_PARM_DESC(shutdown_percentage, "Auto-shutdown battery percentage (default 10)");

static bool pipower5_voltage_plausible(struct pipower5_device *priv, u16 mv)
{
	int diff;

	if (mv < PIPOWER5_BATTERY_VOLTAGE_MIN_PLAUSIBLE ||
	    mv > PIPOWER5_BATTERY_VOLTAGE_MAX_PLAUSIBLE)
		return false;
	if (!priv->status_initialized)
		return true;
	diff = (int)mv - (int)priv->battery_voltage;
	if (diff < 0)
		diff = -diff;
	return diff <= PIPOWER5_BATTERY_VOLTAGE_MAX_JUMP;
}

static bool pipower5_percentage_plausible(struct pipower5_device *priv, u8 pct)
{
	int diff;

	if (pct > 100)
		return false;
	if (!priv->status_initialized)
		return true;
	diff = (int)pct - (int)priv->battery_percentage;
	if (diff < 0)
		diff = -diff;
	return diff <= PIPOWER5_BATTERY_PCT_MAX_JUMP;
}

static int pipower5_update_status(struct pipower5_device *priv)
{
	int ret;

	mutex_lock(&priv->lock);
	ret = pipower5_read_word(priv, REG_READ_INPUT_VOLTAGE);
	if (ret < 0)
		goto out;
	priv->input_voltage = ret;
	ret = pipower5_read_word(priv, REG_READ_INPUT_CURRENT);
	if (ret < 0)
		goto out;
	priv->input_current = ret;
	ret = pipower5_read_word(priv, REG_READ_OUTPUT_VOLTAGE);
	if (ret < 0)
		goto out;
	priv->output_voltage = ret;
	ret = pipower5_read_word(priv, REG_READ_OUTPUT_CURRENT);
	if (ret < 0)
		goto out;
	priv->output_current = ret;
	ret = pipower5_read_word(priv, REG_READ_BATTERY_VOLTAGE);
	if (ret < 0)
		goto out;
	if (pipower5_voltage_plausible(priv, (u16)ret))
		priv->battery_voltage = ret;
	else
		dev_warn_ratelimited(&priv->client->dev,
				     "ignoring implausible battery voltage %umV\n", (u16)ret);
	ret = pipower5_read_word(priv, REG_READ_BATTERY_CURRENT);
	if (ret < 0)
		goto out;
	priv->battery_current = ret;
	ret = pipower5_read_byte(priv, REG_READ_BATTERY_PERCENTAGE);
	if (ret < 0)
		goto out;
	if (pipower5_percentage_plausible(priv, (u8)ret))
		priv->battery_percentage = ret;
	else
		dev_warn_ratelimited(&priv->client->dev,
				     "ignoring implausible battery percentage %u%%\n", (u8)ret);
	ret = pipower5_read_byte(priv, REG_READ_POWER_SOURCE);
	if (ret < 0)
		goto out;
	priv->power_source = ret;
	ret = pipower5_read_byte(priv, REG_READ_IS_INPUT_PLUGGED_IN);
	if (ret < 0)
		goto out;
	priv->is_input_plugged_in = ret;
	ret = pipower5_read_byte(priv, REG_READ_IS_CHARGING);
	if (ret < 0)
		goto out;
	priv->is_charging = ret;
	ret = pipower5_read_byte(priv, REG_READ_SHUTDOWN_REQUEST);
	if (ret < 0)
		goto out;
	priv->shutdown_request = ret;

out:
	if (ret >= 0)
		priv->status_initialized = true;
	mutex_unlock(&priv->lock);
	return ret;
}

static enum power_supply_property pipower5_power_props[] = {
	POWER_SUPPLY_PROP_PRESENT,
	POWER_SUPPLY_PROP_ONLINE,
	POWER_SUPPLY_PROP_STATUS,
	POWER_SUPPLY_PROP_CAPACITY,
	POWER_SUPPLY_PROP_CAPACITY_LEVEL,
	POWER_SUPPLY_PROP_VOLTAGE_NOW,
	POWER_SUPPLY_PROP_CURRENT_NOW,
	POWER_SUPPLY_PROP_POWER_NOW,
	POWER_SUPPLY_PROP_VOLTAGE_MAX,
	POWER_SUPPLY_PROP_VOLTAGE_MIN,
	POWER_SUPPLY_PROP_VOLTAGE_MAX_DESIGN,
	POWER_SUPPLY_PROP_VOLTAGE_MIN_DESIGN,
	POWER_SUPPLY_PROP_CHARGE_FULL_DESIGN,
	POWER_SUPPLY_PROP_CHARGE_NOW,
	POWER_SUPPLY_PROP_CHARGE_FULL,
	POWER_SUPPLY_PROP_MODEL_NAME,
	POWER_SUPPLY_PROP_MANUFACTURER,
	POWER_SUPPLY_PROP_TECHNOLOGY,
	POWER_SUPPLY_PROP_SCOPE,
};

static int pipower5_power_get_property(struct power_supply *psy,
				       enum power_supply_property psp,
				       union power_supply_propval *val)
{
	struct pipower5_device *priv = power_supply_get_drvdata(psy);
	int batt_cur;

	mutex_lock(&priv->lock);
	switch (psp) {
	case POWER_SUPPLY_PROP_PRESENT:
	case POWER_SUPPLY_PROP_ONLINE:
		val->intval = 1;
		break;
	case POWER_SUPPLY_PROP_STATUS:
		if (priv->is_input_plugged_in && priv->battery_percentage >= 98)
			val->intval = POWER_SUPPLY_STATUS_FULL;
		else if (priv->is_charging)
			val->intval = POWER_SUPPLY_STATUS_CHARGING;
		else if (priv->is_input_plugged_in)
			val->intval = POWER_SUPPLY_STATUS_NOT_CHARGING;
		else
			val->intval = POWER_SUPPLY_STATUS_DISCHARGING;
		break;
	case POWER_SUPPLY_PROP_CAPACITY:
		val->intval = priv->battery_percentage;
		break;
	case POWER_SUPPLY_PROP_CAPACITY_LEVEL:
		if (priv->battery_percentage >= 90)
			val->intval = POWER_SUPPLY_CAPACITY_LEVEL_FULL;
		else if (priv->battery_percentage >= 70)
			val->intval = POWER_SUPPLY_CAPACITY_LEVEL_HIGH;
		else if (priv->battery_percentage >= 30)
			val->intval = POWER_SUPPLY_CAPACITY_LEVEL_NORMAL;
		else if (priv->battery_percentage >= 10)
			val->intval = POWER_SUPPLY_CAPACITY_LEVEL_LOW;
		else
			val->intval = POWER_SUPPLY_CAPACITY_LEVEL_CRITICAL;
		break;
	case POWER_SUPPLY_PROP_VOLTAGE_NOW:
		val->intval = priv->battery_voltage * 1000;
		break;
	case POWER_SUPPLY_PROP_CURRENT_NOW:
		val->intval = (s16)priv->battery_current * 1000;
		break;
	case POWER_SUPPLY_PROP_POWER_NOW:
		batt_cur = (s16)priv->battery_current;
		if (batt_cur < 0)
			batt_cur = -batt_cur;
		val->intval = (int)priv->battery_voltage * batt_cur;
		break;
	case POWER_SUPPLY_PROP_VOLTAGE_MAX:
	case POWER_SUPPLY_PROP_VOLTAGE_MAX_DESIGN:
		val->intval = PIPOWER5_BATTERY_MAX_VOLTAGE * 1000;
		break;
	case POWER_SUPPLY_PROP_VOLTAGE_MIN:
	case POWER_SUPPLY_PROP_VOLTAGE_MIN_DESIGN:
		val->intval = PIPOWER5_BATTERY_MIN_VOLTAGE * 1000;
		break;
	case POWER_SUPPLY_PROP_CHARGE_FULL:
	case POWER_SUPPLY_PROP_CHARGE_FULL_DESIGN:
		val->intval = priv->design_capacity_mah * 1000;
		break;
	case POWER_SUPPLY_PROP_CHARGE_NOW:
		val->intval = priv->design_capacity_mah * priv->battery_percentage * 10;
		break;
	case POWER_SUPPLY_PROP_MODEL_NAME:
		val->strval = "PiPower 5";
		break;
	case POWER_SUPPLY_PROP_MANUFACTURER:
		val->strval = "SunFounder";
		break;
	case POWER_SUPPLY_PROP_TECHNOLOGY:
		val->intval = POWER_SUPPLY_TECHNOLOGY_LION;
		break;
	case POWER_SUPPLY_PROP_SCOPE:
		val->intval = POWER_SUPPLY_SCOPE_SYSTEM;
		break;
	default:
		mutex_unlock(&priv->lock);
		return -EINVAL;
	}
	mutex_unlock(&priv->lock);
	return 0;
}

static const struct power_supply_desc pipower5_power_desc = {
	.name = DRIVER_NAME,
	.type = POWER_SUPPLY_TYPE_BATTERY,
	.properties = pipower5_power_props,
	.num_properties = ARRAY_SIZE(pipower5_power_props),
	.get_property = pipower5_power_get_property,
};

static umode_t pipower5_hwmon_is_visible(const void *data,
					 enum hwmon_sensor_types type,
					 u32 attr, int channel)
{
	if ((type == hwmon_in && attr == hwmon_in_input) ||
	    (type == hwmon_curr && attr == hwmon_curr_input) ||
	    (type == hwmon_power && attr == hwmon_power_input))
		return 0444;
	return 0;
}

static int pipower5_hwmon_read(struct device *dev, enum hwmon_sensor_types type,
			       u32 attr, int channel, long *val)
{
	struct pipower5_device *priv = dev_get_drvdata(dev);
	int batt_cur, ret = 0;

	mutex_lock(&priv->lock);
	switch (type) {
	case hwmon_in:
		if (attr != hwmon_in_input)
			ret = -EOPNOTSUPP;
		else if (channel == 0)
			*val = priv->input_voltage;
		else if (channel == 1)
			*val = priv->output_voltage;
		else if (channel == 2)
			*val = priv->battery_voltage;
		else
			ret = -EINVAL;
		break;
	case hwmon_curr:
		if (attr != hwmon_curr_input)
			ret = -EOPNOTSUPP;
		else if (channel == 0)
			*val = priv->input_current;
		else if (channel == 1)
			*val = priv->output_current;
		else if (channel == 2)
			*val = (s16)priv->battery_current;
		else
			ret = -EINVAL;
		break;
	case hwmon_power:
		if (attr != hwmon_power_input)
			ret = -EOPNOTSUPP;
		else if (channel == 0)
			*val = (long)priv->input_voltage * priv->input_current;
		else if (channel == 1)
			*val = (long)priv->output_voltage * priv->output_current;
		else if (channel == 2) {
			batt_cur = (s16)priv->battery_current;
			if (batt_cur < 0)
				batt_cur = -batt_cur;
			*val = (long)priv->battery_voltage * batt_cur;
		} else
			ret = -EINVAL;
		break;
	default:
		ret = -EOPNOTSUPP;
		break;
	}
	mutex_unlock(&priv->lock);
	return ret;
}

static const struct hwmon_ops pipower5_hwmon_ops = {
	.is_visible = pipower5_hwmon_is_visible,
	.read = pipower5_hwmon_read,
};

/*
 * Voltage channels: 0=input, 1=output, 2=battery (mV).
 * Current channels: 0=input, 1=output, 2=battery (mA).
 * Power channels: corresponding voltage * current (uW).
 */
static const struct hwmon_channel_info * const pipower5_hwmon_info[] = {
	HWMON_CHANNEL_INFO(in, HWMON_I_INPUT, HWMON_I_INPUT, HWMON_I_INPUT),
	HWMON_CHANNEL_INFO(curr, HWMON_C_INPUT, HWMON_C_INPUT, HWMON_C_INPUT),
	HWMON_CHANNEL_INFO(power, HWMON_P_INPUT, HWMON_P_INPUT, HWMON_P_INPUT),
	NULL
};

static const struct hwmon_chip_info pipower5_hwmon_chip = {
	.ops = &pipower5_hwmon_ops,
	.info = pipower5_hwmon_info,
};

static int pipower5_input_init(struct pipower5_device *priv)
{
	struct device *dev = &priv->client->dev;
	struct input_dev *input;
	int ret;

	input = devm_input_allocate_device(dev);
	if (!input)
		return -ENOMEM;
	input->name = "SunFounder PiPower5 Power Button";
	input->phys = "pipower5/input0";
	input->id.bustype = BUS_I2C;
	input_set_capability(input, EV_KEY, KEY_POWER);
	ret = input_register_device(input);
	if (ret)
		return ret;
	priv->input_dev = input;
	return 0;
}

static void pipower5_button_poll_work(struct work_struct *work)
{
	struct pipower5_device *priv = container_of(to_delayed_work(work),
						      struct pipower5_device,
						      button_poll_work);
	int state;
	bool report = false;

	mutex_lock(&priv->lock);
	state = pipower5_read_byte(priv, REG_READ_POWER_BUTTON_STATE);
	if (state > 0) {
		pipower5_write_byte(priv, REG_WRITE_POWER_BTN_STATE, 0);
		if (state == 1 || state == 2 || state == 3 || state == 5)
			report = true;
	}
	mutex_unlock(&priv->lock);

	if (report && priv->input_dev) {
		input_report_key(priv->input_dev, KEY_POWER, 1);
		input_sync(priv->input_dev);
		input_report_key(priv->input_dev, KEY_POWER, 0);
		input_sync(priv->input_dev);
	}
	queue_delayed_work(system_wq, &priv->button_poll_work,
			   msecs_to_jiffies(PIPOWER5_BUTTON_POLL_INTERVAL));
}

static bool pipower5_shutdown_request_confirmed(struct pipower5_device *priv)
{
	unsigned int need = shutdown_confirm ? shutdown_confirm : 1;
	u8 req = priv->shutdown_request;

	if (req == SHUTDOWN_REQUEST_NONE) {
		priv->shutdown_candidate = SHUTDOWN_REQUEST_NONE;
		priv->shutdown_confirm_count = 0;
		return false;
	}
	if (req != SHUTDOWN_REQUEST_LOW_BATTERY &&
	    req != SHUTDOWN_REQUEST_BUTTON &&
	    req != SHUTDOWN_REQUEST_LOW_VOLTAGE) {
		dev_warn(&priv->client->dev, "ignoring unknown shutdown request %u\n", req);
		priv->shutdown_candidate = SHUTDOWN_REQUEST_NONE;
		priv->shutdown_confirm_count = 0;
		return false;
	}
	if (req != priv->shutdown_candidate) {
		priv->shutdown_candidate = req;
		priv->shutdown_confirm_count = 1;
	} else if (priv->shutdown_confirm_count < need) {
		priv->shutdown_confirm_count++;
	}
	if (priv->shutdown_confirm_count < need)
		return false;
	return true;
}

static void pipower5_handle_shutdown(struct pipower5_device *priv)
{
	if (priv->shutdown_started)
		return;
	priv->shutdown_started = true;
	dev_warn(&priv->client->dev, "MCU requested shutdown (%u), powering off\n",
		 priv->shutdown_request);
	orderly_poweroff(true);
}

static void pipower5_poll_work(struct work_struct *work)
{
	struct pipower5_device *priv = container_of(to_delayed_work(work),
						      struct pipower5_device,
						      poll_work);
	int ret;

	ret = pipower5_update_status(priv);
	if (ret < 0)
		dev_err_ratelimited(&priv->client->dev, "failed to update status: %d\n", ret);
	else {
		power_supply_changed(priv->power_supply);
		if (auto_shutdown && pipower5_shutdown_request_confirmed(priv))
			pipower5_handle_shutdown(priv);
	}
	queue_delayed_work(system_wq, &priv->poll_work,
			   msecs_to_jiffies(PIPOWER5_POLL_INTERVAL));
}

static const struct of_device_id pipower5_of_match[] = {
	{ .compatible = "sunfounder,pipower5" },
	{ }
};
MODULE_DEVICE_TABLE(of, pipower5_of_match);

static const struct i2c_device_id pipower5_id[] = {
	{ "pipower5", 0 },
	{ }
};
MODULE_DEVICE_TABLE(i2c, pipower5_id);

static int pipower5_read_capacity(struct pipower5_device *priv)
{
	u8 cap[2];
	u32 mah;
	int ret;

	priv->design_capacity_mah = PIPOWER5_BATTERY_FULL_CHARGE_MAH;
	ret = i2c_smbus_read_i2c_block_data(priv->client,
					    REG_READ_BATTERY_CAPACITY, sizeof(cap), cap);
	if (ret != sizeof(cap))
		return ret < 0 ? ret : -EIO;
	mah = (u32)cap[0] | ((u32)cap[1] << 8);
	if (mah < PIPOWER5_BATTERY_CAPACITY_MIN_MAH || mah > PIPOWER5_BATTERY_CAPACITY_MAX_MAH)
		return -EINVAL;
	priv->design_capacity_mah = mah;
	return 0;
}

static int pipower5_probe(struct i2c_client *client)
{
	struct device *dev = &client->dev;
	struct pipower5_device *priv;
	struct power_supply_config psy_cfg = { };
	int ret;

	if (!i2c_check_functionality(client->adapter, I2C_FUNC_SMBUS_BYTE_DATA |
						      I2C_FUNC_SMBUS_WORD_DATA))
		return dev_err_probe(dev, -EOPNOTSUPP, "I2C adapter lacks SMBus byte/word data\n");

	priv = devm_kzalloc(dev, sizeof(*priv), GFP_KERNEL);
	if (!priv)
		return -ENOMEM;
	priv->client = client;
	mutex_init(&priv->lock);
	i2c_set_clientdata(client, priv);

	ret = pipower5_read_capacity(priv);
	if (ret < 0)
		dev_info(dev, "using default battery capacity %u mAh\n",
			 PIPOWER5_BATTERY_FULL_CHARGE_MAH);
	ret = pipower5_update_status(priv);
	if (ret < 0)
		return dev_err_probe(dev, ret, "failed to read initial status\n");

	ret = pipower5_write_byte(priv, REG_WRITE_SHUTDOWN_PERCENTAGE,
				  clamp_t(u8, shutdown_pct, 0, 100));
	if (ret < 0)
		dev_warn(dev, "failed to set shutdown threshold: %d\n", ret);

	psy_cfg.drv_data = priv;
	priv->power_supply = power_supply_register(dev, &pipower5_power_desc, &psy_cfg);
	if (IS_ERR(priv->power_supply))
		return dev_err_probe(dev, PTR_ERR(priv->power_supply),
				     "failed to register power supply\n");

	ret = PTR_ERR_OR_ZERO(devm_hwmon_device_register_with_info(dev,
								  DRIVER_NAME "_rails", priv,
								  &pipower5_hwmon_chip, NULL));
	if (ret) {
		power_supply_unregister(priv->power_supply);
		return dev_err_probe(dev, ret, "failed to register hwmon\n");
	}

	ret = pipower5_input_init(priv);
	if (ret) {
		power_supply_unregister(priv->power_supply);
		return dev_err_probe(dev, ret, "failed to register input device\n");
	}

	INIT_DELAYED_WORK(&priv->poll_work, pipower5_poll_work);
	INIT_DELAYED_WORK(&priv->button_poll_work, pipower5_button_poll_work);
	queue_delayed_work(system_wq, &priv->poll_work,
			   msecs_to_jiffies(PIPOWER5_POLL_INTERVAL));
	queue_delayed_work(system_wq, &priv->button_poll_work,
			   msecs_to_jiffies(PIPOWER5_BUTTON_POLL_INTERVAL));

	pipower5_instance = priv;
	dev_info(dev, "PiPower5 power supply v%s initialized\n", PIPOWER5_DRIVER_VERSION);
	return 0;
}

static void pipower5_remove(struct i2c_client *client)
{
	struct pipower5_device *priv = i2c_get_clientdata(client);

	cancel_delayed_work_sync(&priv->poll_work);
	cancel_delayed_work_sync(&priv->button_poll_work);
	if (priv->input_dev)
		input_unregister_device(priv->input_dev);
	power_supply_unregister(priv->power_supply);
	if (pipower5_instance == priv)
		pipower5_instance = NULL;
	dev_info(&client->dev, "PiPower5 power supply removed\n");
}

static struct i2c_driver pipower5_driver = {
	.driver = {
		.name = DRIVER_NAME,
		.of_match_table = of_match_ptr(pipower5_of_match),
	},
	.probe = pipower5_probe,
	.remove = pipower5_remove,
	.id_table = pipower5_id,
};

module_i2c_driver(pipower5_driver);

MODULE_AUTHOR("SunFounder <service@sunfounder.com>");
MODULE_DESCRIPTION("SunFounder PiPower5 power supply driver");
MODULE_LICENSE("GPL");
MODULE_VERSION(PIPOWER5_DRIVER_VERSION);
