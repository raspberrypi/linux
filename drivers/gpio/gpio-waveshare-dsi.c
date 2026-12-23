// SPDX-License-Identifier: GPL-2.0
/*
 * Copyright (C) 2024 Waveshare International Limited
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 */

#include <linux/backlight.h>
#include <linux/delay.h>
#include <linux/err.h>
#include <linux/fb.h>
#include <linux/gpio/driver.h>
#include <linux/i2c.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/regmap.h>

/* I2C registers of the microcontroller. */
#define REG_TP		0x94
#define REG_LCD		0x95
#define REG_PWM		0x96
#define REG_SIZE	0x97
#define REG_ID		0x98
#define REG_VERSION	0x99

enum {
	GPIO_AVDD = 0,
	GPIO_PANEL_RESET = 1,
	GPIO_BL_ENABLE = 2,
	GPIO_IOVCC = 4,
	GPIO_VCC = 8,
	GPIO_TS_RESET = 9,
};

#define NUM_GPIO 16

struct waveshare_gpio_info {
	const struct regmap_config *regmap_config;
	bool read_id;
	bool power_off_on_shutdown;
	unsigned int xfer_delay_us;
};

struct waveshare_gpio {
	struct mutex dir_lock;
	struct mutex pwr_lock;
	struct mutex xfer_lock;		/* serialises register writes */
	struct regmap *regmap;
	const struct waveshare_gpio_info *info;
	u16 poweron_state;

	struct gpio_chip gc;
};

static const struct regmap_config waveshare_gpio_regmap_config = {
	.reg_bits = 8,
	.val_bits = 8,
	.max_register = REG_VERSION,
};

static const struct regmap_range freenove_fnk0118c_no_rd_ranges[] = {
	regmap_reg_range(0, REG_VERSION),
};

static const struct regmap_access_table freenove_fnk0118c_rd_table = {
	.no_ranges = freenove_fnk0118c_no_rd_ranges,
	.n_no_ranges = ARRAY_SIZE(freenove_fnk0118c_no_rd_ranges),
};

/* Keeps debugfs from issuing repeated-start reads */
static const struct regmap_config freenove_fnk0118c_regmap_config = {
	.reg_bits = 8,
	.val_bits = 8,
	.max_register = REG_VERSION,
	.rd_table = &freenove_fnk0118c_rd_table,
};

static int waveshare_gpio_get(struct waveshare_gpio *state, unsigned int offset)
{
	u16 pwr_state;

	guard(mutex)(&state->pwr_lock);
	pwr_state = state->poweron_state & BIT(offset);

	return !!pwr_state;
}

static int waveshare_gpio_write(struct waveshare_gpio *state, unsigned int reg,
				unsigned int val)
{
	int err;

	guard(mutex)(&state->xfer_lock);

	err = regmap_write(state->regmap, reg, val);
	if (state->info->xfer_delay_us)
		fsleep(state->info->xfer_delay_us);

	return err;
}

static int waveshare_gpio_set(struct waveshare_gpio *state, unsigned int offset, int value)
{
	u16 last_val;
	int err;

	guard(mutex)(&state->pwr_lock);

	last_val = state->poweron_state;
	if (value)
		last_val |= BIT(offset);
	else
		last_val &= ~BIT(offset);

	state->poweron_state = last_val;

	err = waveshare_gpio_write(state, REG_TP, last_val >> 8);
	if (!err)
		err = waveshare_gpio_write(state, REG_LCD, last_val & 0xff);

	return err;
}

static int waveshare_gpio_gpio_get_direction(struct gpio_chip *gc, unsigned int offset)
{
	return GPIO_LINE_DIRECTION_OUT;
}

static int waveshare_gpio_gpio_get(struct gpio_chip *gc, unsigned int offset)
{
	struct waveshare_gpio *state = gpiochip_get_data(gc);

	return waveshare_gpio_get(state, offset);
}

static int waveshare_gpio_gpio_set(struct gpio_chip *gc, unsigned int offset, int value)
{
	struct waveshare_gpio *state = gpiochip_get_data(gc);

	return waveshare_gpio_set(state, offset, value);
}

static int waveshare_gpio_update_status(struct backlight_device *bl)
{
	struct waveshare_gpio *state = bl_get_data(bl);
	int brightness = backlight_get_brightness(bl);

	waveshare_gpio_set(state, GPIO_BL_ENABLE, brightness);

	return waveshare_gpio_write(state, REG_PWM, brightness);
}

static const struct backlight_ops waveshare_gpio_bl = {
	.update_status = waveshare_gpio_update_status,
};

static int waveshare_gpio_read_id(struct device *dev, struct regmap *regmap)
{
	unsigned int data;
	int ret;

	ret = regmap_read(regmap, REG_ID, &data);
	if (ret < 0)
		return dev_err_probe(dev, ret, "Failed to read register\n");

	dev_dbg(dev, "waveshare panel hw id = 0x%x\n", data);

	ret = regmap_read(regmap, REG_SIZE, &data);
	if (ret < 0)
		return dev_err_probe(dev, ret, "Failed to read register\n");

	dev_dbg(dev, "waveshare panel size = %d\n", data);

	ret = regmap_read(regmap, REG_VERSION, &data);
	if (ret < 0)
		return dev_err_probe(dev, ret, "Failed to read register\n");

	dev_dbg(dev, "waveshare panel mcu version = 0x%x\n", data);

	return 0;
}

