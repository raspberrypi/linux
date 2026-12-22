// SPDX-License-Identifier: GPL-2.0
/*
 * Sitronix ST7123 touchscreen controller driver
 *
 * Copyright (C) 2018 Sitronix Technology Co., Ltd.
 * Copyright (C) 2026 Waveshare International Limited
 */

#include <linux/delay.h>
#include <linux/gpio/consumer.h>
#include <linux/i2c.h>
#include <linux/input.h>
#include <linux/input/mt.h>
#include <linux/input/touchscreen.h>
#include <linux/interrupt.h>
#include <linux/module.h>
#include <linux/slab.h>

#if IS_ENABLED(CONFIG_DRM_PANEL)
#include <drm/drm_panel.h>
#endif

#define ST7123_TS_NAME			"st7123"

#define ST7123_STATUS_REG		0x0001
#define ST7123_DEVICE_CONTROL_REG	0x0002
#define ST7123_X_RESOLUTION_HIGH	0x0005
#define ST7123_MAX_NUM_TOUCHES		0x0009
#define ST7123_TOUCH_INFO		0x0010
#define ST7123_MISC_INFO		0x00f0
#define ST7123_CHIP_ID			0x00f4
#define ST7123_MISC_CONTROL_REG		0x00f1
#define ST7123_MISC_SWU_FLAG		BIT(7)
#define ST7123_SWK_POLL_INTERVAL_MS	200
#define ST7123_SWK_GESTURE_ID_NONE	0x00
#define ST7123_SWK_GESTURE_FAIL		0xff

#define ST7123_MISC_COORD_CHKSUM	BIT(4)
#define ST7123_MAX_SUPPORTED_TOUCHES	10
#define ST7123_DEFAULT_MAX_TOUCHES	10
#define ST7123_DEFAULT_X_RES		720
#define ST7123_DEFAULT_Y_RES		1560
#define ST7123_POLL_INTERVAL_MS		17
#define ST7123_TOUCH_STRIDE		7
#define ST7123_TOUCH_HEADER_LEN		4
#define ST7123_CHECKSUM_SEED		0x5a

struct st7123_ts_data {
	struct i2c_client *client;
	struct input_dev *input;
	struct gpio_desc *reset_gpio;
	struct touchscreen_properties prop;
	/* Serializes register access from IRQ/polling and PM paths. */
	struct mutex lock;
	u8 max_touches;
	bool has_coord_checksum;
	bool suspended;
	bool swk_active;
	u8 swk_last_gesture;
#if IS_ENABLED(CONFIG_DRM_PANEL)
	struct drm_panel_follower panel_follower;
#endif
	u8 coord_buf[ST7123_TOUCH_HEADER_LEN +
		     ST7123_MAX_SUPPORTED_TOUCHES * ST7123_TOUCH_STRIDE + 1];
};

#if IS_ENABLED(CONFIG_DRM_PANEL)
static const struct drm_panel_follower_funcs st7123_panel_follower_funcs;
#endif

static int st7123_read(struct st7123_ts_data *ts, u16 reg, void *buf, u16 len)
{
	struct i2c_client *client = ts->client;
	u8 addr[2] = { reg >> 8, reg & 0xff };
	struct i2c_msg msg[] = {
		{
			.addr = client->addr,
			.len = sizeof(addr),
			.buf = addr,
		},
		{
			.addr = client->addr,
			.flags = I2C_M_RD,
			.len = len,
			.buf = buf,
		},
	};
	int ret;

	ret = i2c_transfer(client->adapter, msg, ARRAY_SIZE(msg));
	if (ret != ARRAY_SIZE(msg))
		return ret < 0 ? ret : -EIO;

	return 0;
}

static int st7123_write(struct st7123_ts_data *ts, u16 reg, const void *buf,
			u16 len)
{
	struct i2c_client *client = ts->client;
	u8 *data;
	int ret;

	data = kmalloc(len + 2, GFP_KERNEL);
	if (!data)
		return -ENOMEM;

	data[0] = reg >> 8;
	data[1] = reg & 0xff;
	memcpy(&data[2], buf, len);

	ret = i2c_master_send(client, data, len + 2);
	kfree(data);

	if (ret != len + 2)
		return ret < 0 ? ret : -EIO;

	return 0;
}

