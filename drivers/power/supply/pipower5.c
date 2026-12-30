/* SPDX-License-Identifier: GPL-2.0-or-later */
#include <linux/device.h>
#include <linux/file.h>
#include <linux/fs.h>
#include <linux/hwmon-sysfs.h>
#include <linux/hwmon.h>
#include <linux/i2c.h>
#include <linux/init.h>
#include <linux/input.h>
#include <linux/jiffies.h>
#include <linux/kernel.h>
#include <linux/kmod.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/power_supply.h>
#include <linux/reboot.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/sysfs.h>
#include <linux/timer.h>
#include <linux/workqueue.h>

/*
 * PiPower5 I2C Driver Header
 *
 * Copyright (c) 2026 Your Name <your.email@example.com>
 * Based on various power supply drivers in the Linux kernel
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 */

/* I2C Register definitions */
#define REG_READ_INPUT_VOLTAGE 0 /* 16-bit, unit: mV */
#define REG_READ_INPUT_CURRENT 2 /* 16-bit, unit: mA */
#define REG_READ_OUTPUT_VOLTAGE 4 /* 16-bit, unit: mV */
#define REG_READ_OUTPUT_CURRENT 6 /* 16-bit, unit: mA */
#define REG_READ_BATTERY_VOLTAGE 8 /* 16-bit, unit: mV */
#define REG_READ_BATTERY_CURRENT 10 /* 16-bit, unit: mA */
#define REG_READ_BATTERY_PERCENTAGE 12 /* 8-bit, unit: % */
#define REG_READ_BATTERY_CAPACITY \
	13 /* battery full capacity, 16-bit little endian (mAh) */
#define REG_WRITE_BATTERY_CAPACITY_L 16 /* write command: capacity low byte */
#define REG_WRITE_BATTERY_CAPACITY_H \
	17 /* write command: capacity high byte (triggers save) */
#define REG_READ_POWER_SOURCE 15 /* 8-bit, 0=USB, 1=Battery */
#define REG_READ_IS_INPUT_PLUGGED_IN 16 /* 8-bit, 0=Not plugged, 1=Plugged */
#define REG_READ_IS_CHARGING 18 /* 8-bit, 0=Not charging, 1=Charging */
#define REG_READ_SHUTDOWN_REQUEST 20 /* 8-bit, 0=No, 1=Yes */

#define REG_READ_FIRMWARE_VERSION_MAJOR 128
#define REG_READ_FIRMWARE_VERSION_MINOR 129
#define REG_READ_FIRMWARE_VERSION_PATCH 130

#define REG_READ_DEFAULT_ON 139

#define REG_READ_BOARD_ID_H 140
#define REG_READ_BOARD_ID_L 141

#define REG_READ_SHUTDOWN_PERCENTAGE 143

#define REG_READ_BATTERY_INTERNAL_RESISTOR 145 /* 16-bit, unit: mΩ */

#define REG_READ_POWER_BUTTON_STATE 154
#define REG_READ_CHARGE_CURRENT_MAX 155 /* N*100mA */
#define REG_READ_BUZZER_VOLUME 162 /* 8-bit, unit: % */

#define REG_WRITE_SHUTDOWN_PERCENTAGE 9
#define REG_WRITE_CHARGE_SELECT 11
#define REG_WRITE_POWER_BTN_STATE 12
#define REG_WRITE_BUZZER_FEQ_L 13
#define REG_WRITE_BUZZER_FEQ_H 14
#define REG_WRITE_BUZZER_VOL 15

/* Shutdown request values */
#define SHUTDOWN_REQUEST_NONE 0
#define SHUTDOWN_REQUEST_LOW_BATTERY 1
#define SHUTDOWN_REQUEST_BUTTON 2
#define SHUTDOWN_REQUEST_LOW_VOLTAGE 3

/* A corrupted I2C read can fabricate a value in the shutdown-request register,
 * and acting on it cuts the power immediately.  The MCU therefore has to report
 * the same non-zero request this many polls in a row (see
 * pipower5_shutdown_request_confirmed()). */
#define PIPOWER5_SHUTDOWN_CONFIRM_DEFAULT 3

/* Plausibility limits for battery readings: anything outside these ranges, or
 * jumping further than this between two 1 Hz polls, is treated as I2C
 * corruption and the previous cached value is kept. */
#define PIPOWER5_BATTERY_VOLTAGE_MIN_PLAUSIBLE 3000 /* mV */
#define PIPOWER5_BATTERY_VOLTAGE_MAX_PLAUSIBLE 9600 /* mV */
#define PIPOWER5_BATTERY_VOLTAGE_MAX_JUMP 2000 /* mV per poll */
#define PIPOWER5_BATTERY_PCT_MAX_JUMP 20 /* % per poll */

/* Driver version */
#define PIPOWER5_DRIVER_VERSION "2.1.7"

/* Device ID values */
#define PIPOWER5_DEVICE_ID 0x50 /* Example device ID */

/* Polling interval in milliseconds */
#define PIPOWER5_POLL_INTERVAL 1000
#define PIPOWER5_BUTTON_POLL_INTERVAL 20 /* 50 Hz for responsive button */

/* Constants */
#define PIPOWER5_BATTERY_MAX_VOLTAGE 8400 /* mV - 2S full charge (4.2V/cell) */
#define PIPOWER5_BATTERY_STANDARD_VOLTAGE 7400 /* mV */
#define PIPOWER5_BATTERY_MIN_VOLTAGE 6000 /* mV - matches firmware 0% point */
#define PIPOWER5_BATTERY_FULL_CHARGE_MAH \
	2000 /* mAh - default design capacity */
#define PIPOWER5_BATTERY_CAPACITY_MIN_MAH \
	500 /* mAh - lower bound accepted by sysfs */
#define PIPOWER5_BATTERY_CAPACITY_MAX_MAH \
	20000 /* mAh - upper bound accepted by sysfs */

/* Buzzer playback */
#define PIPOWER5_MAX_BUZZER_SEQUENCE 32

struct buzzer_note {
	u16 freq;
	u16 duration_ms;
};

struct pipower5_device {
	struct i2c_client *client;
	struct mutex lock;
	struct device *hwmon_dev;
	struct power_supply *power_supply;
	struct device *pipower5_dev;

	/* Polling and workqueue */
	struct workqueue_struct *wq;
	struct delayed_work poll_work;
	struct delayed_work button_poll_work;
	bool events_initialized;

	/* Cached values */
	u16 input_voltage;
	u16 input_current;
	u16 output_voltage;
	u16 output_current;
	u16 battery_voltage;
	u16 battery_current; /* raw; use (s16) cast: +charge, -discharge */
	u8 battery_percentage;
	u8 battery_capacity;
	u8 power_source;
	u8 is_input_plugged_in;
	u8 is_charging;
	u8 shutdown_request;
	u8 shutdown_candidate; /* last non-zero request awaiting confirmation */
	u8 shutdown_confirm_count; /* consecutive identical requests seen so far */
	bool status_initialized; /* first full status read completed */
	u8 fw_major;
	u8 fw_minor;
	u8 fw_patch;
	u8 default_on;
	u16 board_id;
	u8 shutdown_percentage;
	u16 battery_internal_resistor;
	u8 power_button_state;
	u8 last_power_button_state;
	unsigned long button_event_jiffies; /* timestamp for 2s hold */
	u8 charge_current_max;
	u32 design_capacity_mah; /* runtime design capacity, sysfs battery_full_capacity */
	struct input_dev *input_dev;

	/* VBUS control (for power failure simulation) */
	bool vbus_enabled;

	/* ── Cumulative tracking (always updated every poll) ──────────── */
	u64 mah_consumed; /* mAh*1000 — cumulative discharge since boot */
	unsigned long last_sample_jiffies;
	u32 estimated_runtime; /* seconds at current discharge rate */

	/* ── Power failure test ────────────────────────────────────────── */
	struct delayed_work pft_work;
	bool pft_running;
	u32 pft_elapsed;
	u32 pft_test_time;
	unsigned long pft_start_jiffies;
	u64 pft_mah_start; /* snapshot of mah_consumed at test start */
	u8 pft_bat_pct_start; /* snapshot of battery_percentage at test start */
	/* Running aggregates during test period */
	u32 pft_samples;
	u64 pft_bat_v_sum, pft_bat_c_sum, pft_out_v_sum, pft_out_c_sum;
	u16 pft_bat_v_max, pft_bat_c_max, pft_out_v_max, pft_out_c_max;
	u16 pft_bat_v_min, pft_bat_c_min, pft_out_v_min, pft_out_c_min;
	char pft_result[512];
	bool pft_settling; /* post-PFT: suppress power events until battery stops supplying */
	bool pft_restore_sent; /* the single POWER_RESTORED of this test was already emitted */
	unsigned long
		pft_ext_since; /* power_source==0 first seen while settling (0 = not yet) */
	unsigned long pft_settle_jiffies; /* safety timeout start */

	/* State tracking for event detection */
	u8 last_is_input_plugged_in;
	u8 last_power_source;
	u8 last_is_charging;
	unsigned long
		power_restored_jiffies; /* debounce: skip POWER_INSUFFICIENT for 5s after restore */
	unsigned long
		battery_activated_jiffies; /* debounce: 1s before firing BATTERY_ACTIVATED */
	u8 buzzer_volume;

	/* Buzzer playback sequence */
	struct delayed_work buzzer_work;
	struct buzzer_note buzzer_notes[PIPOWER5_MAX_BUZZER_SEQUENCE];
	int buzzer_note_count;
	int buzzer_note_index;
	bool buzzer_playing;

/* Event log ring buffer */
#define PIPOWER5_EVENT_LOG_SIZE 16
#define PIPOWER5_EVENT_MSG_LEN 128
	char event_log[PIPOWER5_EVENT_LOG_SIZE][PIPOWER5_EVENT_MSG_LEN];
	unsigned long event_times[PIPOWER5_EVENT_LOG_SIZE];
	int event_head;
	int event_count;
};

/*
 * Low-level I2C primitives — caller MUST hold pi_dev->lock.
 * Named with leading __ to signal this requirement.
 */
int __pipower5_read_word(struct pipower5_device *pi_dev, u8 reg);
int __pipower5_read_byte(struct pipower5_device *pi_dev, u8 reg);
int __pipower5_write_byte(struct pipower5_device *pi_dev, u8 reg, u8 value);
int __pipower5_write_word(struct pipower5_device *pi_dev, u8 reg, u16 value);
int __pipower5_write_block(struct pipower5_device *pi_dev, u8 cmd, u8 *data,
			   u8 len);
int __pipower5_read_raw_byte(struct pipower5_device *pi_dev);
int pipower5_update_status(struct pipower5_device *pi_dev);
int pipower5_enable_vbus(struct pipower5_device *pi_dev);
int pipower5_disable_vbus(struct pipower5_device *pi_dev);

/* Function prototypes for sysfs operations */
int pipower5_create_sysfs(struct pipower5_device *pi_dev);
void pipower5_remove_sysfs(struct pipower5_device *pi_dev);
void pipower5_buzzer_init(struct pipower5_device *pi_dev);
void pipower5_buzzer_event(struct pipower5_device *pi_dev,
			   const char *event_name);
void pipower5_buzz_seq_load(const char *buf, size_t len);
void pipower5_stats_init(struct pipower5_device *pi_dev);
void pipower5_stats_update(struct pipower5_device *pi_dev);
void pipower5_pft_init(struct pipower5_device *pi_dev);
void pipower5_pft_start(struct pipower5_device *pi_dev, u32 test_time);
void pipower5_pft_cancel(struct pipower5_device *pi_dev);

/* Module parameters (extern for sysfs access) */
extern unsigned int buzz_on;
extern unsigned int buzzer_volume;
extern unsigned int shutdown_pct;
extern unsigned int auto_shutdown;
extern unsigned int shutdown_confirm;

/* Function prototypes for upower operations */
int pipower5_create_upower(struct pipower5_device *pi_dev);
void pipower5_remove_upower(struct pipower5_device *pi_dev);

/* Function prototypes for button operations */
int pipower5_button_init(struct pipower5_device *pi_dev);
void pipower5_button_cleanup(struct pipower5_device *pi_dev);
void pipower5_button_check(struct pipower5_device *pi_dev);

/* Function prototypes for shutdown operations */
void pipower5_log_event(struct pipower5_device *pi_dev, const char *fmt, ...);
void pipower5_handle_shutdown(struct pipower5_device *pi_dev);
bool pipower5_shutdown_request_confirmed(struct pipower5_device *pi_dev);

/*
 * pipower5_i2c
 */
// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * PiPower5 I2C Communication Functions
 *
 * Copyright (c) 2026 Your Name <your.email@example.com>
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 */

/*
 * Low-level I2C primitives — caller MUST hold pi_dev->lock.
 * No internal locking: the caller is responsible for serialisation.
 * This avoids mutex self-deadlock when a locked caller calls these.
 */
int __pipower5_read_word(struct pipower5_device *pi_dev, u8 reg)
{
	int ret;

	ret = i2c_smbus_read_word_data(pi_dev->client, reg);
	if (ret < 0) {
		dev_err(&pi_dev->client->dev,
			"Failed to read word from register 0x%02x: %d\n", reg,
			ret);
		return ret;
	}

	return ret;
}

int __pipower5_read_byte(struct pipower5_device *pi_dev, u8 reg)
{
	int ret;

	ret = i2c_smbus_read_byte_data(pi_dev->client, reg);
	if (ret < 0) {
		dev_err(&pi_dev->client->dev,
			"Failed to read byte from register 0x%02x: %d\n", reg,
			ret);
		return ret;
	}

	return ret;
}

int __pipower5_write_byte(struct pipower5_device *pi_dev, u8 reg, u8 value)
{
	int ret;

	ret = i2c_smbus_write_byte_data(pi_dev->client, reg, value);
	if (ret < 0) {
		dev_err(&pi_dev->client->dev,
			"Failed to write 0x%02x to register 0x%02x: %d\n",
			value, reg, ret);
		return ret;
	}

	return 0;
}

