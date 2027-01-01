// SPDX-License-Identifier: GPL-2.0
// Copyright (c) 2018-2023 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
/*
 * max96717.c - max96717 GMSL Serializer driver
 */

#include <linux/version.h>

#include <media/camera_common.h>
#include <linux/module.h>
#include <linux/of.h>
#include <media/max96717.h>

/* register specifics */
#define MAX96717_REG1_ADDR 0x1
#define MAX96717_REG2_ADDR 0x2
#define MAX96717_CTRL0_ADDR 0x10
#define MAX96717_TX1_ADDR 0x29
#define MAX96717_RLMSCE_ADDR 0x14CE
#define MAX96717_ENMINUS_FORCE_ON (BIT(4) | BIT(3))
#define MAX96717_EXT11_ADDR 0x383
#define MAX96717_FRONTTOP_10_ADDR 0x312
#define MAX96717_VIDEO_TX0_ADDR 0x110
#define MAX96717_VIDEO_TX1_ADDR 0x111
#define MAX96717_VIDEO_TX0_TUN 0xED
#define MAX96717_MIPI_RX0_ADDR 0x330
#define MAX96717_MIPI_RX1_ADDR 0x331
#define MAX96717_MIPI_RX2_ADDR 0x332
#define MAX96717_MIPI_RX3_ADDR 0x333
#define MAX96717_MIPI_RX8_ADDR 0x338

/* MIPI_RX0 (0x330): bit3 = mipi_rx_reset (not self-clearing), bit6 = non-cont-clk.
 * Pulsing reset re-arms the serializer MIPI RX PHY; both values keep bit6 as-is. */
#define MAX96717_MIPI_RX0_RESET 0x48
#define MAX96717_MIPI_RX0_NORMAL 0x40

/* MFPn GPIO_A; GPIO_B and GPIO_C follow it. */
#define MAX96717_GPIO_A_ADDR(mfp)	(0x02BE + 3 * (mfp))
#define MAX96717_NUM_MFP		11
/* MFP6 returns the camera strobe while external sync is on. */
#define MAX96717_STROBE_MFP		6

#define MAX96717_I2C1_ADDR 0x41
#define MAX96717_I2C4_ADDR 0x44
#define MAX96717_I2C5_ADDR 0x45
#define MAX96717_I2C_MST_BT_MASK 0x70
#define MAX96717_I2C_FAST_PLUS_MST_BT (7 << 4)

/* Sync receiver: RX on GMSL GPIO ID 0x17 (23), pin output enabled */
#define MAX96717_SYNC_RX_A 0x24
#define MAX96717_SYNC_RX_B 0x60
#define MAX96717_SYNC_RX_C 0x57
/* Released MFPn, its power-on state: high-Z with a 1 MOhm (RES_CFG, bit 7)
 * pull-down, TX/RX IDs back to n */
#define MAX96717_MFP_OFF_A		(MAX96717_GPIO_A_HIGH_Z | 0x80)
#define MAX96717_MFP_OFF_B(mfp)		(0xA0 | (mfp))
#define MAX96717_MFP_OFF_C(mfp)		(mfp)

#define MAX96717_GPIO7_A_ADDR		0x02D3	/* MFP7 / pass-through SDA1 */
#define MAX96717_GPIO7_B_ADDR		0x02D4
#define MAX96717_GPIO8_A_ADDR		0x02D6	/* MFP8 / pass-through SCL1 */
#define MAX96717_GPIO8_B_ADDR		0x02D7
#define MAX96717_GPIO6_A_ADDR		0x02D0
#define MAX96717_GPIO6_B_ADDR		0x02D1
#define MAX96717_GPIO6_C_ADDR		0x02D2
/* GPIO_A: GPIO_OUT_DIS=1 (high-Z), GPIO_TX_EN=0, GPIO_RX_EN=0 */
#define MAX96717_GPIO_A_HIGH_Z		0x01
/* GPIO_B: PULL_UPDN_SEL=None, TX_ID=0 */
#define MAX96717_GPIO_B_NO_PULL		0x00

#define MAX96717_MAX_VC 16

struct max96717_client_ctx {
	struct gmsl_link_ctx *g_ctx;
	bool st_done;
};