static u8 st7123_checksum(const u8 *buf, int len)
{
	u16 checksum = ST7123_CHECKSUM_SEED;
	u8 low;
	int i;

	for (i = 0; i < len; i++) {
		checksum += buf[i];
		low = checksum & 0xff;
		low = (low >> 7) | (low << 1);
		checksum = (checksum & 0xff00) | low;
	}

	return checksum & 0xff;
}

static void st7123_reset(struct st7123_ts_data *ts)
{
	if (!ts->reset_gpio)
		return;

	gpiod_set_value_cansleep(ts->reset_gpio, 1);
	fsleep(10000);
	gpiod_set_value_cansleep(ts->reset_gpio, 0);
	msleep(150);
}

static int st7123_read_resolution(struct st7123_ts_data *ts, u16 *x, u16 *y)
{
	u8 buf[4];
	int ret;

	ret = st7123_read(ts, ST7123_X_RESOLUTION_HIGH, buf, sizeof(buf));
	if (ret)
		return ret;

	*x = ((buf[0] & 0x3f) << 8) | buf[1];
	*y = ((buf[2] & 0x3f) << 8) | buf[3];

	if (!*x || !*y)
		return -EINVAL;

	return 0;
}

static int st7123_read_max_touches(struct st7123_ts_data *ts)
{
	u8 max_touches;
	int ret;

	ret = st7123_read(ts, ST7123_MAX_NUM_TOUCHES, &max_touches,
			  sizeof(max_touches));
	if (ret)
		return ret;

	if (!max_touches || max_touches > ST7123_MAX_SUPPORTED_TOUCHES)
		max_touches = ST7123_DEFAULT_MAX_TOUCHES;

	ts->max_touches = max_touches;

	return 0;
}

static int st7123_read_misc_info(struct st7123_ts_data *ts)
{
	u8 misc;
	int ret;

	ret = st7123_read(ts, ST7123_MISC_INFO, &misc, sizeof(misc));
	if (ret)
		return ret;

	ts->has_coord_checksum = misc & ST7123_MISC_COORD_CHKSUM;

	return 0;
}

static int st7123_check_id(struct st7123_ts_data *ts)
{
	struct device *dev = &ts->client->dev;
	u8 chip_id;
	int ret;

	ret = st7123_read(ts, ST7123_CHIP_ID, &chip_id, sizeof(chip_id));
	if (ret)
		return ret;

	dev_dbg(dev, "chip id 0x%02x\n", chip_id);

	return 0;
}

static int st7123_wait_ready(struct st7123_ts_data *ts)
{
	u8 status;
	int ret;
	int i;

	for (i = 0; i < 10; i++) {
		ret = st7123_read(ts, ST7123_STATUS_REG, &status,
				  sizeof(status));
		if (!ret && ((status & 0x0f) == 0x00 || (status & 0x0f) == 0x04))
			return 0;

		msleep(50);
	}

	return ret ?: -ETIMEDOUT;
}

static void st7123_report_all_up(struct st7123_ts_data *ts)
{
	int i;

	for (i = 0; i < ts->max_touches; i++) {
		input_mt_slot(ts->input, i);
		input_mt_report_slot_state(ts->input, MT_TOOL_FINGER, false);
	}

	input_mt_sync_frame(ts->input);
	input_sync(ts->input);
}

