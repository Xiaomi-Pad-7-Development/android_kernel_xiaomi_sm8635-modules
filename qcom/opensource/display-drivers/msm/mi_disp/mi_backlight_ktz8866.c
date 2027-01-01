/*
 * KTZ Semiconductor KTZ8866 LED Driver
 *
 * Copyright (C) 2013 Ideas on board SPRL
 *
 * Contact: Zhang Teng <zhangteng3@xiaomi.com>
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License version 2 as
 * published by the Free Software Foundation.
 */
#define pr_fmt(fmt)	"ktz8866:[%s:%d] " fmt, __func__, __LINE__

#include <linux/backlight.h>
#include <linux/delay.h>
#include <linux/err.h>
#include <linux/fb.h>
#include <linux/gpio.h>
#include <linux/of.h>
#include <linux/of_gpio.h>
#include <linux/i2c.h>
#include <linux/slab.h>
#include <linux/regmap.h>
#include "mi_backlight_ktz8866.h"

#define u8	unsigned int
static struct list_head ktz8866_dev_list;
static struct mutex ktz8866_dev_list_mutex;
#define NORMAL_MAX_DVB 1535

static const struct regmap_config ktz8866_i2c_regmap_config = {
	.reg_bits = 8,
	.val_bits = 8,
};

static int ktz8866_write(struct ktz8866_led *ktz, u8 reg, u8 data)
{
	int ret;

	if(NULL != ktz) {
		ret = regmap_write(ktz->regmap, reg, data);
		if(ret < 0)
			pr_err("ktz  write failed to access registers \n");
	} else {
		pr_err("write missing ktz8866 \n ");
		ret = -EINVAL;
	}

	return ret;
}

static int ktz8866_read(struct ktz8866_led *ktz, u8 reg, u8 *data)
{
	int ret;

	if(NULL != ktz) {
		ret = regmap_read(ktz->regmap, reg, data);
		if(ret < 0)
			pr_err("ktz  read failed to access registers \n");
	} else {
		pr_err("read missing ktz8866 \n ");
		ret = -EINVAL;
	}

	return ret;
}

static int ktz_update_status(struct ktz8866_led *ktz, unsigned int brightness)
{
	int ret = 0;
	u8 v[2];

	if (!ktz->ktz8866_status && brightness > 0) {
		ktz8866_write(ktz, KTZ8866_DISP_BL_ENABLE, 0x7f);
		ktz->ktz8866_status = 1;
		//pr_info("ktz8866 backlight enable,dimming close");
	} else if (brightness == 0) {
		ktz8866_write(ktz, KTZ8866_DISP_BL_ENABLE, 0x3f);
		ktz->ktz8866_status = 0;
		//usleep_range((10 * 1000),(10 * 1000) + 10);
		//pr_info( "ktz8866 backlight disable,dimming close");
	}

	v[0] = (brightness >> 3) & 0xff;
	v[1] = brightness & 0x7;

	ktz8866_write(ktz,KTZ8866_DISP_BB_LSB, v[1]);
	ktz8866_write(ktz,KTZ8866_DISP_BB_MSB, v[0]);
	ktz->level = brightness;

	return ret;
}

static int ktz_get_brightness(struct ktz8866_led *ktz, u8 reg, u8 *data)
{
	return ktz8866_read(ktz, reg, data);
}

static const struct ktz_ops ops = {
	.update_status	= ktz_update_status,
	.get_brightness	= ktz_get_brightness,
};

/*
 * O82 uses two controllers. Preload both brightness codes while dark, then
 * enable the sinks together. The high nibble selects a 2^(n-1) ms ramp.
 * Keep the off timing, brightness map and current settings from firmware.
 */
#define O82_MODE_MASK		(BIT(0) | BIT(2) | BIT(3))
#define O82_RAMP_ON_MASK	GENMASK(7, 4)
#define O82_RAMP_ON_128MS	(8 << 4)
#define O82_LINEAR_RAMP		BIT(1)

static int ktz8866_verify(struct regmap *map, unsigned int reg, unsigned int expected)
{
	unsigned int value;
	int ret;

	ret = regmap_read(map, reg, &value);
	if (ret)
		return ret;
	return value == expected ? 0 : -EIO;
}