struct max96717 {
	struct i2c_client *i2c_client;
	struct regmap *regmap;
	struct max96717_client_ctx g_client;
	struct mutex lock;
	bool pixel_mode;
	bool i2c_fast_plus;
	u8 i2c_saved_mst_bt;
	/* bit[ser_vc_id] set while that pipe is streaming (set in set_pipe,
	 * cleared in stream_stop). When it drops to 0 the MIPI RX is re-armed. */
	u16 active_vc_mask;
	/* Last-stream MIPI RX re-arm failed; complete it before arming any VC. */
	bool rx_rearm_pending;
	/* bit n: MFPn receives the external sync */
	u16 sync_mfps;
};

static int max96717_write_reg(struct device *dev, u16 addr, u8 val)
{
	struct max96717 *priv = dev_get_drvdata(dev);
	int err;

	err = regmap_write(priv->regmap, addr, val);
	if (err)
		dev_err(dev, "%s:i2c write failed, 0x%x = %x: %d\n",
			__func__, addr, val, err);

	/* delay before next i2c command as required for SERDES link */
	usleep_range(100, 110);

	return err;
}

/* Retain the original timing for teardown and failed-enable rollback. */
int max96717_set_i2c_fast_plus_mode(struct device *dev, bool enable)
{
	struct max96717 *priv;
	unsigned int value;
	int err = 0;

	if (!dev)
		return -EINVAL;

	priv = dev_get_drvdata(dev);
	if (!priv || !priv->regmap)
		return -ENODEV;

	mutex_lock(&priv->lock);
	if (enable || priv->i2c_fast_plus) {
		err = regmap_read(priv->regmap, MAX96717_I2C1_ADDR, &value);
		if (!err) {
			if (enable && !priv->i2c_fast_plus) {
				priv->i2c_saved_mst_bt = value & MAX96717_I2C_MST_BT_MASK;
				priv->i2c_fast_plus = true;
			}
			value = (value & ~MAX96717_I2C_MST_BT_MASK) |
				(enable ? MAX96717_I2C_FAST_PLUS_MST_BT :
				 priv->i2c_saved_mst_bt);
			err = max96717_write_reg(dev, MAX96717_I2C1_ADDR, value);
			if (!err && !enable)
				priv->i2c_fast_plus = false;
		}
	}
	mutex_unlock(&priv->lock);
	return err;
}
EXPORT_SYMBOL(max96717_set_i2c_fast_plus_mode);

int max96717_setup_control(struct device *dev)
{
	struct max96717 *priv = dev_get_drvdata(dev);
	int err = 0;
	struct gmsl_link_ctx *g_ctx;

	mutex_lock(&priv->lock);

	if (!priv->g_client.g_ctx) {
		dev_err(dev, "%s: no sensor dev client found\n", __func__);
		err = -EINVAL;
		goto error;
	}

	g_ctx = priv->g_client.g_ctx;

	if (!priv->pixel_mode) {
		err = max96717_write_reg(dev, MAX96717_REG1_ADDR, 0x08);
		if (err)
			goto error;
		err = regmap_update_bits(priv->regmap, MAX96717_RLMSCE_ADDR,
					MAX96717_ENMINUS_FORCE_ON,
					MAX96717_ENMINUS_FORCE_ON);
		if (err)
			goto error;
		err = max96717_write_reg(dev, MAX96717_CTRL0_ADDR,
			g_ctx->serdes_csi_link == GMSL_SERDES_CSI_LINK_A ?
			0x21 : 0x22);
		if (err)
			goto error;
		msleep(100);
	}

	err = max96717_write_reg(dev, MAX96717_I2C4_ADDR, (g_ctx->sdev_reg << 1));
	if (err)
		goto error;
	err = max96717_write_reg(dev, MAX96717_I2C5_ADDR, (g_ctx->sdev_def << 1));
	if (err)
		goto error;

	g_ctx->serdev_found = true;

error:
	mutex_unlock(&priv->lock);
	return err;
}
EXPORT_SYMBOL(max96717_setup_control);

int max96717_check_control(struct device *dev)
{
	struct max96717 *priv = dev_get_drvdata(dev);
	struct gmsl_link_ctx *g_ctx;
	unsigned int i2c4, i2c5;
	int err;

	mutex_lock(&priv->lock);
	g_ctx = priv->g_client.g_ctx;
	if (!g_ctx) {
		err = -EINVAL;
		goto out;
	}

	err = regmap_read(priv->regmap, MAX96717_I2C4_ADDR, &i2c4);
	if (!err)
		err = regmap_read(priv->regmap, MAX96717_I2C5_ADDR, &i2c5);
	/* A serializer power-cycle restarts it with a zero translation. */
	if (!err && (i2c4 != (u8)(g_ctx->sdev_reg << 1) ||
		     i2c5 != (u8)(g_ctx->sdev_def << 1)))
		err = -ENOLINK;
out:
	mutex_unlock(&priv->lock);
	return err;
}
EXPORT_SYMBOL(max96717_check_control);