int __pipower5_write_word(struct pipower5_device *pi_dev, u8 reg, u16 value)
{
	int ret;

	ret = i2c_smbus_write_word_data(pi_dev->client, reg, value);
	if (ret < 0) {
		dev_err(&pi_dev->client->dev,
			"Failed to write 0x%04x to register 0x%02x: %d\n",
			value, reg, ret);
		return ret;
	}

	return 0;
}

/* Raw I2C write (no SMBus protocol, just i2c_master_send) — caller holds lock */
int __pipower5_write_block(struct pipower5_device *pi_dev, u8 cmd, u8 *data,
			   u8 len)
{
	u8 buf[8]; /* cmd + up to 7 data bytes */
	struct i2c_msg msg = {
		.addr = pi_dev->client->addr,
		.flags = 0,
		.len = len + 1,
		.buf = buf,
	};
	if (len + 1 > sizeof(buf))
		return -EINVAL;
	buf[0] = cmd;
	memcpy(buf + 1, data, len);
	int ret = i2c_transfer(pi_dev->client->adapter, &msg, 1);
	if (ret < 0) {
		dev_err(&pi_dev->client->dev,
			"raw i2c write cmd=0x%02x failed: %d\n", cmd, ret);
		return ret;
	}
	return 0;
}

/* Raw I2C read (no register address, just i2c_master_recv) — caller holds lock */
int __pipower5_read_raw_byte(struct pipower5_device *pi_dev)
{
	u8 val;
	struct i2c_msg msg = {
		.addr = pi_dev->client->addr,
		.flags = I2C_M_RD,
		.len = 1,
		.buf = &val,
	};
	int ret = i2c_transfer(pi_dev->client->adapter, &msg, 1);
	if (ret < 0) {
		dev_err(&pi_dev->client->dev, "raw i2c read failed: %d\n", ret);
		return ret;
	}
	return val;
}

/*
 * Plausibility checks for battery readings.
 *
 * A failed or corrupted I2C transfer must not be published to the power_supply
 * and hwmon interfaces: a bogus 0% (or a wildly wrong voltage) makes UPower
 * believe the battery is critical and ask systemd-logind to power the machine
 * off.  Keep the previously cached value instead and let the next poll correct
 * it.
 */
static bool pipower5_voltage_plausible(struct pipower5_device *pi_dev, u16 mv)
{
	int diff;

	if (mv < PIPOWER5_BATTERY_VOLTAGE_MIN_PLAUSIBLE ||
	    mv > PIPOWER5_BATTERY_VOLTAGE_MAX_PLAUSIBLE)
		return false;

	if (!pi_dev->status_initialized)
		return true;

	diff = (int)mv - (int)pi_dev->battery_voltage;
	if (diff < 0)
		diff = -diff;

	return diff <= PIPOWER5_BATTERY_VOLTAGE_MAX_JUMP;
}

static bool pipower5_percentage_plausible(struct pipower5_device *pi_dev,
					  u8 pct)
{
	int diff;

	if (pct > 100)
		return false;

	if (!pi_dev->status_initialized)
		return true;

	diff = (int)pct - (int)pi_dev->battery_percentage;
	if (diff < 0)
		diff = -diff;

	return diff <= PIPOWER5_BATTERY_PCT_MAX_JUMP;
}

/*
 * Read all registers in one pass, holding pi_dev->lock for the entire
 * I2C transaction batch.  This is more efficient than lock/unlock per
 * register and prevents sysfs readers from seeing half-updated data.
 */
int pipower5_update_status(struct pipower5_device *pi_dev)
{
	int ret;

	mutex_lock(&pi_dev->lock);

	/* Read input voltage (16-bit) */
	ret = __pipower5_read_word(pi_dev, REG_READ_INPUT_VOLTAGE);
	if (ret >= 0)
		pi_dev->input_voltage = (u16)ret;
	else
		goto out;

	ret = __pipower5_read_word(pi_dev, REG_READ_INPUT_CURRENT);
	if (ret >= 0)
		pi_dev->input_current = (u16)ret;
	else
		goto out;

	ret = __pipower5_read_word(pi_dev, REG_READ_OUTPUT_VOLTAGE);
	if (ret >= 0)
		pi_dev->output_voltage = (u16)ret;
	else
		goto out;

	ret = __pipower5_read_word(pi_dev, REG_READ_OUTPUT_CURRENT);
	if (ret >= 0)
		pi_dev->output_current = (u16)ret;
	else
		goto out;

	ret = __pipower5_read_word(pi_dev, REG_READ_BATTERY_VOLTAGE);
	if (ret >= 0) {
		if (pipower5_voltage_plausible(pi_dev, (u16)ret))
			pi_dev->battery_voltage = (u16)ret;
		else
			dev_warn(
				&pi_dev->client->dev,
				"ignoring implausible battery voltage %umV, keeping %umV\n",
				(u16)ret, pi_dev->battery_voltage);
	} else
		goto out;

	ret = __pipower5_read_word(pi_dev, REG_READ_BATTERY_CURRENT);
	if (ret >= 0)
		pi_dev->battery_current = (u16)ret;
	else
		goto out;

	ret = __pipower5_read_byte(pi_dev, REG_READ_BATTERY_PERCENTAGE);
	if (ret >= 0) {
		if (pipower5_percentage_plausible(pi_dev, (u8)ret))
			pi_dev->battery_percentage = (u8)ret;
		else
			dev_warn(
				&pi_dev->client->dev,
				"ignoring implausible battery percentage %u%%, keeping %u%%\n",
				(u8)ret, pi_dev->battery_percentage);
	} else
		goto out;

	ret = __pipower5_read_byte(pi_dev, REG_READ_BATTERY_CAPACITY);
	if (ret >= 0)
		pi_dev->battery_capacity = (u8)ret;
	else
		goto out;

	ret = __pipower5_read_byte(pi_dev, REG_READ_POWER_SOURCE);
	if (ret >= 0)
		pi_dev->power_source = (u8)ret;
	else
		goto out;

	ret = __pipower5_read_byte(pi_dev, REG_READ_IS_INPUT_PLUGGED_IN);
	if (ret >= 0)
		pi_dev->is_input_plugged_in = (u8)ret;
	else
		goto out;

	ret = __pipower5_read_byte(pi_dev, REG_READ_IS_CHARGING);
	if (ret >= 0)
		pi_dev->is_charging = (u8)ret;
	else
		goto out;

	ret = __pipower5_read_byte(pi_dev, REG_READ_SHUTDOWN_REQUEST);
	if (ret >= 0)
		pi_dev->shutdown_request = (u8)ret;
	else
		goto out;

	ret = __pipower5_read_byte(pi_dev, REG_READ_FIRMWARE_VERSION_MAJOR);
	if (ret >= 0)
		pi_dev->fw_major = (u8)ret;
	else
		goto out;

	ret = __pipower5_read_byte(pi_dev, REG_READ_FIRMWARE_VERSION_MINOR);
	if (ret >= 0)
		pi_dev->fw_minor = (u8)ret;
	else
		goto out;

	ret = __pipower5_read_byte(pi_dev, REG_READ_FIRMWARE_VERSION_PATCH);
	if (ret >= 0)
		pi_dev->fw_patch = (u8)ret;
	else
		goto out;

	ret = __pipower5_read_byte(pi_dev, REG_READ_DEFAULT_ON);
	if (ret >= 0)
		pi_dev->default_on = (u8)ret;
	else
		goto out;

	ret = __pipower5_read_word(pi_dev, REG_READ_BOARD_ID_H);
	if (ret >= 0)
		pi_dev->board_id = (u16)ret;
	else
		goto out;

	ret = __pipower5_read_byte(pi_dev, REG_READ_SHUTDOWN_PERCENTAGE);
	if (ret >= 0)
		pi_dev->shutdown_percentage = (u8)ret;
	else
		goto out;

	ret = __pipower5_read_word(pi_dev, REG_READ_BATTERY_INTERNAL_RESISTOR);
	if (ret >= 0)
		pi_dev->battery_internal_resistor = (u16)ret;
	else
		goto out;

	ret = __pipower5_read_byte(pi_dev, REG_READ_POWER_BUTTON_STATE);
	if (ret >= 0) {
		pi_dev->power_button_state = (u8)ret;
		/* Reset button state register so next poll gets fresh value */
		__pipower5_write_byte(pi_dev, REG_WRITE_POWER_BTN_STATE, 0);
	} else
		goto out;

	ret = __pipower5_read_byte(pi_dev, REG_READ_CHARGE_CURRENT_MAX);
	if (ret >= 0)
		pi_dev->charge_current_max = (u8)ret;
	else
		goto out;

	ret = __pipower5_read_byte(pi_dev, REG_READ_BUZZER_VOLUME);
	if (ret >= 0)
		pi_dev->buzzer_volume = (u8)ret;
	else
		goto out;

out:
	if (ret >= 0)
		pi_dev->status_initialized = true;
	mutex_unlock(&pi_dev->lock);
	return ret;
}

/* ADV_CMD protocol for VBUS control (power failure simulation).
 * Sends block command and waits for status byte.
 *   ADV_CMD_START=0xAC, ADV_CMD_VBUS_EN=0x01, ADV_CMD_END=0xAE
 *   OK=0xE0, ERR=0xEF
 */
#define ADV_CMD_START 0xAC
#define ADV_CMD_VBUS_EN 0x01
#define ADV_CMD_END 0xAE
#define ADV_CMD_OK 0xE0
#define ADV_CMD_TIMEOUT_MS 5000 /* 5s timeout for ADV_CMD response */

int pipower5_enable_vbus(struct pipower5_device *pi_dev)
{
	u8 cmd[] = { ADV_CMD_VBUS_EN, 1, ADV_CMD_END };
	int status, retries = 0;
	unsigned long deadline = jiffies + msecs_to_jiffies(ADV_CMD_TIMEOUT_MS);

	mutex_lock(&pi_dev->lock);
	while (time_before(jiffies, deadline)) {
		retries++;
		__pipower5_write_block(pi_dev, ADV_CMD_START, cmd, sizeof(cmd));
		status = __pipower5_read_raw_byte(pi_dev);
		if (status == ADV_CMD_OK) {
			mutex_unlock(&pi_dev->lock);
			pi_dev->vbus_enabled = true;
			dev_info(&pi_dev->client->dev,
				 "VBUS enabled after %d retries\n", retries);
			return 0;
		}
	}
	mutex_unlock(&pi_dev->lock);
	dev_err(&pi_dev->client->dev, "VBUS enable failed after %d retries\n",
		retries);
	return -EIO;
}

int pipower5_disable_vbus(struct pipower5_device *pi_dev)
{
	u8 cmd[] = { ADV_CMD_VBUS_EN, 0, ADV_CMD_END };
	int status, retries = 0;
	unsigned long deadline = jiffies + msecs_to_jiffies(ADV_CMD_TIMEOUT_MS);

	mutex_lock(&pi_dev->lock);
	while (time_before(jiffies, deadline)) {
		retries++;
		__pipower5_write_block(pi_dev, ADV_CMD_START, cmd, sizeof(cmd));
		status = __pipower5_read_raw_byte(pi_dev);
		if (status == ADV_CMD_OK) {
			mutex_unlock(&pi_dev->lock);
			pi_dev->vbus_enabled = false;
			dev_info(&pi_dev->client->dev,
				 "VBUS disabled after %d retries\n", retries);
			return 0;
		}
	}
	mutex_unlock(&pi_dev->lock);
	dev_err(&pi_dev->client->dev, "VBUS disable failed after %d retries\n",
		retries);
	return -EIO;
}

/*
 * pipower5_main
 */
// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * PiPower5 I2C Driver Framework
 *
 * Copyright (c) 2026 Your Name <your.email@example.com>
 *
 * Based on various power supply drivers in the Linux kernel
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 */

#define DRIVER_NAME "pipower5"
#define CLASS_NAME "pipower5"

static int pipower5_probe(struct i2c_client *client);
static const struct attribute_group *pipower5_extra_groups[];
static void pipower5_remove(struct i2c_client *client);
static void pipower5_poll_work(struct work_struct *work);


/* ── Module parameters (persisted via /etc/modprobe.d/pipower5.conf) ── */
unsigned int buzz_on = 0x7F;
module_param(buzz_on, uint, 0644);
MODULE_PARM_DESC(buzz_on, "Buzzer event bitmask (default 0x7F = all on)");

unsigned int buzzer_volume = 3;
module_param_named(volume, buzzer_volume, uint, 0644);
MODULE_PARM_DESC(volume, "Buzzer volume 0-10 (default 3)");

unsigned int shutdown_pct = 10;

static struct pipower5_device *pipower5_instance;

static int pipower5_set_shutdown_percentage(const char *val,
					     const struct kernel_param *kp)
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
		struct pipower5_device *pi_dev = pipower5_instance;

		mutex_lock(&pi_dev->lock);
		ret = __pipower5_write_byte(pi_dev, REG_WRITE_SHUTDOWN_PERCENTAGE,
					    (u8)pct);
		if (!ret)
			pi_dev->shutdown_percentage = (u8)pct;
		mutex_unlock(&pi_dev->lock);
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
module_param_cb(shutdown_percentage, &pipower5_shutdown_pct_ops,
		&shutdown_pct, 0644);
MODULE_PARM_DESC(shutdown_percentage, "Auto-shutdown battery % (default 10)");

unsigned int capacity_mah = PIPOWER5_BATTERY_FULL_CHARGE_MAH;
module_param(capacity_mah, uint, 0644);
MODULE_PARM_DESC(
	capacity_mah,
	"Battery design capacity in mAh (default 2000, range "
	"500-20000; override at runtime via sysfs battery_full_capacity)");

unsigned int auto_shutdown = 1;
module_param(auto_shutdown, uint, 0644);
MODULE_PARM_DESC(
	auto_shutdown,
	"Honor MCU shutdown requests (0 = never power off automatically, default 1)");

unsigned int shutdown_confirm = PIPOWER5_SHUTDOWN_CONFIRM_DEFAULT;
module_param(shutdown_confirm, uint, 0644);
MODULE_PARM_DESC(
	shutdown_confirm,
	"Consecutive identical MCU shutdown requests required before acting (default 3)");