static int waveshare_gpio_probe(struct i2c_client *i2c)
{
	struct backlight_properties props = {};
	struct waveshare_gpio *state;
	struct device *dev = &i2c->dev;
	struct backlight_device *bl;
	struct regmap *regmap;
	int ret;

	state = devm_kzalloc(dev, sizeof(*state), GFP_KERNEL);
	if (!state)
		return -ENOMEM;

	state->info = i2c_get_match_data(i2c);
	if (!state->info)
		return -ENODEV;

	ret = devm_mutex_init(dev, &state->dir_lock);
	if (ret)
		return ret;

	ret = devm_mutex_init(dev, &state->pwr_lock);
	if (ret)
		return ret;

	ret = devm_mutex_init(dev, &state->xfer_lock);
	if (ret)
		return ret;

	regmap = devm_regmap_init_i2c(i2c, state->info->regmap_config);
	if (IS_ERR(regmap))
		return dev_err_probe(dev, PTR_ERR(regmap), "Failed to allocate register map\n");

	state->regmap = regmap;
	i2c_set_clientdata(i2c, state);

	if (state->info->read_id) {
		ret = waveshare_gpio_read_id(dev, regmap);
		if (ret)
			return ret;
	}

	ret = waveshare_gpio_set(state, GPIO_TS_RESET, 1);
	if (ret)
		return dev_err_probe(dev, ret, "Failed to program GPIOs\n");

	msleep(20);

	state->gc.parent = dev;
	state->gc.label = i2c->name;
	state->gc.owner = THIS_MODULE;
	state->gc.base = -1;
	state->gc.ngpio = NUM_GPIO;

	/* it is output only */
	state->gc.get = waveshare_gpio_gpio_get;
	state->gc.set = waveshare_gpio_gpio_set;
	state->gc.get_direction = waveshare_gpio_gpio_get_direction;
	state->gc.can_sleep = true;

	ret = devm_gpiochip_add_data(dev, &state->gc, state);
	if (ret)
		return dev_err_probe(dev, ret, "Failed to create gpiochip\n");

	props.type = BACKLIGHT_RAW;
	props.max_brightness = 255;
	props.brightness = 255;
	bl = devm_backlight_device_register(dev, dev_name(dev), dev, state,
					    &waveshare_gpio_bl, &props);
	return PTR_ERR_OR_ZERO(bl);
}

static void waveshare_gpio_shutdown(struct i2c_client *i2c)
{
	struct waveshare_gpio *state = i2c_get_clientdata(i2c);

	if (!state->info->power_off_on_shutdown)
		return;

	guard(mutex)(&state->pwr_lock);
	state->poweron_state = 0;

	waveshare_gpio_write(state, REG_PWM, 0);
	waveshare_gpio_write(state, REG_TP, 0);
	waveshare_gpio_write(state, REG_LCD, 0);
}

/* The Freenove MCU rejects repeated-start reads and needs >= 1 ms between transfers */
static const struct waveshare_gpio_info freenove_fnk0118c_info = {
	.regmap_config = &freenove_fnk0118c_regmap_config,
	.power_off_on_shutdown = true,
	.xfer_delay_us = 1000,
};

static const struct waveshare_gpio_info waveshare_dsi_touch_info = {
	.regmap_config = &waveshare_gpio_regmap_config,
	.read_id = true,
};

static const struct of_device_id waveshare_gpio_dt_ids[] = {
	{ .compatible = "freenove,fnk0118c", .data = &freenove_fnk0118c_info },
	{ .compatible = "waveshare,dsi-touch-gpio", .data = &waveshare_dsi_touch_info },
	{},
};
MODULE_DEVICE_TABLE(of, waveshare_gpio_dt_ids);

/* For devices created without firmware description, e.g. through sysfs */
static const struct i2c_device_id waveshare_gpio_i2c_ids[] = {
	{ .name = "fnk0118c", .driver_data = (kernel_ulong_t)&freenove_fnk0118c_info },
	{ .name = "dsi-touch-gpio", .driver_data = (kernel_ulong_t)&waveshare_dsi_touch_info },
	{}
};
MODULE_DEVICE_TABLE(i2c, waveshare_gpio_i2c_ids);

static struct i2c_driver waveshare_gpio_regulator_driver = {
	.driver = {
		.name = "waveshare-regulator",
		.of_match_table = of_match_ptr(waveshare_gpio_dt_ids),
	},
	.probe = waveshare_gpio_probe,
	.shutdown = waveshare_gpio_shutdown,
	.id_table = waveshare_gpio_i2c_ids,
};

module_i2c_driver(waveshare_gpio_regulator_driver);

MODULE_DESCRIPTION("GPIO controller driver for Waveshare DSI touch panels");
MODULE_LICENSE("GPL");