static int max96717_write_acc(struct device *dev, struct regmap *regmap,
			     u16 addr, u8 val, int *err)
{
	unsigned int readback = 0;

	if (*err)
		return *err;
	*err = max96717_write_reg(dev, addr, val);
	if (!*err)
		regmap_read(regmap, addr, &readback);
	dev_dbg(dev, "%s: reg 0x%04x written 0x%02x readback 0x%02x\n",
		__func__, addr, val, readback);
	return *err;
}

static void max96717_write_mfp(struct device *dev, struct regmap *regmap,
			       unsigned int mfp, u8 a, u8 b, u8 c, int *err)
{
	u16 addr = MAX96717_GPIO_A_ADDR(mfp);

	max96717_write_acc(dev, regmap, addr, a, err);
	max96717_write_acc(dev, regmap, addr + 1, b, err);
	max96717_write_acc(dev, regmap, addr + 2, c, err);
}

int max96717_set_sync_mfps(struct device *dev, int mfp_a, int mfp_b)
{
	struct max96717 *priv = dev ? dev_get_drvdata(dev) : NULL;
	int mfps[] = { mfp_a, mfp_b };
	u16 mask = 0;
	unsigned int i;

	if (!priv)
		return -EINVAL;

	for (i = 0; i < ARRAY_SIZE(mfps); i++) {
		if (mfps[i] == -1)
			continue;
		if (mfps[i] < 0 || mfps[i] >= MAX96717_NUM_MFP || mfps[i] == MAX96717_STROBE_MFP)
			return -EINVAL;
		mask |= BIT(mfps[i]);
	}

	mutex_lock(&priv->lock);
	priv->sync_mfps = mask;
	mutex_unlock(&priv->lock);

	return 0;
}
EXPORT_SYMBOL(max96717_set_sync_mfps);

int max96717_enable_gpio_tunneling(struct device *dev)
{
	struct max96717 *priv = dev_get_drvdata(dev);
	unsigned int mfp;
	int err = 0;

	mutex_lock(&priv->lock);

	for (mfp = 0; mfp < MAX96717_NUM_MFP; mfp++)
		if (priv->sync_mfps & BIT(mfp))
			max96717_write_mfp(dev, priv->regmap, mfp, MAX96717_SYNC_RX_A,
					   MAX96717_SYNC_RX_B, MAX96717_SYNC_RX_C, &err);
	/* GPIO6 returns the camera H_STROBE_OUT_1V8 signal on TX channel 31. */
	max96717_write_acc(dev, priv->regmap, MAX96717_GPIO6_A_ADDR, 0x27, &err);
	max96717_write_acc(dev, priv->regmap, MAX96717_GPIO6_B_ADDR, 0x1F, &err);
	max96717_write_acc(dev, priv->regmap, MAX96717_GPIO6_C_ADDR, 0x00, &err);

	mutex_unlock(&priv->lock);

	return err;
}
EXPORT_SYMBOL(max96717_enable_gpio_tunneling);

int max96717_disable_gpio_tunneling(struct device *dev)
{
	struct max96717 *priv = dev_get_drvdata(dev);
	unsigned int mfp;
	int err = 0;

	mutex_lock(&priv->lock);

	/* Released sync pins go back to power-on, so none drives the camera. */
	for (mfp = 0; mfp < MAX96717_NUM_MFP; mfp++)
		if (priv->sync_mfps & BIT(mfp))
			max96717_write_mfp(dev, priv->regmap, mfp, MAX96717_MFP_OFF_A,
					   MAX96717_MFP_OFF_B(mfp), MAX96717_MFP_OFF_C(mfp), &err);
	max96717_write_acc(dev, priv->regmap, MAX96717_GPIO6_A_ADDR, 0x99, &err);
	max96717_write_acc(dev, priv->regmap, MAX96717_GPIO6_B_ADDR, 0xA6, &err);
	max96717_write_acc(dev, priv->regmap, MAX96717_GPIO6_C_ADDR, 0x46, &err);

	mutex_unlock(&priv->lock);

	return err;
}
EXPORT_SYMBOL(max96717_disable_gpio_tunneling);