/*
 * Fix sysfs permissions for non-root users.
 *
 * The device directory contains "subsystem" (a symlink to /sys/class/pipower5)
 * and "power" (a directory). A plain glob such as .../pipower5/attributes follows the
 * symlink and chmods the class directory to 0664, stripping the execute bit
 * that the previous line had just set - which is why non-root readers still got
 * EACCES. Operate on regular files only and set the two directories last.
 */
static const struct of_device_id pipower5_of_match[] = {
	{
		.compatible = "sunfounder,pipower5",
	},
	{},
};
MODULE_DEVICE_TABLE(of, pipower5_of_match);

static const struct i2c_device_id pipower5_id[] = { { "pipower5", 0 }, {} };
MODULE_DEVICE_TABLE(i2c, pipower5_id);

static struct i2c_driver pipower5_driver = {
	.driver = {
		.name = DRIVER_NAME,
		.of_match_table = of_match_ptr(pipower5_of_match),
	},
	.probe = pipower5_probe,
	.remove = pipower5_remove,
	.id_table = pipower5_id,
};

/* Fast button poll — reads button register at 50 Hz with proper locking */
static void pipower5_button_poll_work(struct work_struct *work)
{
	struct delayed_work *dwork = to_delayed_work(work);
	struct pipower5_device *pi_dev =
		container_of(dwork, struct pipower5_device, button_poll_work);
	int ret;

	mutex_lock(&pi_dev->lock);
	ret = __pipower5_read_byte(pi_dev, REG_READ_POWER_BUTTON_STATE);
	if (ret >= 0) {
		if ((u8)ret != 0) {
			/* Button event detected: cache value, reset MCU register,
       * and record timestamp so sysfs holds the value for 2s. */
			pi_dev->power_button_state = (u8)ret;
			pi_dev->button_event_jiffies = jiffies;
			__pipower5_write_byte(pi_dev, REG_WRITE_POWER_BTN_STATE,
					      0);
		} else if (pi_dev->power_button_state != 0 &&
			   time_after(jiffies,
				      pi_dev->button_event_jiffies + 2 * HZ)) {
			/* 2 seconds elapsed since last event, show RELEASED */
			pi_dev->power_button_state = 0;
		}
	}
	mutex_unlock(&pi_dev->lock);

	if (ret >= 0 && (u8)ret != 0)
		pipower5_button_check(pi_dev);

	queue_delayed_work(pi_dev->wq, &pi_dev->button_poll_work,
			   msecs_to_jiffies(PIPOWER5_BUTTON_POLL_INTERVAL));
}

/* Main poll work — reads all data + events + notifies UPower at 1 Hz */
static void pipower5_poll_work(struct work_struct *work)
{
	struct delayed_work *dwork = to_delayed_work(work);
	struct pipower5_device *pi_dev =
		container_of(dwork, struct pipower5_device, poll_work);
	int ret;

	/* Read all registers and update cached values */
	ret = pipower5_update_status(pi_dev);
	if (ret < 0) {
		dev_err(&pi_dev->client->dev, "Failed to update status: %d\n",
			ret);
	} else {
		/* Update always-on statistics (averages, peaks, mAh, estimated runtime) */
		pipower5_stats_update(pi_dev);

		/* Notify power_supply subsystem so desktop/UIs see updated battery data */
		if (pi_dev->power_supply) {
			power_supply_changed(pi_dev->power_supply);
		}

		/* After the power-failure test the power path is unsettled: input bounces
     * and power_source can flip back to 1 after briefly showing 0.
     * "Battery is supplying" is power_source == 1; is_charging is not used.
     * While settling emit only the first POWER_RESTORED, then suppress all
     * events until power_source == 0 has been continuous for 3 s (60 s is a
     * safety timeout only). */
		if (pi_dev->pft_settling) {
			if (pi_dev->power_source == 0) {
				if (!pi_dev->pft_ext_since)
					pi_dev->pft_ext_since = jiffies;
			} else {
				pi_dev->pft_ext_since = 0;
			}
			if ((pi_dev->pft_ext_since &&
			     time_after(jiffies,
					pi_dev->pft_ext_since + 3 * HZ)) ||
			    time_after(jiffies,
				       pi_dev->pft_settle_jiffies + 60 * HZ)) {
				pi_dev->pft_settling = false;
			}
		}

		/* ── Event detection (first poll skipped to avoid false events) ── */
		if (pi_dev->events_initialized &&
		    (!pi_dev->pft_settling ||
		     (!pi_dev->pft_restore_sent &&
		      pi_dev->is_input_plugged_in &&
		      !pi_dev->last_is_input_plugged_in))) {
			s16 batt_cur =
				(s16)pi_dev
					->battery_current; /* signed: +charge, -discharge */
			bool just_disconnected = false;

			/* POWER_DISCONNECTED / POWER_RESTORED */
			if (pi_dev->is_input_plugged_in !=
			    pi_dev->last_is_input_plugged_in) {
				char *envp[] = { NULL, NULL, NULL, NULL };
				if (pi_dev->is_input_plugged_in) {
					envp[0] =
						"PIPOWER5_EVENT=power_restored";
					pipower5_log_event(pi_dev,
							   "POWER_RESTORED");
					pi_dev->power_restored_jiffies =
						jiffies; /* start debounce window */
				} else {
					envp[0] =
						"PIPOWER5_EVENT=power_disconnected";
					pipower5_log_event(
						pi_dev, "POWER_DISCONNECTED");
					just_disconnected = true;
				}
				kobject_uevent_env(&pi_dev->pipower5_dev->kobj,
						   KOBJ_CHANGE, envp);
				pipower5_buzzer_event(
					pi_dev, pi_dev->is_input_plugged_in ?
							"power_restored" :
							"power_disconnected");
			}

			/* BATTERY_ACTIVATED: switched to battery power.
       * 1s debounce to avoid false trigger during power transients.
       * Skip buzzer if power was just disconnected in this same cycle. */
			if (pi_dev->power_source != pi_dev->last_power_source &&
			    pi_dev->power_source == 1) {
				pi_dev->battery_activated_jiffies = jiffies;
			}
			if (pi_dev->power_source == 1 &&
			    pi_dev->battery_activated_jiffies != 0 &&
			    time_after(jiffies,
				       pi_dev->battery_activated_jiffies +
					       2 * HZ)) {
				bool just_unplugged =
					(pi_dev->is_input_plugged_in !=
						 pi_dev->last_is_input_plugged_in &&
					 pi_dev->is_input_plugged_in == 0);
				char *envp[] = {
					"PIPOWER5_EVENT=battery_activated", NULL
				};
				pipower5_log_event(pi_dev,
						   "BATTERY_ACTIVATED bat=%d%%",
						   pi_dev->battery_percentage);
				kobject_uevent_env(&pi_dev->pipower5_dev->kobj,
						   KOBJ_CHANGE, envp);
				if (!just_unplugged)
					pipower5_buzzer_event(
						pi_dev, "battery_activated");
				pi_dev->battery_activated_jiffies =
					0; /* reset after firing */
			}
			if (pi_dev->power_source != 1)
				pi_dev->battery_activated_jiffies = 0;

			/* POWER_INSUFFICIENT: external power present but battery still discharging.
       * 2s debounce to skip capacitor drain after unplug (~1s).
       * Also skip 5s after power restore. Rate-limited to once per 60s. */
			{
				static unsigned long pwr_insuf_start;
				static unsigned long last_pwr_insuf_log;

				if (pi_dev->is_input_plugged_in &&
				    !pi_dev->is_charging && batt_cur < -100 &&
				    time_after(jiffies,
					       pi_dev->power_restored_jiffies +
						       5 * HZ)) {
					if (pwr_insuf_start == 0)
						pwr_insuf_start = jiffies;

					if (time_after(jiffies,
						       pwr_insuf_start +
							       2 * HZ) &&
					    time_after(jiffies,
						       last_pwr_insuf_log +
							       60 * HZ)) {
						char *envp[] = {
							"PIPOWER5_EVENT=power_insufficient",
							NULL
						};
						pipower5_log_event(
							pi_dev,
							"POWER_INSUFFICIENT bat=%d%% cur=%dmA",
							pi_dev->battery_percentage,
							batt_cur);
						kobject_uevent_env(
							&pi_dev->pipower5_dev
								 ->kobj,
							KOBJ_CHANGE, envp);
						pipower5_buzzer_event(
							pi_dev,
							"power_insufficient");
						last_pwr_insuf_log = jiffies;
					}
				} else {
					pwr_insuf_start = 0;
				}
			}

			/* LOW_BATTERY: percentage below shutdown threshold. Rate-limited 60s. */
			if (pi_dev->battery_percentage <
			    pi_dev->shutdown_percentage) {
				static unsigned long last_low_bat_log;
				if (time_after(jiffies,
					       last_low_bat_log + 60 * HZ)) {
					char *envp[] = {
						"PIPOWER5_EVENT=low_battery",
						NULL
					};
					pipower5_log_event(
						pi_dev,
						"LOW_BATTERY bat=%d%% threshold=%d%%",
						pi_dev->battery_percentage,
						pi_dev->shutdown_percentage);
					kobject_uevent_env(
						&pi_dev->pipower5_dev->kobj,
						KOBJ_CHANGE, envp);
					pipower5_buzzer_event(pi_dev,
							      "low_battery");
					last_low_bat_log = jiffies;
				}
			}
		}

		if (pi_dev->pft_settling && !pi_dev->pft_restore_sent &&
		    pi_dev->is_input_plugged_in &&
		    !pi_dev->last_is_input_plugged_in)
			pi_dev->pft_restore_sent = true;

		/* Save state for next poll */
		pi_dev->last_is_input_plugged_in = pi_dev->is_input_plugged_in;
		pi_dev->last_power_source = pi_dev->power_source;
		pi_dev->last_is_charging = pi_dev->is_charging;
		pi_dev->events_initialized = true;

		/* Check for shutdown request.
     * A single corrupted I2C read must never power the board off, so the MCU
     * has to report the same request over several polls and the matching
     * condition has to be plausible before we act on it. */
		if (!auto_shutdown) {
			if (pi_dev->shutdown_request != SHUTDOWN_REQUEST_NONE &&
			    pi_dev->shutdown_request !=
				    pi_dev->shutdown_candidate) {
				pipower5_log_event(
					pi_dev,
					"SHUTDOWN ignored (auto_shutdown=0) request=%u bat=%d%%",
					pi_dev->shutdown_request,
					pi_dev->battery_percentage);
				pi_dev->shutdown_candidate =
					pi_dev->shutdown_request;
			} else if (pi_dev->shutdown_request ==
				   SHUTDOWN_REQUEST_NONE) {
				pi_dev->shutdown_candidate =
					SHUTDOWN_REQUEST_NONE;
			}
			pi_dev->shutdown_confirm_count = 0;
		} else if (pipower5_shutdown_request_confirmed(pi_dev)) {
			pipower5_handle_shutdown(pi_dev);
		}
	}

	/* Reschedule work */
	queue_delayed_work(pi_dev->wq, &pi_dev->poll_work,
			   msecs_to_jiffies(PIPOWER5_POLL_INTERVAL));
}

/*
 * Standard hwmon interface for the three power rails (0=input, 1=output,
 * 2=battery).  Voltage is reported in mV, current in mA and power in uW.
 * The vendor-specific settings/state attributes are extra groups on this
 * same hwmon device.
 */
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

static int pipower5_hwmon_read(struct device *dev,
			       enum hwmon_sensor_types type,
			       u32 attr, int channel, long *val)
{
	struct pipower5_device *pi_dev = dev_get_drvdata(dev);
	int batt_cur, ret = 0;

	mutex_lock(&pi_dev->lock);
	switch (type) {
	case hwmon_in:
		if (attr != hwmon_in_input)
			ret = -EOPNOTSUPP;
		else if (channel == 0)
			*val = pi_dev->input_voltage;
		else if (channel == 1)
			*val = pi_dev->output_voltage;
		else if (channel == 2)
			*val = pi_dev->battery_voltage;
		else
			ret = -EINVAL;
		break;
	case hwmon_curr:
		if (attr != hwmon_curr_input)
			ret = -EOPNOTSUPP;
		else if (channel == 0)
			*val = pi_dev->input_current;
		else if (channel == 1)
			*val = pi_dev->output_current;
		else if (channel == 2)
			*val = (s16)pi_dev->battery_current;
		else
			ret = -EINVAL;
		break;
	case hwmon_power:
		if (attr != hwmon_power_input)
			ret = -EOPNOTSUPP;
		else if (channel == 0)
			*val = (long)pi_dev->input_voltage *
			       pi_dev->input_current;
		else if (channel == 1)
			*val = (long)pi_dev->output_voltage *
			       pi_dev->output_current;
		else if (channel == 2) {
			batt_cur = (s16)pi_dev->battery_current;
			if (batt_cur < 0)
				batt_cur = -batt_cur;
			*val = (long)pi_dev->battery_voltage * batt_cur;
		} else {
			ret = -EINVAL;
		}
		break;
	default:
		ret = -EOPNOTSUPP;
		break;
	}
	mutex_unlock(&pi_dev->lock);
	return ret;
}

static const struct hwmon_ops pipower5_hwmon_ops = {
	.is_visible = pipower5_hwmon_is_visible,
	.read = pipower5_hwmon_read,
};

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