static int st7123_report_touch_data(struct st7123_ts_data *ts)
{
	struct device *dev = &ts->client->dev;
	int read_len;
	int ret;
	int i;

	read_len = ST7123_TOUCH_HEADER_LEN +
		   ts->max_touches * ST7123_TOUCH_STRIDE;
	if (ts->has_coord_checksum)
		read_len++;

	ret = st7123_read(ts, ST7123_TOUCH_INFO, ts->coord_buf, read_len);
	if (ret) {
		dev_warn(dev, "failed to read touch data: %d\n", ret);
		return ret;
	}

	if (ts->coord_buf[0] & BIT(7)) {
		dev_warn(dev, "controller requested reset\n");
		st7123_report_all_up(ts);
		st7123_reset(ts);
		return -EIO;
	}

	if (ts->has_coord_checksum) {
		u8 checksum;

		checksum = st7123_checksum(ts->coord_buf, read_len - 1);
		if (checksum != ts->coord_buf[read_len - 1]) {
			return -EIO;
		}
	}

	for (i = 0; i < ts->max_touches; i++) {
		u8 *p = &ts->coord_buf[ST7123_TOUCH_HEADER_LEN +
				       i * ST7123_TOUCH_STRIDE];
		u16 x;
		u16 y;

		input_mt_slot(ts->input, i);

		if (!(p[0] & BIT(7))) {
			input_mt_report_slot_state(ts->input, MT_TOOL_FINGER,
						   false);
			continue;
		}

		x = ((p[0] & 0x3f) << 8) | p[1];
		y = ((p[2] & 0x3f) << 8) | p[3];

		input_mt_report_slot_state(ts->input, MT_TOOL_FINGER, true);
		touchscreen_report_pos(ts->input, &ts->prop, x, y, true);
		input_report_abs(ts->input, ABS_MT_TOUCH_MAJOR, max_t(u8, p[4], 1));
	}

	input_mt_sync_frame(ts->input);
	input_sync(ts->input);

	return 0;
}

static int st7123_set_smart_wake_up(struct st7123_ts_data *ts, bool enable)
{
	u8 ctrl;
	int ret;

	ret = st7123_read(ts, ST7123_MISC_CONTROL_REG, &ctrl, sizeof(ctrl));
	if (ret)
		return ret;

	if (enable)
		ctrl |= ST7123_MISC_SWU_FLAG;
	else
		ctrl &= ~ST7123_MISC_SWU_FLAG;

	return st7123_write(ts, ST7123_MISC_CONTROL_REG, &ctrl, sizeof(ctrl));
}

static void st7123_report_wake_tap(struct st7123_ts_data *ts)
{
	input_mt_slot(ts->input, 0);
	input_mt_report_slot_state(ts->input, MT_TOOL_FINGER, true);
	input_sync(ts->input);

	input_mt_slot(ts->input, 0);
	input_mt_report_slot_state(ts->input, MT_TOOL_FINGER, false);
	input_sync(ts->input);
}

static int st7123_report_swk(struct st7123_ts_data *ts)
{
	struct device *dev = &ts->client->dev;
	int read_len;
	int ret;
	u8 gesture;

	read_len = ST7123_TOUCH_HEADER_LEN +
		   ts->max_touches * ST7123_TOUCH_STRIDE;
	if (ts->has_coord_checksum)
		read_len++;

	ret = st7123_read(ts, ST7123_TOUCH_INFO, ts->coord_buf, read_len);
	if (ret) {
		dev_warn(dev, "failed to read gesture data: %d\n", ret);
		return ret;
	}

	gesture = ts->coord_buf[2];

	if (gesture == ST7123_SWK_GESTURE_ID_NONE ||
	    gesture == ST7123_SWK_GESTURE_FAIL)
		return 0;

	if (gesture == ts->swk_last_gesture)
		return 0;

	dev_info(dev, "wake gesture 0x%02x\n", gesture);

	st7123_report_wake_tap(ts);
	ts->swk_last_gesture = gesture;

	return 0;
}

static void st7123_poll(struct input_dev *input)
{
	struct st7123_ts_data *ts = input_get_drvdata(input);

	mutex_lock(&ts->lock);
	if (ts->swk_active)
		st7123_report_swk(ts);
	else if (!ts->suspended)
		st7123_report_touch_data(ts);
	mutex_unlock(&ts->lock);
}

static irqreturn_t st7123_irq_thread(int irq, void *dev_id)
{
	struct st7123_ts_data *ts = dev_id;

	mutex_lock(&ts->lock);
	if (ts->swk_active)
		st7123_report_swk(ts);
	else if (!ts->suspended)
		st7123_report_touch_data(ts);
	mutex_unlock(&ts->lock);

	return IRQ_HANDLED;
}