int max96717_reset_control(struct device *dev)
{
	struct max96717 *priv = dev_get_drvdata(dev);
	int err = 0;

	mutex_lock(&priv->lock);
	if (!priv->g_client.g_ctx) {
		dev_err(dev, "%s: no sdev client found\n", __func__);
		err = -EINVAL;
		goto error;
	}

	priv->g_client.st_done = false;

error:
	mutex_unlock(&priv->lock);
	return err;
}
EXPORT_SYMBOL(max96717_reset_control);

int max96717_sdev_pair(struct device *dev, struct gmsl_link_ctx *g_ctx)
{
	struct max96717 *priv;
	int err = 0;

	if (!dev || !g_ctx || !g_ctx->s_dev) {
		dev_err(dev, "%s: invalid input params\n", __func__);
		return -EINVAL;
	}

	priv = dev_get_drvdata(dev);
	mutex_lock(&priv->lock);
	if (priv->g_client.g_ctx) {
		dev_err(dev, "%s: device already paired\n", __func__);
		err = -EINVAL;
		goto error;
	}

	priv->g_client.st_done = false;

	priv->g_client.g_ctx = g_ctx;

error:
	mutex_unlock(&priv->lock);
	return err;
}
EXPORT_SYMBOL(max96717_sdev_pair);

int max96717_sdev_unpair(struct device *dev, struct device *s_dev)
{
	struct max96717 *priv = NULL;
	int err = 0;

	if (!dev || !s_dev) {
		dev_err(dev, "%s: invalid input params\n", __func__);
		return -EINVAL;
	}

	priv = dev_get_drvdata(dev);

	mutex_lock(&priv->lock);

	if (!priv->g_client.g_ctx) {
		dev_err(dev, "%s: device is not paired\n", __func__);
		err = -EINVAL;
		goto error;
	}

	if (priv->g_client.g_ctx->s_dev != s_dev) {
		dev_err(dev, "%s: invalid device\n", __func__);
		err = -EINVAL;
		goto error;
	}

	priv->g_client.g_ctx = NULL;
	priv->g_client.st_done = false;

error:
	mutex_unlock(&priv->lock);
	return err;
}
EXPORT_SYMBOL(max96717_sdev_unpair);

static  struct regmap_config max96717_regmap_config = {
	.reg_bits = 16,
	.val_bits = 8,
	.cache_type = REGCACHE_NONE,
};

struct reg_pair {
	u16 addr;
	u8 val;
};

static int max96717_set_registers(struct device *dev, struct reg_pair *map,
				 u32 count)
{
	int err = 0;
	u32 j = 0;

	for (j = 0; j < count; j++) {
		err = max96717_write_reg(dev,
			map[j].addr, map[j].val);
		if (err != 0)
			break;
	}

	return err;
}

static int max96717_mipi_rx_reset_pulse(struct device *dev)
{
	struct max96717 *priv = dev_get_drvdata(dev);
	u8 reset = priv->pixel_mode ? MAX96717_MIPI_RX0_RESET : 0x08;
	u8 normal = priv->pixel_mode ? MAX96717_MIPI_RX0_NORMAL : 0x00;
	int err, release_err;

	err = max96717_write_reg(dev, MAX96717_MIPI_RX0_ADDR, reset);
	usleep_range(2000, 2100);
	/* Always deassert, even if the first transfer was not acknowledged. */
	release_err = max96717_write_reg(dev, MAX96717_MIPI_RX0_ADDR, normal);

	return err ? err : release_err;
}