static int pipower5_probe(struct i2c_client *client)
{
	struct device *dev = &client->dev;
	struct pipower5_device *pi_dev;
	int ret;

	if (!i2c_check_functionality(client->adapter,
				     I2C_FUNC_SMBUS_BYTE_DATA |
					     I2C_FUNC_SMBUS_WORD_DATA))
		return dev_err_probe(dev, -EOPNOTSUPP,
				     "I2C adapter lacks SMBus byte/word data\n");

	pi_dev = devm_kzalloc(dev, sizeof(*pi_dev), GFP_KERNEL);
	if (!pi_dev)
		return -ENOMEM;

	pi_dev->client = client;
	mutex_init(&pi_dev->lock);
	pi_dev->vbus_enabled = true; /* VBUS starts enabled */
	i2c_set_clientdata(client, pi_dev);

	/* Try to initialize cached values, but continue even if it fails */
	ret = pipower5_update_status(pi_dev);
	if (ret < 0)
		dev_warn(dev, "Failed to read initial status: %d, continuing anyway\n",
			 ret);

	/* Create workqueue for polling */
	pi_dev->wq = create_singlethread_workqueue("pipower5_poll");
	if (!pi_dev->wq)
		return -ENOMEM;

	INIT_DELAYED_WORK(&pi_dev->poll_work, pipower5_poll_work);
	INIT_DELAYED_WORK(&pi_dev->button_poll_work, pipower5_button_poll_work);

	/* Register standard hwmon rails + grouped device-specific attributes */
	pi_dev->hwmon_dev = devm_hwmon_device_register_with_info(
		dev, DRIVER_NAME "_rails", pi_dev, &pipower5_hwmon_chip,
		pipower5_extra_groups);
	if (IS_ERR(pi_dev->hwmon_dev)) {
		ret = PTR_ERR(pi_dev->hwmon_dev);
		dev_err(dev, "Failed to register hwmon device: %d\n", ret);
		destroy_workqueue(pi_dev->wq);
		return ret;
	}
	/* Kept for existing uevent call sites; the hwmon device is the
	 * real parent now (no virtual class device). */
	pi_dev->pipower5_dev = pi_dev->hwmon_dev;

	/* Load user-custom buzzer sequences from /etc/pipower5/buzz_seq.conf */
	{
		struct file *f = filp_open("/etc/pipower5/buzz_seq.conf", O_RDONLY, 0);

		if (!IS_ERR(f)) {
			loff_t pos = 0;
			char *kbuf = kmalloc(4096, GFP_KERNEL);

			if (kbuf) {
				ssize_t len = kernel_read(f, kbuf, 4095, &pos);

				if (len > 0) {
					kbuf[len] = '\0';
					dev_info(dev, "Loading custom buzz sequences from /etc/pipower5/buzz_seq.conf\n");
					pipower5_buzz_seq_load(kbuf, len);
				}
				kfree(kbuf);
			}
			filp_close(f, NULL);
		}
	}

	/* Apply module parameters to hardware */
	pi_dev->buzzer_volume = (u8)buzzer_volume;
	pi_dev->shutdown_percentage = (u8)shutdown_pct;
	pi_dev->design_capacity_mah = (u32)clamp_t(
		uint, capacity_mah, PIPOWER5_BATTERY_CAPACITY_MIN_MAH,
		PIPOWER5_BATTERY_CAPACITY_MAX_MAH);

	/* The MCU stores the pack capacity; use it when it holds a valid value,
	 * otherwise the module parameter / sysfs value stays in charge. */
	{
		u8 cap[2] = { 0 };

		if (i2c_smbus_read_i2c_block_data(pi_dev->client,
						  REG_READ_BATTERY_CAPACITY, 2,
						  cap) == 2) {
			u32 mcu_cap = (u32)cap[0] | ((u32)cap[1] << 8);

			if (mcu_cap >= PIPOWER5_BATTERY_CAPACITY_MIN_MAH &&
			    mcu_cap <= PIPOWER5_BATTERY_CAPACITY_MAX_MAH) {
				pi_dev->design_capacity_mah = mcu_cap;
				dev_info(dev, "capacity from MCU: %u mAh\n", mcu_cap);
			}
		}
	}
	/* MCU register accepts 0-10 directly */
	__pipower5_write_byte(pi_dev, REG_WRITE_BUZZER_VOL, (u8)buzzer_volume);
	__pipower5_write_byte(pi_dev, REG_WRITE_SHUTDOWN_PERCENTAGE,
			      (u8)shutdown_pct);

	/* Initialize always-on statistics, power failure test and buzzer */
	pipower5_stats_init(pi_dev);
	pipower5_pft_init(pi_dev);
	pipower5_buzzer_init(pi_dev);

	/* Initialize button input device (non-fatal) */
	ret = pipower5_button_init(pi_dev);
	if (ret)
		dev_warn(dev, "Failed to init button input device, continuing: %d\n", ret);

	/* Create standard power_supply interface */
	ret = pipower5_create_upower(pi_dev);
	if (ret < 0) {
		dev_err(dev, "Failed to create power supply interface: %d\n", ret);
		pipower5_button_cleanup(pi_dev);
		destroy_workqueue(pi_dev->wq);
		return ret;
	}

	/* Start polling only after every interface is initialized. */
	queue_delayed_work(pi_dev->wq, &pi_dev->poll_work,
			   msecs_to_jiffies(PIPOWER5_POLL_INTERVAL));
	queue_delayed_work(pi_dev->wq, &pi_dev->button_poll_work,
			   msecs_to_jiffies(PIPOWER5_BUTTON_POLL_INTERVAL));

	pipower5_instance = pi_dev;
	pipower5_log_event(pi_dev,
			   "STARTUP driver v%s bat=%d%% bat_voltage=%dmV",
			   PIPOWER5_DRIVER_VERSION, pi_dev->battery_percentage,
			   pi_dev->battery_voltage);
	dev_info(dev, "PiPower5 driver initialized successfully\n");
	return 0;
}

static void pipower5_remove(struct i2c_client *client)
{
	struct pipower5_device *pi_dev = i2c_get_clientdata(client);

	if (pipower5_instance == pi_dev)
		pipower5_instance = NULL;

	/* Cancel work */
	cancel_delayed_work_sync(&pi_dev->pft_work);
	cancel_delayed_work_sync(&pi_dev->buzzer_work);
	cancel_delayed_work_sync(&pi_dev->poll_work);
	cancel_delayed_work_sync(&pi_dev->button_poll_work);
	destroy_workqueue(pi_dev->wq);

	/* Ensure VBUS is re-enabled on unload */
	if (!pi_dev->vbus_enabled)
		pipower5_enable_vbus(pi_dev);

	pipower5_remove_upower(pi_dev);
	pipower5_button_cleanup(pi_dev);
	/* hwmon + its extra attribute groups are devm-managed. */
	dev_info(&client->dev, "PiPower5 driver removed\n");
}

module_i2c_driver(pipower5_driver);

MODULE_AUTHOR("SunFounder <service@sunfounder.com>");
MODULE_DESCRIPTION("PiPower5 Power Management Driver Framework");
MODULE_LICENSE("GPL");
MODULE_VERSION(PIPOWER5_DRIVER_VERSION);
MODULE_ALIAS("i2c:pipower5");

/*
 * pipower5_sysfs
 */
// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * PiPower5 SysFS Interface
 *
 * This file implements the sysfs interface for the PiPower5 driver,
 * providing individual files for each parameter.
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 */

/* Input voltage attribute */
static ssize_t input_voltage_show(struct device *dev,
				  struct device_attribute *attr, char *buf)
{
	struct pipower5_device *pi_dev = dev_get_drvdata(dev);
	int ret;

	mutex_lock(&pi_dev->lock);
	ret = snprintf(buf, PAGE_SIZE, "%u\n", pi_dev->input_voltage);
	mutex_unlock(&pi_dev->lock);

	return ret;
}

static __maybe_unused DEVICE_ATTR_RO(input_voltage);

/* Input current attribute */
static ssize_t input_current_show(struct device *dev,
				  struct device_attribute *attr, char *buf)
{
	struct pipower5_device *pi_dev = dev_get_drvdata(dev);
	int ret;

	mutex_lock(&pi_dev->lock);
	ret = snprintf(buf, PAGE_SIZE, "%u\n", pi_dev->input_current);
	mutex_unlock(&pi_dev->lock);

	return ret;
}

static __maybe_unused DEVICE_ATTR_RO(input_current);

/* Output voltage attribute */
static ssize_t output_voltage_show(struct device *dev,
				   struct device_attribute *attr, char *buf)
{
	struct pipower5_device *pi_dev = dev_get_drvdata(dev);
	int ret;

	mutex_lock(&pi_dev->lock);
	ret = snprintf(buf, PAGE_SIZE, "%u\n", pi_dev->output_voltage);
	mutex_unlock(&pi_dev->lock);

	return ret;
}

static __maybe_unused DEVICE_ATTR_RO(output_voltage);

/* Output current attribute */
static ssize_t output_current_show(struct device *dev,
				   struct device_attribute *attr, char *buf)
{
	struct pipower5_device *pi_dev = dev_get_drvdata(dev);
	int ret;

	mutex_lock(&pi_dev->lock);
	ret = snprintf(buf, PAGE_SIZE, "%u\n", pi_dev->output_current);
	mutex_unlock(&pi_dev->lock);

	return ret;
}

static __maybe_unused DEVICE_ATTR_RO(output_current);

/* Battery voltage attribute */
static ssize_t battery_voltage_show(struct device *dev,
				    struct device_attribute *attr, char *buf)
{
	struct pipower5_device *pi_dev = dev_get_drvdata(dev);
	int ret;

	mutex_lock(&pi_dev->lock);
	ret = snprintf(buf, PAGE_SIZE, "%u\n", pi_dev->battery_voltage);
	mutex_unlock(&pi_dev->lock);

	return ret;
}

static __maybe_unused DEVICE_ATTR_RO(battery_voltage);

/* Battery current attribute (signed: +charge, -discharge; report abs) */
static ssize_t battery_current_show(struct device *dev,
				    struct device_attribute *attr, char *buf)
{
	struct pipower5_device *pi_dev = dev_get_drvdata(dev);
	s16 cur;
	int ret;

	mutex_lock(&pi_dev->lock);
	cur = (s16)pi_dev->battery_current;
	ret = snprintf(buf, PAGE_SIZE, "%u\n", (u16)(cur < 0 ? -cur : cur));
	mutex_unlock(&pi_dev->lock);

	return ret;
}

static __maybe_unused DEVICE_ATTR_RO(battery_current);

/* Battery percentage attribute */
static ssize_t battery_percentage_show(struct device *dev,
				       struct device_attribute *attr, char *buf)
{
	struct pipower5_device *pi_dev = dev_get_drvdata(dev);
	int ret;

	mutex_lock(&pi_dev->lock);
	ret = snprintf(buf, PAGE_SIZE, "%u\n", pi_dev->battery_percentage);
	mutex_unlock(&pi_dev->lock);

	return ret;
}

static __maybe_unused DEVICE_ATTR_RO(battery_percentage);

/* Battery capacity attribute */
static ssize_t battery_capacity_show(struct device *dev,
				     struct device_attribute *attr, char *buf)
{
	struct pipower5_device *pi_dev = dev_get_drvdata(dev);
	int ret;

	mutex_lock(&pi_dev->lock);
	ret = snprintf(buf, PAGE_SIZE, "%u\n", pi_dev->battery_capacity);
	mutex_unlock(&pi_dev->lock);

	return ret;
}

static __maybe_unused DEVICE_ATTR_RO(battery_capacity);

/* Battery full (design) capacity in mAh — writable so larger packs report
 * correct design capacity / remaining capacity / estimated runtime. */
static ssize_t battery_full_capacity_show(struct device *dev,
					  struct device_attribute *attr,
					  char *buf)
{
	struct pipower5_device *pi_dev = dev_get_drvdata(dev);
	int ret;

	mutex_lock(&pi_dev->lock);
	ret = snprintf(buf, PAGE_SIZE, "%u\n", pi_dev->design_capacity_mah);
	mutex_unlock(&pi_dev->lock);

	return ret;
}

static ssize_t battery_full_capacity_store(struct device *dev,
					   struct device_attribute *attr,
					   const char *buf, size_t count)
{
	struct pipower5_device *pi_dev = dev_get_drvdata(dev);
	unsigned long value;
	int ret;

	ret = kstrtoul(buf, 10, &value);
	if (ret)
		return ret;

	if (value < PIPOWER5_BATTERY_CAPACITY_MIN_MAH ||
	    value > PIPOWER5_BATTERY_CAPACITY_MAX_MAH)
		return -EINVAL;

	mutex_lock(&pi_dev->lock);
	pi_dev->design_capacity_mah = (u32)value;
	mutex_unlock(&pi_dev->lock);

	/* Persist in the MCU so the value survives power cycles and driver reloads */
	if (pi_dev->client) {
		i2c_smbus_write_byte_data(pi_dev->client,
					  REG_WRITE_BATTERY_CAPACITY_L,
					  (u8)(value & 0xFF));
		i2c_smbus_write_byte_data(pi_dev->client,
					  REG_WRITE_BATTERY_CAPACITY_H,
					  (u8)((value >> 8) & 0xFF));
	}

	return count;
}

static struct device_attribute dev_attr_battery_full_capacity __maybe_unused =
	__ATTR(battery_full_capacity, 0664, battery_full_capacity_show,
	       battery_full_capacity_store);

/* Power source attribute */
static ssize_t power_source_show(struct device *dev,
				 struct device_attribute *attr, char *buf)
{
	struct pipower5_device *pi_dev = dev_get_drvdata(dev);
	int ret;

	mutex_lock(&pi_dev->lock);
	ret = snprintf(buf, PAGE_SIZE, "%u\n", pi_dev->power_source);
	mutex_unlock(&pi_dev->lock);

	return ret;
}

static __maybe_unused DEVICE_ATTR_RO(power_source);

/* Input plugged in attribute */
static ssize_t is_input_plugged_in_show(struct device *dev,
					struct device_attribute *attr,
					char *buf)
{
	struct pipower5_device *pi_dev = dev_get_drvdata(dev);
	int ret;

	mutex_lock(&pi_dev->lock);
	ret = snprintf(buf, PAGE_SIZE, "%u\n", pi_dev->is_input_plugged_in);
	mutex_unlock(&pi_dev->lock);

	return ret;
}

static __maybe_unused DEVICE_ATTR_RO(is_input_plugged_in);

/* Charging status attribute */
static ssize_t is_charging_show(struct device *dev,
				struct device_attribute *attr, char *buf)
{
	struct pipower5_device *pi_dev = dev_get_drvdata(dev);
	int ret;

	mutex_lock(&pi_dev->lock);
	ret = snprintf(buf, PAGE_SIZE, "%u\n", pi_dev->is_charging);
	mutex_unlock(&pi_dev->lock);

	return ret;
}

static __maybe_unused DEVICE_ATTR_RO(is_charging);

/* Firmware version attribute */
static ssize_t firmware_version_show(struct device *dev,
				     struct device_attribute *attr, char *buf)
{
	struct pipower5_device *pi_dev = dev_get_drvdata(dev);
	int ret;