static int st7123_powerdown(struct st7123_ts_data *ts, bool powerdown)
{
	u8 ctrl;
	int ret;

	ret = st7123_read(ts, ST7123_DEVICE_CONTROL_REG, &ctrl, sizeof(ctrl));
	if (ret)
		return ret;

	if (powerdown)
		ctrl |= BIT(1);
	else
		ctrl &= ~BIT(1);

	return st7123_write(ts, ST7123_DEVICE_CONTROL_REG, &ctrl, sizeof(ctrl));
}

static int st7123_probe(struct i2c_client *client)
{
	struct device *dev = &client->dev;
	struct st7123_ts_data *ts;
	struct input_dev *input;
	u16 max_x = ST7123_DEFAULT_X_RES;
	u16 max_y = ST7123_DEFAULT_Y_RES;
	int ret;

	if (!i2c_check_functionality(client->adapter, I2C_FUNC_I2C))
		return dev_err_probe(dev, -EIO, "I2C transfers not supported\n");

	ts = devm_kzalloc(dev, sizeof(*ts), GFP_KERNEL);
	if (!ts)
		return -ENOMEM;

	input = devm_input_allocate_device(dev);
	if (!input)
		return -ENOMEM;

	ts->client = client;
	ts->input = input;
	ts->max_touches = ST7123_DEFAULT_MAX_TOUCHES;
	mutex_init(&ts->lock);
	i2c_set_clientdata(client, ts);

	ts->reset_gpio = devm_gpiod_get_optional(dev, "reset", GPIOD_OUT_LOW);
	if (IS_ERR(ts->reset_gpio))
		return dev_err_probe(dev, PTR_ERR(ts->reset_gpio),
				     "failed to request reset GPIO\n");

	st7123_reset(ts);

	ret = st7123_wait_ready(ts);
	if (ret)
		return dev_err_probe(dev, -EPROBE_DEFER, "controller not ready\n");

	ret = st7123_check_id(ts);
	if (ret)
		return dev_err_probe(dev, ret, "failed to read chip id\n");

	ret = st7123_read_resolution(ts, &max_x, &max_y);
	if (ret)
		dev_warn(dev, "using default resolution: %d\n", ret);

	ret = st7123_read_max_touches(ts);
	if (ret)
		dev_warn(dev, "using default touch count: %d\n", ret);

	ret = st7123_read_misc_info(ts);
	if (ret)
		dev_warn(dev, "failed to read misc info: %d\n", ret);

	input->name = devm_kasprintf(dev, GFP_KERNEL,
								"%s Sitronix ST7123 Touchscreen",
								dev_name(dev));
	if (!input->name)
		return -ENOMEM;
	input->id.bustype = BUS_I2C;
	input->dev.parent = dev;
	input_set_drvdata(input, ts);

	input_set_abs_params(input, ABS_MT_POSITION_X, 0, max_x - 1, 0, 0);
	input_set_abs_params(input, ABS_MT_POSITION_Y, 0, max_y - 1, 0, 0);
	input_set_abs_params(input, ABS_MT_TOUCH_MAJOR, 0, 255, 0, 0);
	touchscreen_parse_properties(input, true, &ts->prop);

	ret = input_mt_init_slots(input, ts->max_touches,
				  INPUT_MT_DIRECT | INPUT_MT_DROP_UNUSED);
	if (ret)
		return dev_err_probe(dev, ret, "failed to initialize MT slots\n");

	if (client->irq) {
		ret = devm_request_threaded_irq(dev, client->irq, NULL,
						st7123_irq_thread,
						IRQF_ONESHOT,
						client->name, ts);
		if (ret)
			return dev_err_probe(dev, ret, "failed to request IRQ\n");
	} else {
		ret = input_setup_polling(input, st7123_poll);
		if (ret)
			return dev_err_probe(dev, ret, "failed to set up polling\n");

		input_set_poll_interval(input, ST7123_POLL_INTERVAL_MS);
	}

#if IS_ENABLED(CONFIG_DRM_PANEL)
	ts->panel_follower.funcs = &st7123_panel_follower_funcs;
	ret = devm_drm_panel_add_follower(dev, &ts->panel_follower);
	if (ret)
		return dev_err_probe(dev, ret, "failed to add panel follower\n");
#endif

	ret = input_register_device(input);
	if (ret)
		return dev_err_probe(dev, ret, "failed to register input\n");

	return 0;
}