int max96717_init_settings(struct device *dev)
{
	int err = 0;
	struct max96717 *priv = dev_get_drvdata(dev);

	/*
	 * Serializer (MAX96717 @ 0x40) bring-up, ported verbatim from the
	 * validated GMSL config XML (MAX96717 + MAX96712, 4-lane 700Mbps/lane,
	 * pixel mode). For now ALL serializer registers live here; they will be
	 * split between init_settings() and set_pipe() later. The XML repeats
	 * this exact sequence during its AIO re-bring-up phase, so it is listed
	 * once here.
	 */
	struct reg_pair ser_cfg_pre[] = {
		{MAX96717_REG2_ADDR, 0x03}, /* 0x2 - REG2: VID_TX_EN=0, INIT=1 */
		{MAX96717_CTRL0_ADDR, 0x21}, /* 0x10 - CTRL0: RESET_ONESHOT, GMSL2 link A */
	};
	struct reg_pair ser_cfg_mid[] = {
		{MAX96717_TX1_ADDR, 0x00}, /* 0x29 - FEC OFF */
		{MAX96717_EXT11_ADDR, 0x00}, /* 0x383 - Pixel mode */
		{MAX96717_VIDEO_TX0_ADDR, 0x60}, /* 0x110 - VIDEO_TX0 AUTO_BPP=0 ENC_MODE=10 */
		{MAX96717_VIDEO_TX1_ADDR, 0x10}, /* 0x111 - VIDEO_TX1 BPP=16 forced (matches DT) */
		{MAX96717_FRONTTOP_10_ADDR, 0x4}, /* 0x312 - Fronttop_10 double 8bit */
		{MAX96717_MIPI_RX1_ADDR, 0xb0}, /* 0x331 - MIPI_RX1: 4-lane && enable ext VC */
	};
	struct reg_pair ser_cfg_post[] = {
		{MAX96717_MIPI_RX8_ADDR, 0x22}, /* 0x338 - MIPI_RX8 settle=0x22 (t_hs[5:4]/t_clk[1:0]) */
		{MAX96717_REG2_ADDR, 0x43}, /* 0x2 - REG2: VID_TX_EN */
	};
	struct reg_pair tunnel_cfg[] = {
		{MAX96717_REG2_ADDR, 0x03},
		{MAX96717_EXT11_ADDR, 0x80},
		{MAX96717_MIPI_RX1_ADDR, 0x70},
		{MAX96717_MIPI_RX2_ADDR, 0xE0},
		{MAX96717_MIPI_RX3_ADDR, 0x04},
		/*
		 * Tunnel datapath plus CLKDET_BYP (bit 2). The D5xx CSI input
		 * does not produce frames if clock detection is left enabled.
		 */
		{MAX96717_VIDEO_TX0_ADDR, MAX96717_VIDEO_TX0_TUN},
		{MAX96717_VIDEO_TX1_ADDR, 0x10},
	};

	/*
	 * Release MFP7/MFP8 before any other config so the serializer
	 * stops driving the camera-side M2_I2C bus shared with the BMI088
	 * IMU. Confirmed on HW: tri-stating GPIO8 restores IMU I2C access.
	 */
	struct reg_pair gpio_release[] = {
		{MAX96717_GPIO7_A_ADDR, MAX96717_GPIO_A_HIGH_Z},
		{MAX96717_GPIO7_B_ADDR, MAX96717_GPIO_B_NO_PULL},
		{MAX96717_GPIO8_A_ADDR, MAX96717_GPIO_A_HIGH_Z},
		{MAX96717_GPIO8_B_ADDR, MAX96717_GPIO_B_NO_PULL},
	};

	mutex_lock(&priv->lock);

	/* Fresh link bring-up: no pipe is streaming yet. Clearing this here
	 * ensures a deserializer/link reset can't strand a stale bit and
	 * permanently suppress the last-stream MIPI RX re-arm. */
	priv->active_vc_mask = 0;
	priv->rx_rearm_pending = false;

	err = max96717_set_registers(dev, gpio_release, ARRAY_SIZE(gpio_release));
	if (err)
		goto out;

	if (priv->pixel_mode) {
		err = max96717_set_registers(dev, ser_cfg_pre, ARRAY_SIZE(ser_cfg_pre));
		if (err)
			goto out;
		msleep(100);
		err = max96717_set_registers(dev, ser_cfg_mid, ARRAY_SIZE(ser_cfg_mid));
	} else {
		err = max96717_set_registers(dev, tunnel_cfg, ARRAY_SIZE(tunnel_cfg));
	}
	if (err)
		goto out;

	err = max96717_mipi_rx_reset_pulse(dev);
	if (err)
		goto out;

	if (priv->pixel_mode)
		err = max96717_set_registers(dev, ser_cfg_post, ARRAY_SIZE(ser_cfg_post));
	else
		err = max96717_write_reg(dev, MAX96717_REG2_ADDR, 0x43);
out:
	mutex_unlock(&priv->lock);

	return err;
}
EXPORT_SYMBOL(max96717_init_settings);