	mutex_lock(&pi_dev->lock);
	ret = snprintf(buf, PAGE_SIZE, "%u.%u.%u\n", pi_dev->fw_major,
		       pi_dev->fw_minor, pi_dev->fw_patch);
	mutex_unlock(&pi_dev->lock);

	return ret;
}

static DEVICE_ATTR_RO(firmware_version);

/* Default on attribute */
static ssize_t default_on_show(struct device *dev,
			       struct device_attribute *attr, char *buf)
{
	struct pipower5_device *pi_dev = dev_get_drvdata(dev);
	int ret;

	mutex_lock(&pi_dev->lock);
	ret = snprintf(buf, PAGE_SIZE, "%u\n", pi_dev->default_on);
	mutex_unlock(&pi_dev->lock);

	return ret;
}

static DEVICE_ATTR_RO(default_on);

/* Board ID attribute */
static ssize_t board_id_show(struct device *dev, struct device_attribute *attr,
			     char *buf)
{
	struct pipower5_device *pi_dev = dev_get_drvdata(dev);
	int ret;

	mutex_lock(&pi_dev->lock);
	ret = snprintf(buf, PAGE_SIZE, "0x%04X\n", pi_dev->board_id);
	mutex_unlock(&pi_dev->lock);

	return ret;
}

static DEVICE_ATTR_RO(board_id);

/* Shutdown percentage attribute */
static ssize_t shutdown_percentage_show(struct device *dev,
					struct device_attribute *attr,
					char *buf)
{
	struct pipower5_device *pi_dev = dev_get_drvdata(dev);
	int ret;

	mutex_lock(&pi_dev->lock);
	ret = snprintf(buf, PAGE_SIZE, "%u\n", pi_dev->shutdown_percentage);
	mutex_unlock(&pi_dev->lock);

	return ret;
}

static ssize_t shutdown_percentage_store(struct device *dev,
					 struct device_attribute *attr,
					 const char *buf, size_t count)
{
	struct pipower5_device *pi_dev = dev_get_drvdata(dev);
	unsigned long value;
	int ret;

	ret = kstrtoul(buf, 10, &value);
	if (ret)
		return ret;

	if (value > 100)
		return -EINVAL;

	/* Do I2C write + cache update under one lock */
	mutex_lock(&pi_dev->lock);
	ret = __pipower5_write_byte(pi_dev, REG_WRITE_SHUTDOWN_PERCENTAGE,
				    (u8)value);
	if (ret == 0) {
		pi_dev->shutdown_percentage = (u8)value;
		ret = count;
	}
	mutex_unlock(&pi_dev->lock);

	return ret;
}

static struct device_attribute dev_attr_shutdown_percentage __maybe_unused =
	__ATTR(shutdown_percentage, 0664, shutdown_percentage_show,
	       shutdown_percentage_store);

/* Battery internal resistor attribute */
static ssize_t battery_internal_resistor_show(struct device *dev,
					      struct device_attribute *attr,
					      char *buf)
{
	struct pipower5_device *pi_dev = dev_get_drvdata(dev);
	int ret;

	mutex_lock(&pi_dev->lock);
	ret = snprintf(buf, PAGE_SIZE, "%u\n",
		       pi_dev->battery_internal_resistor);
	mutex_unlock(&pi_dev->lock);

	return ret;
}

static DEVICE_ATTR_RO(battery_internal_resistor);

/* Power button state attribute */
static ssize_t power_button_state_show(struct device *dev,
				       struct device_attribute *attr, char *buf)
{
	struct pipower5_device *pi_dev = dev_get_drvdata(dev);
	int ret;

	mutex_lock(&pi_dev->lock);
	ret = snprintf(buf, PAGE_SIZE, "%u\n", pi_dev->power_button_state);
	mutex_unlock(&pi_dev->lock);

	return ret;
}

static ssize_t power_button_state_store(struct device *dev,
					struct device_attribute *attr,
					const char *buf, size_t count)
{
	struct pipower5_device *pi_dev = dev_get_drvdata(dev);
	unsigned long value;
	int ret;

	ret = kstrtoul(buf, 10, &value);
	if (ret)
		return ret;

	/* Only accept 0 to reset the power button state register */
	if (value != 0)
		return -EINVAL;

	/* Hold lock for the I2C write */
	mutex_lock(&pi_dev->lock);
	ret = __pipower5_write_byte(pi_dev, REG_WRITE_POWER_BTN_STATE, 0);
	mutex_unlock(&pi_dev->lock);

	if (ret == 0)
		return count;
	return ret;
}

static struct device_attribute dev_attr_power_button_state __maybe_unused =
	__ATTR(power_button_state, 0664, power_button_state_show,
	       power_button_state_store);

/* Shutdown request attribute */
static ssize_t shutdown_request_show(struct device *dev,
				     struct device_attribute *attr, char *buf)
{
	struct pipower5_device *pi_dev = dev_get_drvdata(dev);
	int ret;

	mutex_lock(&pi_dev->lock);
	ret = snprintf(buf, PAGE_SIZE, "%u\n", pi_dev->shutdown_request);
	mutex_unlock(&pi_dev->lock);

	return ret;
}

static __maybe_unused DEVICE_ATTR_RO(shutdown_request);

/* Charge current max attribute */
static ssize_t charge_current_max_show(struct device *dev,
				       struct device_attribute *attr, char *buf)
{
	struct pipower5_device *pi_dev = dev_get_drvdata(dev);
	int ret;

	mutex_lock(&pi_dev->lock);
	/* The MCU updates the charge-current setting at runtime; re-read the
   * register here so the attribute never reports a stale (boot-time) value. */
	ret = __pipower5_read_byte(pi_dev, REG_READ_CHARGE_CURRENT_MAX);
	if (ret >= 0)
		pi_dev->charge_current_max = (u8)ret;
	ret = snprintf(buf, PAGE_SIZE, "%u\n", pi_dev->charge_current_max);
	mutex_unlock(&pi_dev->lock);

	return ret;
}

static DEVICE_ATTR_RO(charge_current_max);

/* Buzzer volume attribute */
static ssize_t buzzer_volume_show(struct device *dev,
				  struct device_attribute *attr, char *buf)
{
	struct pipower5_device *pi_dev = dev_get_drvdata(dev);
	int ret;

	mutex_lock(&pi_dev->lock);
	ret = snprintf(buf, PAGE_SIZE, "%u\n", pi_dev->buzzer_volume);
	mutex_unlock(&pi_dev->lock);

	return ret;
}

static ssize_t buzzer_volume_store(struct device *dev,
				   struct device_attribute *attr,
				   const char *buf, size_t count)
{
	struct pipower5_device *pi_dev = dev_get_drvdata(dev);
	unsigned int value;
	int ret;

	ret = kstrtouint(buf, 10, &value);
	if (ret) {
		return ret;
	}

	/* User-facing scale: 0-10. Clamp. */
	if (value > 10) {
		value = 10;
	}

	buzzer_volume = value;

	/* MCU register accepts 0-10 directly (confirmed by SPC library) */
	mutex_lock(&pi_dev->lock);
	pi_dev->buzzer_volume = (u8)value;
	ret = __pipower5_write_byte(pi_dev, REG_WRITE_BUZZER_VOL, (u8)value);
	mutex_unlock(&pi_dev->lock);

	if (ret < 0) {
		return ret;
	}

	return count;
}

static struct device_attribute dev_attr_buzzer_volume =
	__ATTR(buzzer_volume, 0664, buzzer_volume_show, buzzer_volume_store);

/* ==================== Buzzer Playback ==================== */

/* Maximum duration for a single continuous tone (5s safety limit). */
#define PIPOWER5_BUZZER_MAX_SINGLE_MS 5000
/* Maximum per-note duration (30s safety limit). */
#define PIPOWER5_BUZZER_MAX_NOTE_MS 30000

/*
 * Buzzer work callback — runs on pi_dev->wq.
 * Writes frequencies to hardware with explicit lock management:
 * caller holds no lock, this function acquires/releases as needed.
 */
static void pipower5_buzzer_work_func(struct work_struct *work)
{
	struct delayed_work *dwork = to_delayed_work(work);
	struct pipower5_device *pi_dev =
		container_of(dwork, struct pipower5_device, buzzer_work);
	struct buzzer_note *note;

	/* Safety: no more notes or empty sequence → silence */
	if (pi_dev->buzzer_note_index >= pi_dev->buzzer_note_count) {
		mutex_lock(&pi_dev->lock);
		__pipower5_write_word(pi_dev, REG_WRITE_BUZZER_FEQ_L, 0);
		mutex_unlock(&pi_dev->lock);
		pi_dev->buzzer_playing = false;
		return;
	}

	note = &pi_dev->buzzer_notes[pi_dev->buzzer_note_index];

	if (pi_dev->buzzer_playing) {
		/* Finished playing current note → turn off buzzer, advance */
		mutex_lock(&pi_dev->lock);
		__pipower5_write_word(pi_dev, REG_WRITE_BUZZER_FEQ_L, 0);
		mutex_unlock(&pi_dev->lock);
		pi_dev->buzzer_playing = false;
		pi_dev->buzzer_note_index++;

		if (pi_dev->buzzer_note_index < pi_dev->buzzer_note_count) {
			/* Start next note immediately */
			queue_delayed_work(pi_dev->wq, &pi_dev->buzzer_work, 0);
		}
	} else {
		/* Start playing a new note — write frequency as 16-bit word (matching SPC library) */
		mutex_lock(&pi_dev->lock);
		__pipower5_write_word(pi_dev, REG_WRITE_BUZZER_FEQ_L,
				      note->freq);
		mutex_unlock(&pi_dev->lock);
		pi_dev->buzzer_playing = true;

		/* Schedule note-off after duration (with safety cap) */
		if (note->duration_ms > 0) {
			unsigned int dur = note->duration_ms;
			if (dur > PIPOWER5_BUZZER_MAX_NOTE_MS)
				dur = PIPOWER5_BUZZER_MAX_NOTE_MS;
			queue_delayed_work(pi_dev->wq, &pi_dev->buzzer_work,
					   msecs_to_jiffies(dur));
		} else {
			/* Zero duration → turn off immediately */
			queue_delayed_work(pi_dev->wq, &pi_dev->buzzer_work, 1);
		}
	}
}

/*
 * buzzer_play write-only sysfs:
 *   Event name: "power_disconnected" → plays built-in sequence
 *   Sequence:   "freq,dur;freq,dur;..."
 *   Single:     "freq"  → auto-stops after 5 s
 *   Stop:       "0"     → immediate silence
 */

/* Event name -> buzzer sequence lookup table */
/* Event name -> buzzer sequence lookup */
/* Event buzzer sequences (frequencies matching original main branch constants.py)
 *   battery_activated:             A4,50:p,100:B4,50
 *   low_battery:                   A4,50:p,100:A4,50
 *   power_disconnected:            D5,50:p,100:G4,50
 *   power_restored:                G4,50:p,100:D5,50
 *   power_insufficient:            B4,50:p,100:B4,50:p,100:B4,100
 *   battery_critical_shutdown:     C6,50:p,60:C6,50:p,60:C6,100
 *   battery_voltage_critical:      C6,50:p,60:C6,50:p,60:C6,100:p,60:C6,100
 */
/* Maximum sequence string length per event */
#define BUZZER_MAX_SEQ_LEN 256
static char buzzer_event_seqs[7][BUZZER_MAX_SEQ_LEN];

static const struct {
	const char *name;
	const char *default_seq;
} buzzer_events[] = {
	{ "battery_activated", "440,50;0,100;494,50" },
	{ "low_battery", "440,50;0,100;440,50" },
	{ "power_disconnected", "587,50;0,100;392,50" },
	{ "power_restored", "392,50;0,100;587,50" },
	{ "power_insufficient", "494,50;0,100;494,50;0,100;494,100" },
	{ "battery_critical_shutdown", "1047,50;0,60;1047,50;0,60;1047,100" },
	{ "battery_voltage_critical_shutdown",
	  "1047,50;0,60;1047,50;0,60;1047,100;0,60;1047,100" },
};

static const char *buzzer_lookup_event(const char *name)
{
	int i;
	for (i = 0; i < ARRAY_SIZE(buzzer_events); i++) {
		if (strcmp(name, buzzer_events[i].name) == 0)
			return buzzer_event_seqs[i][0] ?
				       buzzer_event_seqs[i] :
				       buzzer_events[i].default_seq;
	}
	return NULL;
}

static int buzzer_event_index(const char *name)
{
	int i;
	for (i = 0; i < ARRAY_SIZE(buzzer_events); i++)
		if (strcmp(name, buzzer_events[i].name) == 0)
			return i;
	return -1;
}

/* buzz_seq sysfs: show/set all event sequences (key=value per line) */
static ssize_t buzz_seq_show(struct device *dev, struct device_attribute *attr,
			     char *buf)
{
	int i, len = 0;
	for (i = 0; i < ARRAY_SIZE(buzzer_events); i++) {
		const char *s = buzzer_event_seqs[i][0] ?
					buzzer_event_seqs[i] :
					buzzer_events[i].default_seq;
		len += snprintf(buf + len, PAGE_SIZE - len, "%s=%s\n",
				buzzer_events[i].name, s);
	}
	return len;
}

static ssize_t buzz_seq_store(struct device *dev, struct device_attribute *attr,
			      const char *buf, size_t count)
{
	char *line, *tmp, *orig, *eq;
	orig = kstrndup(buf, count, GFP_KERNEL);
	if (!orig)
		return -ENOMEM;
	tmp = orig;
	while ((line = strsep(&tmp, "\n")) != NULL) {
		while (*line == ' ' || *line == '\t')
			line++;
		if (!*line)
			continue;
		eq = strchr(line, '=');
		if (!eq)
			continue;
		*eq = '\0';
		int idx = buzzer_event_index(line);
		if (idx >= 0) {
			char *val = eq + 1;
			while (*val == ' ')
				val++;
			strscpy(buzzer_event_seqs[idx], val,
				BUZZER_MAX_SEQ_LEN);
			dev_info(dev, "buzz_seq: %s updated\n",
				 buzzer_events[idx].name);
		}
	}
	kfree(orig);
	return count;
}
static DEVICE_ATTR_RW(buzz_seq);