/* Return one to keep the normal path for non-wake updates or boot handoff. */
static int ktz8866_wake_pair(unsigned int brightness)
{
	struct ktz8866_led *ktz, *pair[2];
	unsigned int timing[2], cfg[2], enable, lsb[2], msb[2];
	int count = 0, i, ret, err = 0;

	list_for_each_entry(ktz, &ktz8866_dev_list, entry) {
		if (ktz->ktz8866_status || count == ARRAY_SIZE(pair))
			return 1;
		pair[count++] = ktz;
	}
	if (count != ARRAY_SIZE(pair))
		return 1;

	for (i = 0; i < count; i++) {
		ktz = pair[i];
		ret = regmap_read(ktz->regmap, KTZ8866_DISP_BL_ENABLE, &enable);
		if (ret)
			return ret;
		/* Leave an already lit boot display on its normal path. */
		if (enable & BIT(7))
			return -EBUSY;
		if (enable != 0x3f)
			return 1;
		ret = regmap_read(ktz->regmap, KTZ8866_DISP_BC1, &cfg[i]);
		if (ret)
			return ret;
		ret = regmap_read(ktz->regmap, KTZ8866_DISP_DIMMING, &timing[i]);
		if (ret)
			return ret;
		ret = regmap_read(ktz->regmap, KTZ8866_DISP_BB_LSB, &lsb[i]);
		if (ret)
			return ret;
		ret = regmap_read(ktz->regmap, KTZ8866_DISP_BB_MSB, &msb[i]);
		if (ret)
			return ret;
	}
	if ((cfg[0] ^ cfg[1]) & O82_MODE_MASK)
		return 1;

	for (i = 0; i < count; i++) {
		struct regmap *map = pair[i]->regmap;

		ret = regmap_update_bits(map, KTZ8866_DISP_BC1, O82_LINEAR_RAMP,
					 O82_LINEAR_RAMP);
		if (ret)
			goto restore;
		ret = regmap_update_bits(map, KTZ8866_DISP_DIMMING, O82_RAMP_ON_MASK,
					 O82_RAMP_ON_128MS);
		if (ret)
			goto restore;
		ret = regmap_update_bits(map, KTZ8866_DISP_BB_LSB, 7, brightness);
		if (ret)
			goto restore;
		ret = regmap_write(map, KTZ8866_DISP_BB_MSB, brightness >> 3);
		if (ret)
			goto restore;
		ret = ktz8866_verify(map, KTZ8866_DISP_BC1, cfg[i] | O82_LINEAR_RAMP);
		if (ret)
			goto restore;
		ret = ktz8866_verify(map, KTZ8866_DISP_DIMMING,
				     (timing[i] & ~O82_RAMP_ON_MASK) | O82_RAMP_ON_128MS);
		if (ret)
			goto restore;
		ret = ktz8866_verify(map, KTZ8866_DISP_BB_LSB, (lsb[i] & ~7) | (brightness & 7));
		if (ret)
			goto restore;
		ret = ktz8866_verify(map, KTZ8866_DISP_BB_MSB, brightness >> 3);
		if (ret)
			goto restore;
	}

	for (i = 0; i < count; i++) {
		ret = regmap_update_bits(pair[i]->regmap, KTZ8866_DISP_BL_ENABLE,
					 KTZ8866_backlight_EN_MASK, KTZ8866_backlight_EN_MASK);
		if (ret)
			goto restore;
	}
	for (i = 0; i < count; i++) {
		ret = ktz8866_verify(pair[i]->regmap, KTZ8866_DISP_BL_ENABLE,
				     enable | KTZ8866_backlight_EN_MASK);
		if (ret)
			goto restore;
	}
	for (i = 0; i < count; i++) {
		pair[i]->ktz8866_status = true;
		pair[i]->level = brightness;
	}
	return 0;

restore:
	/* A failed transfer may still have reached either chip. */
	for (i = 0; i < count; i++)
		err |= regmap_update_bits(pair[i]->regmap, KTZ8866_DISP_BL_ENABLE,
				   KTZ8866_backlight_EN_MASK, 0);
	for (i = 0; i < count; i++) {
		struct regmap *map = pair[i]->regmap;

		err |= regmap_write(map, KTZ8866_DISP_BB_LSB, lsb[i]);
		err |= regmap_write(map, KTZ8866_DISP_BB_MSB, msb[i]);
		err |= regmap_write(map, KTZ8866_DISP_DIMMING, timing[i]);
		err |= regmap_write(map, KTZ8866_DISP_BC1, cfg[i]);
	}
	if (err)
		pr_err("failed to restore the backlight pair after wake error %d\n", ret);
	return ret;
}