int max96717_set_pipe(struct device *dev, int pipe_id,
		     u8 data_type1, u8 data_type2, u32 vc_id)
{
	struct max96717 *priv = dev_get_drvdata(dev);
	int err = 0;

	if (vc_id >= MAX96717_MAX_VC)
		return -EINVAL;

	mutex_lock(&priv->lock);

	if (priv->rx_rearm_pending) {
		err = max96717_mipi_rx_reset_pulse(dev);
		if (err) {
			mutex_unlock(&priv->lock);
			return err;
		}
		priv->rx_rearm_pending = false;
	}
	priv->active_vc_mask |= (u16)BIT(vc_id);
	mutex_unlock(&priv->lock);

	return err;
}
EXPORT_SYMBOL(max96717_set_pipe);

int max96717_stream_stop(struct device *dev, u32 vc_id)
{
	struct max96717 *priv = dev_get_drvdata(dev);
	int err = 0;

	if (vc_id >= MAX96717_MAX_VC)
		return -EINVAL;

	mutex_lock(&priv->lock);
	priv->active_vc_mask &= (u16)~BIT(vc_id);

	if (priv->pixel_mode && priv->active_vc_mask == 0) {
		/*
		 * Last stream stopped -> the shared MAX96717 video pipe is going
		 * idle. Pulse the MIPI RX reset to re-arm the MIPI RX PHY while
		 * idle, so the next stream re-locks cleanly instead of wedging.
		 */
		err = max96717_mipi_rx_reset_pulse(dev);
		priv->rx_rearm_pending = err != 0;
		dev_dbg(dev, "%s: last stream stopped, MIPI RX re-armed (err %d)\n",
			__func__, err);
	}
	mutex_unlock(&priv->lock);

	return err;
}
EXPORT_SYMBOL(max96717_stream_stop);

#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 3, 0)
static int max96717_probe(struct i2c_client *client)
#else
static int max96717_probe(struct i2c_client *client,
				const struct i2c_device_id *id)
#endif
{
	struct max96717 *priv;
	int err = 0;
	struct device_node *node = client->dev.of_node;

	dev_info(&client->dev, "[MAX96717]: probing GMSL Serializer\n");

	priv = devm_kzalloc(&client->dev, sizeof(*priv), GFP_KERNEL);
	if (!priv) {
		dev_err(&client->dev, "dev allocation failed\n");
		return -ENOMEM;
	}
	priv->i2c_client = client;
	priv->regmap = devm_regmap_init_i2c(priv->i2c_client,
				&max96717_regmap_config);
	if (IS_ERR(priv->regmap)) {
		dev_err(&client->dev,
			"regmap init failed: %ld\n", PTR_ERR(priv->regmap));
		return -ENODEV;
	}

	mutex_init(&priv->lock);

	priv->pixel_mode = !of_property_read_bool(node, "adi,tunnel-mode");
	if (of_property_read_bool(node, "adi,pixel-mode"))
		priv->pixel_mode = true;

	dev_set_drvdata(&client->dev, priv);

	/* dev communication gets validated when GMSL link setup is done */
	dev_info(&client->dev, "%s: success (%s mode)\n", __func__,
		 priv->pixel_mode ? "pixel" : "tunnel");

	return err;
}

#if LINUX_VERSION_CODE < KERNEL_VERSION(6, 8, 12)
static int max96717_remove(struct i2c_client *client)
#else
static void max96717_remove(struct i2c_client *client)
#endif
{
	struct max96717 *priv;

	if (client != NULL) {
		priv = dev_get_drvdata(&client->dev);
		mutex_destroy(&priv->lock);
	}
#if LINUX_VERSION_CODE < KERNEL_VERSION(6, 8, 12)
	return 0;
#endif
}

static const struct i2c_device_id max96717_id[] = {
	{ "max96717", 0 },
	{ },
};

static const struct of_device_id max96717_of_match[] = {
	{ .compatible = "adi,max96717", },
	{ .compatible = "maxim,max96717", },
	{ },
};
MODULE_DEVICE_TABLE(of, max96717_of_match);
MODULE_DEVICE_TABLE(i2c, max96717_id);

static struct i2c_driver max96717_i2c_driver = {
	.driver = {
		.name = "max96717",
		.owner = THIS_MODULE,
		.of_match_table = of_match_ptr(max96717_of_match),
	},
	.probe = max96717_probe,
	.remove = max96717_remove,
	.id_table = max96717_id,
};

module_i2c_driver(max96717_i2c_driver);

MODULE_DESCRIPTION("GMSL Serializer driver max96717");
MODULE_AUTHOR("Sudhir Vyas <svyas@nvidia.com>");
MODULE_LICENSE("GPL v2");