/* Load sequences from config file (called at probe) */
void pipower5_buzz_seq_load(const char *buf, size_t len)
{
	char *tmp, *orig, *line, *eq;
	orig = kmalloc(len + 1, GFP_KERNEL);
	if (!orig)
		return;
	memcpy(orig, buf, len);
	orig[len] = '\0';
	tmp = orig;
	while ((line = strsep(&tmp, "\n")) != NULL) {
		while (*line == ' ' || *line == '\t')
			line++;
		if (!*line || *line == '#')
			continue;
		eq = strchr(line, '=');
		if (!eq)
			continue;
		*eq = '\0';
		int idx = buzzer_event_index(line);
		if (idx >= 0)
			strscpy(buzzer_event_seqs[idx], eq + 1,
				BUZZER_MAX_SEQ_LEN);
	}
	kfree(orig);
}

static ssize_t buzzer_play_store(struct device *dev,
				 struct device_attribute *attr, const char *buf,
				 size_t count)
{
	struct pipower5_device *pi_dev = dev_get_drvdata(dev);
	char *tmp, *pair, *token;
	int i = 0;
	unsigned int single_freq;
	const char *seq;
	char trimmed[64];

	/* Cancel any ongoing playback */
	cancel_delayed_work_sync(&pi_dev->buzzer_work);

	pi_dev->buzzer_note_count = 0;
	pi_dev->buzzer_note_index = 0;
	pi_dev->buzzer_playing = false;

	/* Trim trailing newline */
	strscpy(trimmed, buf, sizeof(trimmed));
	trimmed[strcspn(trimmed, "\n")] = '\0';

	/* Check for event name (no comma/semicolon, not a number) */
	if (!strpbrk(trimmed, ",;") &&
	    sscanf(trimmed, "%u", &single_freq) != 1) {
		seq = buzzer_lookup_event(trimmed);
		if (seq) {
			/* Found event -> use built-in sequence, skip kstrndup */
			tmp = kstrdup(seq, GFP_KERNEL);
			if (!tmp)
				return count;
			goto parse_loop;
		}
		/* Unknown name, treat as stop */
		mutex_lock(&pi_dev->lock);
		__pipower5_write_word(pi_dev, REG_WRITE_BUZZER_FEQ_L, 0);
		mutex_unlock(&pi_dev->lock);
		dev_warn(dev, "buzzer_play: unknown event '%s'\n", trimmed);
		return count;
	}

	/* Single-frequency mode (no comma/semicolon, is a number) */
	if (!strpbrk(buf, ",;")) {
		if (sscanf(buf, "%u", &single_freq) == 1) {
			if (single_freq == 0 || single_freq > 65534) {
				mutex_lock(&pi_dev->lock);
				__pipower5_write_word(
					pi_dev, REG_WRITE_BUZZER_FEQ_L, 0);
				mutex_unlock(&pi_dev->lock);
			} else {
				mutex_lock(&pi_dev->lock);
				__pipower5_write_word(pi_dev,
						      REG_WRITE_BUZZER_FEQ_L,
						      (u16)single_freq);
				mutex_unlock(&pi_dev->lock);
				pi_dev->buzzer_notes[0].freq = (u16)single_freq;
				pi_dev->buzzer_notes[0].duration_ms =
					PIPOWER5_BUZZER_MAX_SINGLE_MS;
				pi_dev->buzzer_note_count = 1;
				pi_dev->buzzer_note_index = 0;
				pi_dev->buzzer_playing = true;
				queue_delayed_work(
					pi_dev->wq, &pi_dev->buzzer_work,
					msecs_to_jiffies(
						PIPOWER5_BUZZER_MAX_SINGLE_MS));
			}
		}
		return count;
	}

	/* Blank/newline only -> stop */
	if (count <= 1)
		return count;

	/* Make a writable copy for strsep */
	tmp = kstrndup(buf, count, GFP_KERNEL);
	if (!tmp)
		return -ENOMEM;

	/* Parse "freq,dur;freq,dur;..." pairs */
parse_loop:
	pair = tmp;
	while ((token = strsep(&pair, ";\n")) != NULL) {
		unsigned int freq, dur;

		/* Skip empty tokens */
		while (*token == ' ' || *token == '\t')
			token++;
		if (*token == '\0')
			continue;

		if (sscanf(token, "%u,%u", &freq, &dur) != 2)
			continue;
		if (i >= PIPOWER5_MAX_BUZZER_SEQUENCE)
			break;

		/* Cap per-note duration */
		if (dur > PIPOWER5_BUZZER_MAX_NOTE_MS)
			dur = PIPOWER5_BUZZER_MAX_NOTE_MS;

		pi_dev->buzzer_notes[i].freq = (u16)freq;
		pi_dev->buzzer_notes[i].duration_ms = (u16)dur;
		i++;
	}

	kfree(tmp);
	pi_dev->buzzer_note_count = i;

	if (i > 0) {
		/* Start playback */
		pi_dev->buzzer_note_index = 0;
		pi_dev->buzzer_playing = false;
		queue_delayed_work(pi_dev->wq, &pi_dev->buzzer_work, 0);
	}

	return count;
}

static struct device_attribute dev_attr_buzzer_play =
	__ATTR(buzzer_play, 0664, NULL, buzzer_play_store);

/* Initialise buzzer delayed work (called from probe) */
void pipower5_buzzer_init(struct pipower5_device *pi_dev)
{
	INIT_DELAYED_WORK(&pi_dev->buzzer_work, pipower5_buzzer_work_func);
	pi_dev->buzzer_note_count = 0;
	pi_dev->buzzer_note_index = 0;
	pi_dev->buzzer_playing = false;
}

/* ── Event-triggered buzzer ────────────────────────────────────────────── */

/* Event-triggered buzzer: lookup event name in table and play sequence */
void pipower5_buzzer_event(struct pipower5_device *pi_dev,
			   const char *event_name)
{
	const char *seq = buzzer_lookup_event(event_name);
	char *tmp, *pair, *token;
	int i = 0;
	unsigned int freq, dur;

	if (!seq)
		return;
	/* Per-event bitmask: event index → buzz_on bit */
	{
		int idx = buzzer_event_index(event_name);
		if (idx >= 0 && !(buzz_on & (1 << idx)))
			return; /* this event is disabled */
		if (idx < 0 && !buzz_on)
			return; /* unknown event, global disable */
	}

	cancel_delayed_work_sync(&pi_dev->buzzer_work);
	pi_dev->buzzer_note_count = 0;
	pi_dev->buzzer_note_index = 0;
	pi_dev->buzzer_playing = false;

	tmp = kstrdup(seq, GFP_KERNEL);
	if (!tmp)
		return;

	pair = tmp;
	while ((token = strsep(&pair, ";")) != NULL) {
		while (*token == ' ' || *token == '\t')
			token++;
		if (*token == '\0')
			continue;
		if (i >= PIPOWER5_MAX_BUZZER_SEQUENCE)
			break;
		if (sscanf(token, "%u,%u", &freq, &dur) != 2)
			continue;
		pi_dev->buzzer_notes[i].freq = (u16)freq;
		pi_dev->buzzer_notes[i].duration_ms = (u16)dur;
		i++;
	}
	kfree(tmp);
	pi_dev->buzzer_note_count = i;
	if (i > 0) {
		pi_dev->buzzer_note_index = 0;
		pi_dev->buzzer_playing = false;
		queue_delayed_work(pi_dev->wq, &pi_dev->buzzer_work, 0);
	}
}

/* buzz_on sysfs: show/set 8-bit mask */
static ssize_t buzz_on_show(struct device *dev, struct device_attribute *attr,
			    char *buf)
{
	return snprintf(buf, PAGE_SIZE, "0x%02X\n", (unsigned int)buzz_on);
}
static ssize_t buzz_on_store(struct device *dev, struct device_attribute *attr,
			     const char *buf, size_t count)
{
	unsigned long val;
	if (kstrtoul(buf, 0, &val) == 0)
		buzz_on = (unsigned int)(val & 0x7F);
	return count;
}
static DEVICE_ATTR_RW(buzz_on);

/* vbus_enable: control input power (for power failure simulation) */
static ssize_t vbus_enable_show(struct device *dev,
				struct device_attribute *attr, char *buf)
{
	struct pipower5_device *pi_dev = dev_get_drvdata(dev);
	return snprintf(buf, PAGE_SIZE, "%d\n", pi_dev->vbus_enabled ? 1 : 0);
}
static ssize_t vbus_enable_store(struct device *dev,
				 struct device_attribute *attr, const char *buf,
				 size_t count)
{
	struct pipower5_device *pi_dev = dev_get_drvdata(dev);
	unsigned long val;
	if (kstrtoul(buf, 10, &val) != 0)
		return -EINVAL;
	if (val)
		pipower5_enable_vbus(pi_dev);
	else
		pipower5_disable_vbus(pi_dev);
	return count;
}
static DEVICE_ATTR_RW(vbus_enable);

/* Driver version attribute */
static ssize_t driver_version_show(struct device *dev,
				   struct device_attribute *attr, char *buf)
{
	return snprintf(buf, PAGE_SIZE, "%s\n", PIPOWER5_DRIVER_VERSION);
}

static __maybe_unused DEVICE_ATTR_RO(driver_version);

/* Input power attribute (voltage * current, mW) */
static ssize_t input_power_show(struct device *dev,
				struct device_attribute *attr, char *buf)
{
	struct pipower5_device *pi_dev = dev_get_drvdata(dev);
	unsigned int power;
	int ret;

	mutex_lock(&pi_dev->lock);
	power = (unsigned int)pi_dev->input_voltage * pi_dev->input_current;
	ret = snprintf(buf, PAGE_SIZE, "%u\n", power);
	mutex_unlock(&pi_dev->lock);

	return ret;
}

static __maybe_unused DEVICE_ATTR_RO(input_power);

/* Battery power attribute (voltage * |current|, μW) */
static ssize_t battery_power_show(struct device *dev,
				  struct device_attribute *attr, char *buf)
{
	struct pipower5_device *pi_dev = dev_get_drvdata(dev);
	s16 cur;
	unsigned int power;
	int ret;

	mutex_lock(&pi_dev->lock);
	cur = (s16)pi_dev->battery_current;
	power = (unsigned int)pi_dev->battery_voltage * (cur < 0 ? -cur : cur);
	ret = snprintf(buf, PAGE_SIZE, "%u\n", power);
	mutex_unlock(&pi_dev->lock);

	return ret;
}

static __maybe_unused DEVICE_ATTR_RO(battery_power);

/* Events log attribute */
static ssize_t events_show(struct device *dev, struct device_attribute *attr,
			   char *buf)
{
	struct pipower5_device *pi_dev = dev_get_drvdata(dev);
	int len = 0;
	int i, idx;
	unsigned long now = jiffies;

	mutex_lock(&pi_dev->lock);
	for (i = 0; i < pi_dev->event_count; i++) {
		idx = (pi_dev->event_head - pi_dev->event_count + i +
		       PIPOWER5_EVENT_LOG_SIZE) %
		      PIPOWER5_EVENT_LOG_SIZE;
		unsigned long age_sec = (now - pi_dev->event_times[idx]) / HZ;
		len += snprintf(buf + len, PAGE_SIZE - len, "[%lus ago] %s\n",
				age_sec, pi_dev->event_log[idx]);
	}
	mutex_unlock(&pi_dev->lock);

	if (len == 0)
		len = snprintf(buf, PAGE_SIZE, "(no events yet)\n");
	return len;
}
static DEVICE_ATTR_RO(events);

/* Output power attribute (voltage * current, mW) */
static ssize_t output_power_show(struct device *dev,
				 struct device_attribute *attr, char *buf)
{
	struct pipower5_device *pi_dev = dev_get_drvdata(dev);
	unsigned int power;
	int ret;

	mutex_lock(&pi_dev->lock);
	power = (unsigned int)pi_dev->output_voltage * pi_dev->output_current;
	ret = snprintf(buf, PAGE_SIZE, "%u\n", power);
	mutex_unlock(&pi_dev->lock);

	return ret;
}

static __maybe_unused DEVICE_ATTR_RO(output_power);

/* ── Estimated runtime (always-on, updated every poll) ────────────── */
static ssize_t estimated_runtime_show(struct device *dev,
				      struct device_attribute *attr, char *buf)
{
	struct pipower5_device *pi_dev = dev_get_drvdata(dev);
	u32 runtime;
	mutex_lock(&pi_dev->lock);
	runtime = pi_dev->estimated_runtime;
	mutex_unlock(&pi_dev->lock);
	return snprintf(buf, PAGE_SIZE, "%u\n", runtime);
}
static __maybe_unused DEVICE_ATTR_RO(estimated_runtime);

/* ── Power Failure Test ──────────────────────────────────────────── */