static void st7123_shutdown(struct i2c_client *client)
{
	struct st7123_ts_data *ts = i2c_get_clientdata(client);

	if (!ts->reset_gpio)
		return;

	gpiod_set_value_cansleep(ts->reset_gpio, 1);
}

static int st7123_suspend(struct device *dev)
{
	struct i2c_client *client = to_i2c_client(dev);
	struct st7123_ts_data *ts = i2c_get_clientdata(client);
	bool wakeup = device_may_wakeup(dev);

	if (client->irq) {
		if (wakeup)
			enable_irq_wake(client->irq);
		else
			disable_irq(client->irq);
	}

	mutex_lock(&ts->lock);
	if (ts->suspended) {
		mutex_unlock(&ts->lock);
		return 0;
	}
	ts->suspended = true;
	st7123_report_all_up(ts);
	st7123_set_smart_wake_up(ts, true);
	st7123_powerdown(ts, true);
	ts->swk_active = true;
	input_set_poll_interval(ts->input, ST7123_SWK_POLL_INTERVAL_MS);
	mutex_unlock(&ts->lock);

	return 0;
}

static int st7123_resume(struct device *dev)
{
	struct i2c_client *client = to_i2c_client(dev);
	struct st7123_ts_data *ts = i2c_get_clientdata(client);
	bool wakeup = device_may_wakeup(dev);

	mutex_lock(&ts->lock);
	if (!ts->suspended) {
		mutex_unlock(&ts->lock);
		return 0;
	}

	if (ts->swk_active) {
		st7123_powerdown(ts, false);
		ts->swk_active = false;
		ts->swk_last_gesture = 0;
		input_set_poll_interval(ts->input, ST7123_POLL_INTERVAL_MS);
	} else if (!wakeup) {
		st7123_powerdown(ts, false);
		st7123_reset(ts);
	}
	ts->suspended = false;
	mutex_unlock(&ts->lock);

	if (client->irq) {
		if (wakeup)
			disable_irq_wake(client->irq);
		else
			enable_irq(client->irq);
	}

	return 0;
}

#if IS_ENABLED(CONFIG_DRM_PANEL)
static int st7123_panel_prepared(struct drm_panel_follower *follower)
{
	struct st7123_ts_data *ts = container_of(follower,
					struct st7123_ts_data,
					panel_follower);
	return st7123_resume(&ts->client->dev);
}

static int st7123_panel_unpreparing(struct drm_panel_follower *follower)
{
	struct st7123_ts_data *ts = container_of(follower,
					struct st7123_ts_data,
					panel_follower);
	return st7123_suspend(&ts->client->dev);
}

static const struct drm_panel_follower_funcs st7123_panel_follower_funcs = {
	.panel_prepared = st7123_panel_prepared,
	.panel_unpreparing = st7123_panel_unpreparing,
};
#endif

static DEFINE_SIMPLE_DEV_PM_OPS(st7123_pm_ops, st7123_suspend, st7123_resume);

static const struct i2c_device_id st7123_id[] = {
	{ "st7123" },
	{ }
};
MODULE_DEVICE_TABLE(i2c, st7123_id);

static const struct of_device_id st7123_of_match[] = {
	{ .compatible = "sitronix,st7123" },
	{ }
};
MODULE_DEVICE_TABLE(of, st7123_of_match);

static struct i2c_driver st7123_driver = {
	.probe = st7123_probe,
	.shutdown = st7123_shutdown,
	.id_table = st7123_id,
	.driver = {
		.name = ST7123_TS_NAME,
		.of_match_table = st7123_of_match,
		.pm = pm_sleep_ptr(&st7123_pm_ops),
		.probe_type = PROBE_PREFER_ASYNCHRONOUS,
	},
};
module_i2c_driver(st7123_driver);

MODULE_AUTHOR("Sitronix Technology Co., Ltd.");
MODULE_DESCRIPTION("Sitronix ST7123 touchscreen controller driver");
MODULE_LICENSE("GPL");