int ktz8866_backlight_update_status(unsigned int level, bool o82)
{
	int ret = 0;
	struct ktz8866_led *ktz;
	int exponential_bl = level;
	int brightness = 0;

	if(exponential_bl <= BL_LEVEL_MAX) {
		exponential_bl = (exponential_bl * NORMAL_MAX_DVB) / 2047;
	}
	else if(exponential_bl <=BL_LEVEL_MAX_HBM) {
		exponential_bl = ((exponential_bl - 2048) * (2047-NORMAL_MAX_DVB)) / 2047 +NORMAL_MAX_DVB;
	}
	else {
		pr_info("ktz8866 backlight out of 4095 too large!!!\n");
		return -EINVAL;
	}

	brightness = mi_bl_level_remap[exponential_bl];

	if (brightness < 0 || brightness > BL_LEVEL_MAX)
		return ret;

	pr_info("ktz8866 backlight 0x%02x ,exponential brightness %d \n", brightness, exponential_bl);

	mutex_lock(&ktz8866_dev_list_mutex);
	if (o82 && brightness) {
		ret = ktz8866_wake_pair(brightness);
		if (ret <= 0)
			goto out;
		ret = 0;
	}
	list_for_each_entry(ktz, &ktz8866_dev_list, entry) {
		ret = ktz->ops->update_status(ktz, brightness);
		//ret = ktz->ops->get_brightness(ktz, KTZ8866_DISP_BB_MSB, &read);
	}
out:
	mutex_unlock(&ktz8866_dev_list_mutex);
	return ret;
}

static int ktz8866_probe(struct i2c_client *i2c,
			  const struct i2c_device_id *id)
{
	struct ktz8866_led *pdata;
	int ret = 0;

	if (!i2c_check_functionality(i2c->adapter,
				     I2C_FUNC_SMBUS_BYTE_DATA)) {
		dev_err(&i2c->dev, "ktz8866 I2C adapter doesn't support I2C_FUNC_SMBUS_BYTE\n");
		return -EIO;
	}
	pdata = devm_kzalloc(&i2c->dev,
			     sizeof(struct ktz8866_led), GFP_KERNEL);
	if (!pdata){
		pr_err("failed: out of memory \n");
		return -ENOMEM;
	}
	pdata->regmap = devm_regmap_init_i2c(i2c, &ktz8866_i2c_regmap_config);
	if (IS_ERR(pdata->regmap))
		return PTR_ERR(pdata->regmap);
	pdata->ops = &ops;
	i2c_set_clientdata(i2c, pdata);
	mutex_lock(&ktz8866_dev_list_mutex);
	list_add(&pdata->entry, &ktz8866_dev_list);
	mutex_unlock(&ktz8866_dev_list_mutex);
	dev_info(&i2c->dev, "probe sucess end\n");

	return ret;
}

static void ktz8866_remove(struct i2c_client *i2c)
{
	struct ktz8866_led *ktz = i2c_get_clientdata(i2c);

	mutex_lock(&ktz8866_dev_list_mutex);
	list_del(&ktz->entry);
	mutex_unlock(&ktz8866_dev_list_mutex);
}

static struct of_device_id ktz8866_match_table[] = {
	{ .compatible = "ktz,ktz8866",},
	{ },
};

static struct i2c_driver ktz8866_driver = {
	.driver = {
		.name = "ktz8866",
		.of_match_table = ktz8866_match_table,
	},
	.probe = ktz8866_probe,
	.remove = ktz8866_remove,
};

int mi_backlight_ktz8866_init(void)
{
	INIT_LIST_HEAD(&ktz8866_dev_list);
	mutex_init(&ktz8866_dev_list_mutex);

	return i2c_add_driver(&ktz8866_driver);
}