static void pipower5_pft_work_func(struct work_struct *work)
{
	struct delayed_work *dwork = to_delayed_work(work);
	struct pipower5_device *pi_dev =
		container_of(dwork, struct pipower5_device, pft_work);
	u16 bv, bc, ov, oc;

	mutex_lock(&pi_dev->lock);

	if (!pi_dev->pft_running) {
		mutex_unlock(&pi_dev->lock);
		return;
	}

	pi_dev->pft_elapsed++;

	/* Sample current values */
	bv = pi_dev->battery_voltage;
	bc = (u16)abs((s16)pi_dev->battery_current); /* discharge as positive */
	ov = pi_dev->output_voltage;
	oc = pi_dev->output_current;

	/* Running aggregates */
	pi_dev->pft_samples++;
	pi_dev->pft_bat_v_sum += bv;
	pi_dev->pft_bat_c_sum += bc;
	pi_dev->pft_out_v_sum += ov;
	pi_dev->pft_out_c_sum += oc;
	if (bv > pi_dev->pft_bat_v_max)
		pi_dev->pft_bat_v_max = bv;
	if (bc > pi_dev->pft_bat_c_max)
		pi_dev->pft_bat_c_max = bc;
	if (ov > pi_dev->pft_out_v_max)
		pi_dev->pft_out_v_max = ov;
	if (oc > pi_dev->pft_out_c_max)
		pi_dev->pft_out_c_max = oc;
	if (bv < pi_dev->pft_bat_v_min || pi_dev->pft_bat_v_min == 0)
		pi_dev->pft_bat_v_min = bv;
	if (bc < pi_dev->pft_bat_c_min || pi_dev->pft_bat_c_min == 0)
		pi_dev->pft_bat_c_min = bc;
	if (ov < pi_dev->pft_out_v_min || pi_dev->pft_out_v_min == 0)
		pi_dev->pft_out_v_min = ov;
	if (oc < pi_dev->pft_out_c_min || pi_dev->pft_out_c_min == 0)
		pi_dev->pft_out_c_min = oc;

	if (pi_dev->pft_elapsed >= pi_dev->pft_test_time) {
		/* Test complete — re-enable VBUS, compute results */
		u32 n = pi_dev->pft_samples;
		u64 delta_mah = pi_dev->mah_consumed - pi_dev->pft_mah_start;

		mutex_unlock(&pi_dev->lock);
		pipower5_enable_vbus(pi_dev);
		mutex_lock(&pi_dev->lock);
		pi_dev->vbus_enabled = true;
		pi_dev->pft_running = false;
		pi_dev->pft_settling = true;

		pi_dev->pft_restore_sent = false;

		pi_dev->pft_ext_since = 0;
		pi_dev->pft_settle_jiffies = jiffies;
		pi_dev->battery_activated_jiffies = 0;

		{
			u8 bat_pct_end = pi_dev->battery_percentage;
			u8 bat_pct_used = pi_dev->pft_bat_pct_start >
							  bat_pct_end ?
						  pi_dev->pft_bat_pct_start -
							  bat_pct_end :
						  0;
			s32 avail_pct = (s32)bat_pct_end -
					(s32)pi_dev->shutdown_percentage;
			u32 avail_cap =
				avail_pct > 0 ?
					(u32)avail_pct *
						pi_dev->design_capacity_mah *
						9 / 1000 :
					0;

			scnprintf(
				pi_dev->pft_result, sizeof(pi_dev->pft_result),
				"{\"elapsed_s\":%u,\"samples\":%u,"
				"\"bat_voltage_avg\":%u,\"bat_current_avg\":%u,"
				"\"bat_voltage_max\":%u,\"bat_current_max\":%u,"
				"\"bat_voltage_min\":%u,\"bat_current_min\":%u,"
				"\"out_voltage_avg\":%u,\"out_current_avg\":%u,"
				"\"out_voltage_max\":%u,\"out_current_max\":%u,"
				"\"out_voltage_min\":%u,\"out_current_min\":%u,"
				"\"delta_mah\":%llu,\"estimated_runtime_s\":%u,"
				"\"bat_percent_used\":%u,\"available_bat_capacity\":%u}",
				pi_dev->pft_elapsed, n,
				n ? (u32)(pi_dev->pft_bat_v_sum / n) : 0,
				n ? (u32)(pi_dev->pft_bat_c_sum / n) : 0,
				pi_dev->pft_bat_v_max, pi_dev->pft_bat_c_max,
				pi_dev->pft_bat_v_min, pi_dev->pft_bat_c_min,
				n ? (u32)(pi_dev->pft_out_v_sum / n) : 0,
				n ? (u32)(pi_dev->pft_out_c_sum / n) : 0,
				pi_dev->pft_out_v_max, pi_dev->pft_out_c_max,
				pi_dev->pft_out_v_min, pi_dev->pft_out_c_min,
				delta_mah, pi_dev->estimated_runtime,
				bat_pct_used, avail_cap);
		}

		dev_info(
			&pi_dev->client->dev,
			"PFT done: %us, %u samples, delta_mah=%llu, est_runtime=%us\n",
			pi_dev->pft_elapsed, n, delta_mah,
			pi_dev->estimated_runtime);
	} else {
		/* Schedule next sample in 1 second */
		queue_delayed_work(pi_dev->wq, &pi_dev->pft_work,
				   msecs_to_jiffies(1000));
	}
	mutex_unlock(&pi_dev->lock);
}

static ssize_t power_failure_test_show(struct device *dev,
				       struct device_attribute *attr, char *buf)
{
	struct pipower5_device *pi_dev = dev_get_drvdata(dev);
	int ret;

	mutex_lock(&pi_dev->lock);
	if (pi_dev->pft_running)
		ret = snprintf(buf, PAGE_SIZE, "running %u %u\n",
			       pi_dev->pft_elapsed, pi_dev->pft_test_time);
	else if (pi_dev->pft_result[0])
		ret = snprintf(buf, PAGE_SIZE, "done %s\n", pi_dev->pft_result);
	else
		ret = snprintf(buf, PAGE_SIZE, "idle\n");
	mutex_unlock(&pi_dev->lock);

	return ret;
}

static ssize_t power_failure_test_store(struct device *dev,
					struct device_attribute *attr,
					const char *buf, size_t count)
{
	struct pipower5_device *pi_dev = dev_get_drvdata(dev);
	unsigned long val;

	if (kstrtoul(buf, 10, &val) != 0)
		return -EINVAL;

	mutex_lock(&pi_dev->lock);

	if (val == 0) {
		/* Cancel */
		if (pi_dev->pft_running) {
			cancel_delayed_work_sync(&pi_dev->pft_work);
			pi_dev->pft_running = false;
			pi_dev->pft_result[0] = '\0';
			pi_dev->pft_settling = true;

			pi_dev->pft_restore_sent = false;

			pi_dev->pft_ext_since = 0;
			pi_dev->pft_settle_jiffies = jiffies;
			pi_dev->battery_activated_jiffies = 0;
			mutex_unlock(&pi_dev->lock);
			pipower5_enable_vbus(pi_dev);
			dev_info(&pi_dev->client->dev, "PFT cancelled\n");
			return count;
		}
		mutex_unlock(&pi_dev->lock);
		return count;
	}

	/* Clamp test time */
	if (val < 10)
		val = 10;
	if (val > 600)
		val = 600;

	if (pi_dev->pft_running) {
		mutex_unlock(&pi_dev->lock);
		dev_warn(&pi_dev->client->dev, "PFT already running\n");
		return -EBUSY;
	}

	/* Pre-check: must be on external power, battery > 80% */
	if (!pi_dev->is_input_plugged_in) {
		mutex_unlock(&pi_dev->lock);
		dev_warn(&pi_dev->client->dev, "PFT requires external power\n");
		return -EINVAL;
	}

	/* Reset PFT state */
	pi_dev->pft_running = true;
	pi_dev->pft_test_time = (u32)val;
	pi_dev->pft_elapsed = 0;
	pi_dev->pft_samples = 0;
	pi_dev->pft_bat_v_sum = pi_dev->pft_bat_c_sum = 0;
	pi_dev->pft_out_v_sum = pi_dev->pft_out_c_sum = 0;
	pi_dev->pft_bat_v_max = pi_dev->pft_bat_c_max = 0;
	pi_dev->pft_out_v_max = pi_dev->pft_out_c_max = 0;
	pi_dev->pft_bat_v_min = pi_dev->pft_bat_c_min = 0;
	pi_dev->pft_out_v_min = pi_dev->pft_out_c_min = 0;
	pi_dev->pft_mah_start = pi_dev->mah_consumed;
	pi_dev->pft_bat_pct_start = pi_dev->battery_percentage;
	pi_dev->pft_result[0] = '\0';
	pi_dev->pft_start_jiffies = jiffies;

	mutex_unlock(&pi_dev->lock);

	/* Disable VBUS (external power off) */
	pipower5_disable_vbus(pi_dev);
	pi_dev->vbus_enabled = false;
	dev_info(&pi_dev->client->dev, "PFT started: %us\n",
		 pi_dev->pft_test_time);

	/* Start sampling in 1 second */
	queue_delayed_work(pi_dev->wq, &pi_dev->pft_work,
			   msecs_to_jiffies(1000));

	return count;
}
static __maybe_unused DEVICE_ATTR_RW(power_failure_test);

/* ── Stats & PFT lifecycle ───────────────────────────────────────── */

void pipower5_stats_init(struct pipower5_device *pi_dev)
{
	pi_dev->mah_consumed = 0;
	pi_dev->last_sample_jiffies = jiffies;
	pi_dev->estimated_runtime = 0;
}

void pipower5_stats_update(struct pipower5_device *pi_dev)
{
	s16 batt_cur = (s16)pi_dev->battery_current;
	unsigned long now = jiffies;
	unsigned long dt_jiffies;
	u32 batt_pct, shutdown_pct;
	s32 remaining_pct;
	u32 avg_ma;

	/* ── Cumulative mAh discharge ── */
	if (batt_cur < 0) {
		/* Discharging: batt_cur negative → use absolute value */
		u32 discharge_ma = (u32)(-batt_cur);
		dt_jiffies = now - pi_dev->last_sample_jiffies;
		/* mah_consumed stored as mAh * 1000 (fixed-point).
     * ΔmAh = mA * (Δjiffies / HZ) / 3600 * 1000
     *      = mA * Δjiffies * 1000 / (HZ * 3600) */
		pi_dev->mah_consumed +=
			(u64)discharge_ma * dt_jiffies * 1000 / (HZ * 3600);
	}
	pi_dev->last_sample_jiffies = now;

	/* ── Estimated runtime ── */
	batt_pct = pi_dev->battery_percentage;
	shutdown_pct = pi_dev->shutdown_percentage;

	if (batt_pct <= shutdown_pct) {
		pi_dev->estimated_runtime = 0;
	} else if (batt_cur >= 0) {
		/* Charging or idle → effectively unlimited (cap for display) */
		pi_dev->estimated_runtime = 999999;
	} else {
		remaining_pct = (s32)batt_pct - (s32)shutdown_pct;
		if (remaining_pct <= 0) {
			pi_dev->estimated_runtime = 0;
		} else {
			/* Use a short moving average of discharge current to smooth jitter.
       * Simple: use current sample directly (updated at 1Hz, already stable). */
			avg_ma = (u32)(-batt_cur);
			if (avg_ma == 0)
				avg_ma = 1;
			/* Capacity available: remaining_pct% of design capacity × 0.9 (usable) */
			pi_dev->estimated_runtime =
				(u32)((u64)remaining_pct *
				      pi_dev->design_capacity_mah * 9 * 3600 /
				      (avg_ma * 1000));
		}
	}
}

void pipower5_pft_init(struct pipower5_device *pi_dev)
{
	INIT_DELAYED_WORK(&pi_dev->pft_work, pipower5_pft_work_func);
	pi_dev->pft_running = false;
	pi_dev->pft_result[0] = '\0';
}

void pipower5_pft_start(struct pipower5_device *pi_dev, u32 test_time)
{
	/* Wrapper for sysfs store — not used externally */
}

void pipower5_pft_cancel(struct pipower5_device *pi_dev)
{
	if (pi_dev->pft_running) {
		cancel_delayed_work_sync(&pi_dev->pft_work);
		pi_dev->pft_running = false;
		pi_dev->pft_result[0] = '\0';
	}
}

/* Device-specific ABI groups attached to the hwmon device. */
static struct attribute *pipower5_info_attrs[] = {
	&dev_attr_firmware_version.attr,
	&dev_attr_board_id.attr,
	&dev_attr_default_on.attr,
	&dev_attr_battery_internal_resistor.attr,
	&dev_attr_charge_current_max.attr,
	NULL,
};

static const struct attribute_group pipower5_info_group = {
	.name = "pipower5_info",
	.attrs = pipower5_info_attrs,
};

static struct attribute *pipower5_buzzer_attrs[] = {
	&dev_attr_buzzer_volume.attr,
	&dev_attr_buzz_on.attr,
	&dev_attr_buzz_seq.attr,
	&dev_attr_buzzer_play.attr,
	NULL,
};

static const struct attribute_group pipower5_buzzer_group = {
	.name = "pipower5_buzzer",
	.attrs = pipower5_buzzer_attrs,
};

static struct attribute *pipower5_test_attrs[] = {
	&dev_attr_vbus_enable.attr,
	NULL,
};

static const struct attribute_group pipower5_test_group = {
	.name = "pipower5_test",
	.attrs = pipower5_test_attrs,
};

static struct attribute *pipower5_state_attrs[] = {
	&dev_attr_events.attr,
	NULL,
};

static const struct attribute_group pipower5_state_group = {
	.name = "pipower5_state",
	.attrs = pipower5_state_attrs,
};

static const struct attribute_group *pipower5_extra_groups[] = {
	&pipower5_info_group,
	&pipower5_buzzer_group,
	&pipower5_test_group,
	&pipower5_state_group,
	NULL,
};

/*
 * pipower5_power
 */
// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * PiPower5 UPower Driver
 *
 * This file implements the UPower integration for the PiPower5 driver,
 * providing battery and power supply information to the UPower system.
 *
 * Copyright (c) 2026 SunFounder <service@sunfounder.com>
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 */

struct pipower5_power {
	struct power_supply_desc desc;
	struct pipower5_device *pi_dev;
};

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
	struct pipower5_power *pwr = power_supply_get_drvdata(psy);
	struct pipower5_device *pi_dev = pwr->pi_dev;

	mutex_lock(&pi_dev->lock);
	switch (psp) {
	case POWER_SUPPLY_PROP_PRESENT:
		val->intval = 1;
		break;

	case POWER_SUPPLY_PROP_ONLINE:
		/* Always report as online so desktop UIs show the battery */
		val->intval = 1;
		break;

	case POWER_SUPPLY_PROP_STATUS:
		if (pi_dev->is_input_plugged_in && pi_dev->battery_percentage >= 98)
			val->intval = POWER_SUPPLY_STATUS_FULL;
		else if (pi_dev->is_charging)
			val->intval = POWER_SUPPLY_STATUS_CHARGING;
		else if (pi_dev->is_input_plugged_in)
			val->intval = POWER_SUPPLY_STATUS_NOT_CHARGING;
		else
			val->intval = POWER_SUPPLY_STATUS_DISCHARGING;
		break;

	case POWER_SUPPLY_PROP_CAPACITY:
		val->intval = pi_dev->battery_percentage;
		break;

	case POWER_SUPPLY_PROP_VOLTAGE_NOW:
		val->intval = pi_dev->battery_voltage * 1000;
		break;
	case POWER_SUPPLY_PROP_CURRENT_NOW:
		val->intval = (s16)pi_dev->battery_current * 1000;
		break;
	case POWER_SUPPLY_PROP_POWER_NOW: {
		int cur = (s16)pi_dev->battery_current;

		if (cur < 0)
			cur = -cur;
		val->intval = (int)pi_dev->battery_voltage * cur;
		break;
	}
	case POWER_SUPPLY_PROP_VOLTAGE_MAX:
	case POWER_SUPPLY_PROP_VOLTAGE_MAX_DESIGN:
		val->intval = PIPOWER5_BATTERY_MAX_VOLTAGE * 1000; // mV to uV
		break;
	case POWER_SUPPLY_PROP_VOLTAGE_MIN:
	case POWER_SUPPLY_PROP_VOLTAGE_MIN_DESIGN:
		val->intval = PIPOWER5_BATTERY_MIN_VOLTAGE * 1000; // mV to uV
		break;
	case POWER_SUPPLY_PROP_CHARGE_FULL:
	case POWER_SUPPLY_PROP_CHARGE_FULL_DESIGN:
		val->intval = pi_dev->design_capacity_mah * 1000; // mAh to uAh
		break;
	case POWER_SUPPLY_PROP_CHARGE_NOW:
		val->intval = pi_dev->design_capacity_mah *
			      pi_dev->battery_percentage * 10;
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
	case POWER_SUPPLY_PROP_CAPACITY_LEVEL:
		if (pi_dev->battery_percentage >= 90)
			val->intval = POWER_SUPPLY_CAPACITY_LEVEL_FULL;
		else if (pi_dev->battery_percentage >= 70)
			val->intval = POWER_SUPPLY_CAPACITY_LEVEL_HIGH;
		else if (pi_dev->battery_percentage >= 30)
			val->intval = POWER_SUPPLY_CAPACITY_LEVEL_NORMAL;
		else if (pi_dev->battery_percentage >= 10)
			val->intval = POWER_SUPPLY_CAPACITY_LEVEL_LOW;
		else
			val->intval = POWER_SUPPLY_CAPACITY_LEVEL_CRITICAL;
		break;
	default:
		mutex_unlock(&pi_dev->lock);
		return -EINVAL;
	}
	mutex_unlock(&pi_dev->lock);

	return 0;
}

static int pipower5_power_set_property(struct power_supply *psy,
					enum power_supply_property psp,
					const union power_supply_propval *val)
{
	struct pipower5_power *pwr = power_supply_get_drvdata(psy);
	struct pipower5_device *pi_dev = pwr->pi_dev;
	unsigned long mah;
	int ret;

	if (psp != POWER_SUPPLY_PROP_CHARGE_FULL_DESIGN)
		return -EOPNOTSUPP;
	if (val->intval < 0 || val->intval % 1000)
		return -EINVAL;
	mah = val->intval / 1000;
	if (mah < PIPOWER5_BATTERY_CAPACITY_MIN_MAH ||
	    mah > PIPOWER5_BATTERY_CAPACITY_MAX_MAH)
		return -EINVAL;
	mutex_lock(&pi_dev->lock);
	pi_dev->design_capacity_mah = mah;
	i2c_smbus_write_byte_data(pi_dev->client, REG_WRITE_BATTERY_CAPACITY_L,
				  mah & 0xff);
	i2c_smbus_write_byte_data(pi_dev->client, REG_WRITE_BATTERY_CAPACITY_H,
				  (mah >> 8) & 0xff);
	ret = 0;
	mutex_unlock(&pi_dev->lock);
	return ret;
}

static int pipower5_power_prop_is_writeable(struct power_supply *psy,
					    enum power_supply_property psp)
{
	return psp == POWER_SUPPLY_PROP_CHARGE_FULL_DESIGN ? 1 : 0;
}

int pipower5_create_upower(struct pipower5_device *pi_dev)
{
	struct pipower5_power *pwr;
	struct power_supply_config cfg = {};
	int ret;

	pwr = devm_kzalloc(&pi_dev->client->dev, sizeof(*pwr), GFP_KERNEL);
	if (!pwr) {
		return -ENOMEM;
	}

	pwr->desc.name = "pipower5";
	pwr->desc.type = POWER_SUPPLY_TYPE_BATTERY;
	pwr->desc.properties = pipower5_power_props;
	pwr->desc.num_properties = ARRAY_SIZE(pipower5_power_props);
	pwr->desc.get_property = pipower5_power_get_property;
	pwr->desc.set_property = pipower5_power_set_property;
	pwr->desc.property_is_writeable = pipower5_power_prop_is_writeable;
	pwr->pi_dev = pi_dev;

	cfg.drv_data = pwr;

	pi_dev->power_supply =
		power_supply_register(&pi_dev->client->dev, &pwr->desc, &cfg);
	if (IS_ERR(pi_dev->power_supply)) {
		ret = PTR_ERR(pi_dev->power_supply);
		dev_err(&pi_dev->client->dev,
			"Failed to register power supply: %d\n", ret);
		return ret;
	}

	return 0;
}

void pipower5_remove_upower(struct pipower5_device *pi_dev)
{
	if (pi_dev->power_supply) {
		power_supply_unregister(pi_dev->power_supply);
		pi_dev->power_supply = NULL;
	}
}

/*
 * pipower5_button
 */
// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * PiPower5 Button Driver
 *
 * This file implements the input device for the power button
 * for the PiPower5 driver.
 *
 * Copyright (c) 2026 SunFounder <service@sunfounder.com>
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 */

int pipower5_button_init(struct pipower5_device *pi_dev)
{
	struct device *dev = &pi_dev->client->dev;
	int ret;

	dev_info(dev, "Initializing input device for power button\n");
	pi_dev->input_dev = input_allocate_device();
	if (!pi_dev->input_dev) {
		dev_err(dev, "Failed to allocate input device\n");
		return -ENOMEM;
	}

	pi_dev->input_dev->name = "SunFounder PiPower5 Power Button";
	pi_dev->input_dev->phys = "pipower5/input0";
	pi_dev->input_dev->dev.parent = dev;
	pi_dev->input_dev->id.bustype = BUS_I2C;
	pi_dev->input_dev->id.vendor = 0x0000;
	pi_dev->input_dev->id.product = 0x0000;
	pi_dev->input_dev->id.version = 0x0001;

	input_set_capability(pi_dev->input_dev, EV_KEY, KEY_POWER);
	input_set_capability(pi_dev->input_dev, EV_MSC, MSC_SCAN);

	dev_info(dev, "Registering input device\n");
	ret = input_register_device(pi_dev->input_dev);
	if (ret) {
		dev_err(dev, "Failed to register input device: %d\n", ret);
		input_free_device(pi_dev->input_dev);
		pi_dev->input_dev = NULL;
		return ret;
	}
	dev_info(dev, "Input device registered successfully\n");

	/* Initialize last power button state */
	pi_dev->last_power_button_state = pi_dev->power_button_state;

	return 0;
}

void pipower5_button_cleanup(struct pipower5_device *pi_dev)
{
	if (pi_dev->input_dev) {
		input_unregister_device(pi_dev->input_dev);
		pi_dev->input_dev = NULL;
	}
}

void pipower5_button_check(struct pipower5_device *pi_dev)
{
	/* Button state register (154) values from MCU:
     * 0=RELEASED, 1=CLICK, 2=DOUBLE_CLICK,
     * 3=LONG_PRESS_2S, 4=LONG_PRESS_2S_RELEASED,
     * 5=LONG_PRESS_5S, 6=LONG_PRESS_5S_RELEASED
     *
     * Shutdown is handled by the MCU via shutdown_request register (20).
     * We only log button events here; do NOT send KEY_POWER to avoid
     * systemd-logind triggering immediate shutdown. */

	if (pi_dev->power_button_state != pi_dev->last_power_button_state &&
	    pi_dev->power_button_state != 0) {
		switch (pi_dev->power_button_state) {
		case 1:
			pipower5_log_event(pi_dev, "BUTTON click");
			break;
		case 2:
			pipower5_log_event(pi_dev, "BUTTON double_click");
			break;
		case 3:
			pipower5_log_event(pi_dev, "BUTTON long_press_2s");
			break;
		case 5:
			pipower5_log_event(pi_dev, "BUTTON long_press_5s");
			break;
		}

		pi_dev->last_power_button_state = pi_dev->power_button_state;

		/* Standard input event for userspace. The MCU already decodes the
		 * gesture, so expose its state as MSC_SCAN and emit a KEY_POWER tap.
		 * pm_auto uses the scan code to keep the existing OLED actions. */
		if (pi_dev->input_dev) {
			input_event(pi_dev->input_dev, EV_MSC, MSC_SCAN,
				    pi_dev->power_button_state);
			input_report_key(pi_dev->input_dev, KEY_POWER, 1);
			input_sync(pi_dev->input_dev);
			input_report_key(pi_dev->input_dev, KEY_POWER, 0);
			input_sync(pi_dev->input_dev);
		}
	}
}

/*
 * pipower5_shutdown
 */
// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * PiPower5 Shutdown & Event Logging
 *
 * Copyright (c) 2026 SunFounder <service@sunfounder.com>
 * GPL v2
 */

/* Record a timestamped event in the ring buffer */
void pipower5_log_event(struct pipower5_device *pi_dev, const char *fmt, ...)
{
	va_list args;
	unsigned long now = jiffies;
	int idx = pi_dev->event_head;

	va_start(args, fmt);
	vsnprintf(pi_dev->event_log[idx], PIPOWER5_EVENT_MSG_LEN, fmt, args);
	va_end(args);

	pi_dev->event_times[idx] = now;
	pi_dev->event_head = (idx + 1) % PIPOWER5_EVENT_LOG_SIZE;
	if (pi_dev->event_count < PIPOWER5_EVENT_LOG_SIZE)
		pi_dev->event_count++;

	/* Also print to kernel log */
	dev_info(&pi_dev->client->dev, "%s\n", pi_dev->event_log[idx]);
}

/*
 * Decide whether the MCU's shutdown request may be acted upon.
 *
 * The request is a single byte read over I2C once per second; a corrupted
 * transfer (e.g. -EREMOTEIO on a busy bus) can fabricate a non-zero value, and
 * acting on it cuts the power immediately.  Two guards are used:
 *
 *   1. only the three values the MCU is known to send are accepted at all, and
 *   2. the MCU has to report the same value shutdown_confirm polls in a row
 *      (default 3, i.e. roughly 2-3 seconds), so a single bad read is filtered.
 *
 * There is deliberately no cross-check against the cached battery readings:
 * the MCU knows better than our up-to-one-second-old copy, and refusing a
 * genuine low-battery/low-voltage request would risk over-discharge (or a hard
 * cut by the MCU itself) - worse than the problem being fixed here.
 */
bool pipower5_shutdown_request_confirmed(struct pipower5_device *pi_dev)
{
	unsigned int need = shutdown_confirm ? shutdown_confirm : 1;
	u8 req = pi_dev->shutdown_request;

	if (req == SHUTDOWN_REQUEST_NONE) {
		pi_dev->shutdown_candidate = SHUTDOWN_REQUEST_NONE;
		pi_dev->shutdown_confirm_count = 0;
		return false;
	}

	/* Unknown values can only come from a corrupted transfer */
	if (req != SHUTDOWN_REQUEST_LOW_BATTERY &&
	    req != SHUTDOWN_REQUEST_BUTTON &&
	    req != SHUTDOWN_REQUEST_LOW_VOLTAGE) {
		dev_warn(&pi_dev->client->dev,
			 "ignoring unknown shutdown request %u\n", req);
		pi_dev->shutdown_candidate = SHUTDOWN_REQUEST_NONE;
		pi_dev->shutdown_confirm_count = 0;
		return false;
	}

	if (req != pi_dev->shutdown_candidate) {
		pi_dev->shutdown_candidate = req;
		pi_dev->shutdown_confirm_count = 1;
	} else if (pi_dev->shutdown_confirm_count < need) {
		pi_dev->shutdown_confirm_count++;
	}

	if (pi_dev->shutdown_confirm_count < need) {
		dev_info(&pi_dev->client->dev,
			 "shutdown request %u not confirmed yet (%u/%u)\n", req,
			 pi_dev->shutdown_confirm_count, need);
		return false;
	}

	return true;
}

/*
 * True once a shutdown has been handed to user space. The poll work keeps
 * running until the power actually goes away, so without this guard every
 * poll would spawn /sbin/poweroff again.
 */
static bool shutdown_started;

void pipower5_handle_shutdown(struct pipower5_device *pi_dev)
{
	const char *reason;

	if (shutdown_started)
		return;

	switch (pi_dev->shutdown_request) {
	case SHUTDOWN_REQUEST_LOW_BATTERY:
		reason = "low_battery";
		break;
	case SHUTDOWN_REQUEST_BUTTON:
		reason = "button";
		break;
	case SHUTDOWN_REQUEST_LOW_VOLTAGE:
		reason = "low_voltage";
		break;
	default:
		return;
	}

	{
		char *envp[] = { NULL, NULL };
		char event_buf[64];

		snprintf(event_buf, sizeof(event_buf), "PIPOWER5_EVENT=%s",
			 reason);
		envp[0] = event_buf;

		pipower5_log_event(
			pi_dev,
			"SHUTDOWN reason=%s req=%u bat=%d%% batV=%dmV inV=%dmV outV=%dmV plugged=%d src=%d",
			reason, pi_dev->shutdown_request,
			pi_dev->battery_percentage, pi_dev->battery_voltage,
			pi_dev->input_voltage, pi_dev->output_voltage,
			pi_dev->is_input_plugged_in, pi_dev->power_source);

		kobject_uevent_env(&pi_dev->pipower5_dev->kobj, KOBJ_OFFLINE,
				   envp);
	}

	/*
   * The MCU asks for this shutdown while the Pi is running, so run the normal
   * poweroff path instead of cutting the power here: services get their
   * ExecStop, journald closes the journal and the filesystems are unmounted.
   * force=true keeps the old behaviour when user space cannot be reached, the
   * kernel cuts the power itself in that case.
   */
	shutdown_started = true;
	orderly_poweroff(true);
}
