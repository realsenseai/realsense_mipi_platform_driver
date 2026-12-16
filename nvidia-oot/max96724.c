// SPDX-License-Identifier: GPL-2.0
// Copyright (c) 2026 RealSense, Inc.
/*
 * MAX96724 GMSL2 quad deserializer driver: tunnel mode, or with
 * adi,pixel-mode, pixel mode with one video pipe per stream (MAX9295) or
 * per camera (MAX96717).
 */

#include <linux/gpio/consumer.h>
#include <linux/i2c.h>
#include <linux/types.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/of_device.h>
#include <linux/regmap.h>
#include <linux/regulator/consumer.h>
#include <linux/version.h>
#include <media/max96724.h>

/* Link and control registers. */
#define MAX96724_LINK_EN_ADDR		0x0006
#define MAX96724_LINK_RATE_AB_ADDR	0x0010
#define MAX96724_LINK_RATE_CD_ADDR	0x0011
#define MAX96724_LINK_A_LOCK_ADDR	0x001A
#define MAX96724_LINK_B_LOCK_ADDR	0x000A
#define MAX96724_LINK_C_LOCK_ADDR	0x000B
#define MAX96724_LINK_D_LOCK_ADDR	0x000C
#define MAX96724_ONESHOT_ADDR		0x0018
#define MAX96724_PWR1_ADDR		0x0013
#define MAX96724_ERRCH_A_ADDR		0x1449
#define MAX96724_ERRCH_B_ADDR		0x1549
#define MAX96724_ERRCH_C_ADDR		0x1649
#define MAX96724_ERRCH_D_ADDR		0x1749
#define MAX96724_ERRCH_FORCE_ON		0x75
#define MAX96724_SRAM_LCRC_ERR_ADDR	0x0458
#define MAX96724_I2C_P0_LINK_A_MASTER_ADDR	0x0641
#define MAX96724_I2C_LINK_STRIDE			0x0010
#define MAX96724_I2C_P0_MASTER_ADDR(link) \
	(MAX96724_I2C_P0_LINK_A_MASTER_ADDR + \
	 (link) * MAX96724_I2C_LINK_STRIDE)

/* Video pipe registers. */
#define MAX96724_PIPE_SEL0_ADDR		0xF0
#define MAX96724_PIPE_SEL1_ADDR		0xF1
#define MAX96724_PIPE_EN_ADDR		0xF4
#define MAX96724_VID_RX0_P0_ADDR	0x100
#define MAX96724_VID_RX6_P0_ADDR	0x106
#define MAX96724_VID_RX_STRIDE		0x12
#define MAX96724_BACKTOP_EN_ADDR	0x040B

/* CSI output registers. */
#define MAX96724_DPLL_FREQ0_ADDR	0x0415
#define MAX96724_CSI_OUT_CFG_ADDR	0x08A0
#define MAX96724_CSI_PHY_EN_ADDR	0x08A2
#define MAX96724_CSI_LANE_MAP1_ADDR	0x08A3
#define MAX96724_CSI_LANE_MAP2_ADDR	0x08A4
#define MAX96724_CSI_PHY_POL0_ADDR	0x08A5
#define MAX96724_CSI_PHY_POL1_ADDR	0x08A6
#define MAX96724_CSI_PHY_POL_SWAP	0x3F
#define MAX96724_MIPI_CTRL_SEL_ADDR	0x08CA
#define MAX96724_MIPI_CTRL_SEL		0xE4
/* 2 bits per pipe: its MIPI controller. Port A in 2x4 is controller/PHY 1. */
#define MAX96724_MIPI_CTRL_SEL_PORT_A	0x55
/* MIPI_TX block x (0..3) holds pipe x's mapping table and controller x's
 * settings; controller 1 drives port A in 2x4.
 */
#define MAX96724_MIPI_TX10_ADDR(x)	(0x090A + 0x40 * (x))
#define MAX96724_MIPI_TX51_ADDR(x)	(0x0933 + 0x40 * (x))
#define MAX96724_ALT2_MEM_MAP8		BIT(4)
#define MAX96724_MIPI_TX12_ADDR(x)	(0x090C + 0x40 * (x))
/* MIPI_TX13 + 2n / MIPI_TX14 + 2n: block x's MAP_SRC_n / MAP_DST_n. */
#define MAX96724_MAP_SRC_ADDR(x, n)	(0x090D + 0x40 * (x) + 2 * (n))
#define MAX96724_MAP_DST_ADDR(x, n)	(0x090E + 0x40 * (x) + 2 * (n))
#define MAX96724_MIPI_TX_EXT_ADDR(x, n)	(0x0800 + 0x10 * (x) + (n))
#define MAX96724_MAP_SLOTS		16

/* Pipe X registers; subsequent pipes use a 0x40 stride. */
#define MAX96724_TX11_PIPE_X_EN_ADDR		0x090B
#define MAX96724_TX45_PIPE_X_DST_CTRL_ADDR	0x092D
#define MAX96724_PIPE_X_SRC_0_MAP_ADDR		0x090D
#define MAX96724_PIPE_X_DST_0_MAP_ADDR		0x090E
#define MAX96724_PIPE_X_SRC_1_MAP_ADDR		0x090F
#define MAX96724_PIPE_X_DST_1_MAP_ADDR		0x0910
#define MAX96724_PIPE_X_SRC_2_MAP_ADDR		0x0911
#define MAX96724_PIPE_X_DST_2_MAP_ADDR		0x0912
#define MAX96724_PIPE_X_SRC_3_MAP_ADDR		0x0913
#define MAX96724_PIPE_X_DST_3_MAP_ADDR		0x0914
#define MAX96724_TX46_PIPE_X_ADDR	0x092E
#define MAX96724_TX47_PIPE_X_ADDR	0x092F
#define MAX96724_TX48_PIPE_X_ADDR	0x0930
#define MAX96724_TX49_PIPE_X_ADDR	0x0931
#define MAX96724_PIPE0_TUN_EN_ADDR	0x0936
#define MAX96724_PIPE0_TUN_DEST_ADDR	0x0939
#define MAX96724_MIPI_TX_EXT0_ADDR	0x0800

/* Register values. */
#define MAX96724_PWR1_RESET_ALL		0x40
#define MAX96724_LINK_LOCKED		0x08
#define MAX96724_LINK_LOCK_POLL_MS	100
#define MAX96724_LINK_LOCK_TIMEOUT_MS	5000
#define MAX96724_BACKTOP_CSIB_EN	0x02
#define MAX96724_VID_RX0_CFG_VAL	0x33
#define MAX96724_VID_RX6_CFG_VAL	0x0A
#define MAX96724_TUN_EN			0x21
#define MAX96724_TUN_DEST_CTRL1		0x10
#define MAX96724_CSI_MODE_2X4_VAL	0x04
#define MAX96724_CSI_OUT_EN_VAL		0x84
#define MAX96724_CSI_PHY_EN_ALL		0xF0
#define MAX96724_CSI_LANE_MAP_DEFAULT	0xE4
#define MAX96724_LANE_CTRL_NUM_LANES(n)	(((n) - 1) << 6)
#define MAX96724_MIPI_TX10_CSI2_VCX_EN	BIT(4)
#define MAX96724_DPLL_FREQ_OVERRIDE	BIT(5)
#define MAX96724_CSI_LANE_RATE_MIN_MBPS	100
#define MAX96724_CSI_LANE_RATE_MAX_MBPS	2500
#define MAX96724_CSI_LANE_RATE_STEP_MBPS	100
/*
 * Preserve the legacy rate for boards without an explicit DT setting.
 * Single-link 4-lane boards may select 1500 Mbps/lane to match one 6 Gbps
 * GMSL2 forward link without changing other MAX96724 topologies.
 */
#define MAX96724_CSI_LANE_RATE_DEFAULT_MBPS	2000
#define MAX96724_CSI_LANE_COUNT_DEFAULT	4
#define MAX96724_ONESHOT_ALL		0x0F
#define MAX96724_PIPE_SEL0		0x62
#define MAX96724_PIPE_SEL1		0xEA
#define MAX96724_PIPE_EN_4		0x0F
#define MAX96724_ALL_MAP_CTRL1		0x55
#define MAX96724_MAP3_CTRL1		0x15
#define MAX96724_LINK_EN_BASE		0xF0
#define MAX96724_I2C_MST_BT_MASK		0x70
#define MAX96724_I2C_FAST_PLUS_MST_BT	(7 << 4)

#define MAX96717_DEFAULT_ADDR		0x40
#define MAX96717_DEV_ADDR		0x0000

#define MAX96724_MAX_SOURCES		4
#define MAX96724_MAX_PIPES		4
#define MAX96724_MAX_LINKS		4

/* Pixel mode: serializer VCs per link that a remap table can name. */
#define MAX96724_MAX_SER_VCS		4
#define MAX96724_MAX_VCS		16
#define MAX96724_VC_UNMAPPED		0xFF
#define MAX96724_VC_REMAP_CELLS		2
#define MAX96724_VID_RX0_PIXEL_VAL	0x23
#define MAX96724_MIPI_TX54_TUN_EN	BIT(0)

#define MAX96724_PIPE_X			0
#define MAX96724_PIPE_Y			1
#define MAX96724_PIPE_Z			2
#define MAX96724_PIPE_U			3
#define MAX96724_CSI_MODE_2X4		0x08
#define MAX96724_LANE_MAP1_2X4		0xE4

struct max96724_source_ctx {
	struct gmsl_link_ctx *g_ctx;
	struct device *s_dev;
	u32 serdes_csi_link;
	bool control_setup;
	bool serdev_found;
};

struct pipe_ctx {
	u32 id;
	u32 dt_type;
	u32 dt_type2;
	u32 vc_id;
	u32 st_count;
	bool map_configured;
};

struct max96724 {
	bool i2c_fast_plus[MAX96724_MAX_LINKS];
	u8 i2c_saved_mst_bt[MAX96724_MAX_LINKS];
	struct i2c_client *i2c_client;
	struct regmap *regmap;
	u32 num_src;
	u32 max_src;
	u32 num_src_found;
	struct max96724_source_ctx sources[MAX96724_MAX_SOURCES];
	/* Protects state and multi-register programming sequences. */
	struct mutex lock;
	u32 sdev_ref;
	bool link_setup;
	struct pipe_ctx pipe[MAX96724_MAX_PIPES];
	u8 csi_mode;
	u8 lane_mp1;
	u32 csi_lane_rate_mbps;
	u32 csi_lane_count;
	struct gpio_desc *reset_gpio;
	int pw_ref;
	struct regulator *vdd_cam_1v2;
	u8 link_speed;  /* DT-configurable: 3 or 6 Gbps */
	u8 link_mask;
	/* Links in link_mask that did not lock at the last setup; kept disabled. */
	u8 unlocked_link_mask;
	bool poc_enabled; /* FG24-4CH board POC/IO enable applied once */
	bool datapath_retriggered;
	u8 retriggered_pipe_mask;
	bool pixel_mode;
	/* Serializer VC -> deserializer VC, or MAX96724_VC_UNMAPPED. */
	u8 vc_remap[MAX96724_MAX_LINKS][MAX96724_MAX_SER_VCS];
	/* Pixel mode: the pipe carrying every VC of a MAX96717 link (-1 = none),
	 * kept until the soft reset; its mapping is written once per init. */
	int link_multi_vc_pipe[MAX96724_MAX_LINKS];
	bool multi_vc_configured[MAX96724_MAX_PIPES];
	/* One generator feeds every link, so it runs while any link is still
	 * slaved to it, at the rate the first of them asked for. */
	u8 fsync_links;
	u32 fsync_period;
};

struct reg_pair {
	u16 addr;
	u8 val;
};

static int max96724_write_reg(struct device *dev, u16 addr, u8 val)
{
	struct max96724 *priv;
	int err;

	if (!dev)
		return -EINVAL;

	priv = dev_get_drvdata(dev);
	if (!priv || !priv->regmap)
		return -ENODEV;

	err = regmap_write(priv->regmap, addr, val);
	if (err)
		dev_err(dev, "%s:i2c write failed, 0x%x = %x\n",
			__func__, addr, val);

	/* delay before next i2c command as required for SERDES link */
	usleep_range(100, 110);

	return err;
}

/* Retain the original timing for teardown and failed-enable rollback. */
int max96724_set_i2c_fast_plus_mode(struct device *dev, u32 link, bool enable)
{
	struct max96724 *priv;
	unsigned int value;
	int err = 0;

	if (!dev)
		return -EINVAL;

	priv = dev_get_drvdata(dev);
	if (!priv || !priv->regmap)
		return -ENODEV;

	if (link >= MAX96724_MAX_LINKS)
		return -EINVAL;

	mutex_lock(&priv->lock);
	if (enable || priv->i2c_fast_plus[link]) {
		err = regmap_read(priv->regmap, MAX96724_I2C_P0_MASTER_ADDR(link), &value);
		if (!err) {
			if (enable && !priv->i2c_fast_plus[link]) {
				priv->i2c_saved_mst_bt[link] = value & MAX96724_I2C_MST_BT_MASK;
				priv->i2c_fast_plus[link] = true;
			}
			value = (value & ~MAX96724_I2C_MST_BT_MASK) |
				(enable ? MAX96724_I2C_FAST_PLUS_MST_BT :
				 priv->i2c_saved_mst_bt[link]);
			err = max96724_write_reg(dev, MAX96724_I2C_P0_MASTER_ADDR(link), value);
			if (!err && !enable)
				priv->i2c_fast_plus[link] = false;
		}
	}
	mutex_unlock(&priv->lock);
	return err;
}
EXPORT_SYMBOL(max96724_set_i2c_fast_plus_mode);

static int max96724_set_registers(struct device *dev, struct reg_pair *map,
				  u32 count)
{
	int err = 0;
	u32 j;

	for (j = 0; j < count; j++) {
		err = max96724_write_reg(dev, map[j].addr, map[j].val);
		if (err)
			break;
	}

	return err;
}

static u16 max96724_link_lock_addr(u32 link)
{
	switch (link) {
	case 0:
		return MAX96724_LINK_A_LOCK_ADDR;
	case 1:
		return MAX96724_LINK_B_LOCK_ADDR;
	case 2:
		return MAX96724_LINK_C_LOCK_ADDR;
	case 3:
		return MAX96724_LINK_D_LOCK_ADDR;
	default:
		return 0;
	}
}

static int max96724_wait_link_lock(struct device *dev, u32 link)
{
	struct max96724 *priv;
	u16 lock_addr = max96724_link_lock_addr(link);
	unsigned int lock = 0;
	int elapsed;
	int err;

	if (!dev)
		return -EINVAL;

	priv = dev_get_drvdata(dev);
	if (!priv || !priv->regmap)
		return -ENODEV;

	if (!lock_addr)
		return -EINVAL;

	for (elapsed = 0;
	     elapsed <= MAX96724_LINK_LOCK_TIMEOUT_MS;
	     elapsed += MAX96724_LINK_LOCK_POLL_MS) {
		err = regmap_read(priv->regmap, lock_addr, &lock);
		if (err)
			return err;

		if (lock & MAX96724_LINK_LOCKED) {
			dev_dbg(dev, "GMSL link %c locked after %d ms\n",
				'A' + link, elapsed);
			return 0;
		}

		if (elapsed < MAX96724_LINK_LOCK_TIMEOUT_MS)
			msleep(MAX96724_LINK_LOCK_POLL_MS);
	}

	dev_err(dev, "GMSL link %c lock timeout (reg 0x%04x=0x%02x)\n",
		'A' + link, lock_addr, lock);

	return -ETIMEDOUT;
}

/* Caller must hold priv->lock. */
static int max96724_get_sdev_idx_locked(struct max96724 *priv,
					struct device *s_dev,
					unsigned int *idx)
{
	unsigned int i;

	for (i = 0; i < priv->num_src; i++) {
		if (priv->sources[i].s_dev == s_dev)
			break;
	}
	if (i == priv->num_src)
		return -EINVAL;

	if (idx)
		*idx = i;

	return 0;
}

static u8 max96724_active_links(struct max96724 *priv)
{
	return priv->link_mask & ~priv->unlocked_link_mask;
}

static void max96724_pipes_reset(struct max96724 *priv)
{
	/*
	 * Default pipe configuration for D5xx/SC1.2:
	 * In tunnel mode, DT types are not used for filtering
	 * but we initialize them for d4xx framework compatibility.
	 */
	struct pipe_ctx pipe_defaults[] = {
		{ .id = MAX96724_PIPE_X, .dt_type = GMSL_CSI_DT_RAW_12 },
		{ .id = MAX96724_PIPE_Y, .dt_type = GMSL_CSI_DT_RAW_12 },
		{ .id = MAX96724_PIPE_Z, .dt_type = GMSL_CSI_DT_EMBED },
		{ .id = MAX96724_PIPE_U, .dt_type = GMSL_CSI_DT_EMBED },
	};
	unsigned int i;

	memcpy(priv->pipe, pipe_defaults, sizeof(pipe_defaults));
	for (i = 0; i < MAX96724_MAX_LINKS; i++)
		priv->link_multi_vc_pipe[i] = -1;
	memset(priv->multi_vc_configured, 0, sizeof(priv->multi_vc_configured));
}

static void max96724_reset_ctx(struct max96724 *priv)
{
	unsigned int i;

	priv->link_setup = false;
	priv->num_src_found = 0;
	max96724_pipes_reset(priv);
	for (i = 0; i < priv->num_src; i++) {
		priv->sources[i].control_setup = false;
		priv->sources[i].serdev_found = false;
	}
}

static bool max96724_source_control_put(struct max96724 *priv,
					unsigned int source_idx)
{
	struct max96724_source_ctx *source = &priv->sources[source_idx];

	if (!source->control_setup)
		return false;

	source->control_setup = false;
	if (source->serdev_found) {
		if (WARN_ON(!priv->num_src_found))
			priv->num_src_found = 0;
		else
			priv->num_src_found--;
		source->serdev_found = false;
	}

	if (WARN_ON(!priv->sdev_ref))
		priv->sdev_ref = 0;
	else
		priv->sdev_ref--;

	return priv->sdev_ref == 0;
}

/* Caller holds priv->lock. RESET_ALL (self-clearing) also clears the board's
 * PoC and the serializer addresses, so the next setup_link() redoes both. */
static int max96724_reset_all(struct device *dev, struct max96724 *priv)
{
	int err;

	err = max96724_write_reg(dev, MAX96724_PWR1_ADDR,
				 MAX96724_PWR1_RESET_ALL);
	msleep(200);
	priv->poc_enabled = false;
	priv->link_setup = false;
	priv->fsync_links = 0;
	priv->fsync_period = 0;

	return err;
}

static int max96724_reset_control_locked(struct device *dev,
					 struct max96724 *priv,
					 unsigned int source_idx)
{
	if (!max96724_source_control_put(priv, source_idx))
		return 0;

	max96724_reset_ctx(priv);

	return max96724_reset_all(dev, priv);
}

static int max96724_configure_csi_port(struct device *dev,
				       struct max96724 *priv)
{
	struct reg_pair map[] = {
		{MAX96724_CSI_OUT_CFG_ADDR, MAX96724_CSI_MODE_2X4_VAL},
		{MAX96724_CSI_PHY_EN_ADDR, MAX96724_CSI_PHY_EN_ALL},
		{MAX96724_CSI_LANE_MAP1_ADDR, priv->lane_mp1},
		{MAX96724_CSI_LANE_MAP2_ADDR, MAX96724_CSI_LANE_MAP_DEFAULT},
		{MAX96724_CSI_PHY_POL0_ADDR, MAX96724_CSI_PHY_POL_SWAP},
		{MAX96724_CSI_PHY_POL1_ADDR, MAX96724_CSI_PHY_POL_SWAP},
	};
	int err;
	unsigned int i;

	err = max96724_set_registers(dev, map, ARRAY_SIZE(map));
	for (i = 0; !err && !priv->pixel_mode && i < MAX96724_MAX_PIPES; i++) {
		u16 addr = MAX96724_MIPI_TX10_ADDR(i);

		err = max96724_write_reg(dev, addr,
			MAX96724_LANE_CTRL_NUM_LANES(priv->csi_lane_count));
	}

	return err;
}

static int max96724_enable_error_channels(struct device *dev, u8 link_mask)
{
	static const u16 addr[] = {
		MAX96724_ERRCH_A_ADDR, MAX96724_ERRCH_B_ADDR,
		MAX96724_ERRCH_C_ADDR, MAX96724_ERRCH_D_ADDR,
	};
	struct max96724 *priv = dev_get_drvdata(dev);
	unsigned int i;
	int err = 0;

	if (priv->link_speed != 6)
		return 0;

	for (i = 0; !err && i < ARRAY_SIZE(addr); i++) {
		if (link_mask & BIT(i))
			err = max96724_write_reg(dev, addr[i],
						 MAX96724_ERRCH_FORCE_ON);
	}

	return err;
}

static int max96724_configure_csi_clock(struct device *dev, struct max96724 *priv)
{
	u8 dpll_freq;
	unsigned int i;
	int err = 0;

	dpll_freq = MAX96724_DPLL_FREQ_OVERRIDE |
		priv->csi_lane_rate_mbps / MAX96724_CSI_LANE_RATE_STEP_MBPS;

	for (i = 0; !err && i < MAX96724_MAX_PIPES; i++) {
		u16 addr = MAX96724_DPLL_FREQ0_ADDR + 3 * i;

		err = max96724_write_reg(dev, addr, dpll_freq);
	}
	if (!err)
		dev_info(dev, "CSI TX configured at %u Mbps/lane, %u lanes\n",
			 priv->csi_lane_rate_mbps, priv->csi_lane_count);

	return err;
}

/* Caller holds priv->lock. */
static int max96724_configure_datapath(struct device *dev, bool oneshot,
				       bool enable_pipes)
{
	struct max96724 *priv = dev_get_drvdata(dev);
	unsigned int i;
	int err;

	err = max96724_write_reg(dev, MAX96724_PIPE_EN_ADDR, 0x00);
	err |= max96724_write_reg(dev, MAX96724_PIPE_SEL0_ADDR,
				  MAX96724_PIPE_SEL0);
	err |= max96724_write_reg(dev, MAX96724_PIPE_SEL1_ADDR,
				  MAX96724_PIPE_SEL1);
	err |= max96724_configure_csi_port(dev, priv);
	if (!err)
		err = max96724_configure_csi_clock(dev, priv);

	err |= max96724_write_reg(dev, MAX96724_MIPI_CTRL_SEL_ADDR,
				  MAX96724_MIPI_CTRL_SEL);
	for (i = 0; !err && i < MAX96724_MAX_PIPES; i++) {
		u16 pipe_off = 0x40 * i;
		u16 vid_off = MAX96724_VID_RX_STRIDE * i;

		err = max96724_write_reg(dev,
					 MAX96724_MIPI_TX51_ADDR(i),
					 0x10);
		err |= max96724_write_reg(dev,
			MAX96724_VID_RX0_P0_ADDR + vid_off,
			MAX96724_VID_RX0_CFG_VAL);
		err |= max96724_write_reg(dev,
			MAX96724_VID_RX6_P0_ADDR + vid_off,
			MAX96724_VID_RX6_CFG_VAL);
		err |= max96724_write_reg(dev,
			MAX96724_TX49_PIPE_X_ADDR + pipe_off, 0x00);
		err |= max96724_write_reg(dev,
			MAX96724_PIPE0_TUN_EN_ADDR + pipe_off,
			MAX96724_TUN_EN);
		err |= max96724_write_reg(dev,
			MAX96724_PIPE0_TUN_DEST_ADDR + pipe_off,
			MAX96724_TUN_DEST_CTRL1);
		err |= max96724_write_reg(dev,
			MAX96724_TX45_PIPE_X_DST_CTRL_ADDR + pipe_off,
			MAX96724_ALL_MAP_CTRL1);
		err |= max96724_write_reg(dev,
			MAX96724_TX46_PIPE_X_ADDR + pipe_off,
			MAX96724_ALL_MAP_CTRL1);
		err |= max96724_write_reg(dev,
			MAX96724_TX47_PIPE_X_ADDR + pipe_off,
			MAX96724_ALL_MAP_CTRL1);
		err |= max96724_write_reg(dev,
			MAX96724_TX48_PIPE_X_ADDR + pipe_off,
			MAX96724_ALL_MAP_CTRL1);
	}

	err |= max96724_write_reg(dev, MAX96724_BACKTOP_EN_ADDR,
				  MAX96724_BACKTOP_CSIB_EN);
	err |= max96724_write_reg(dev, MAX96724_CSI_OUT_CFG_ADDR,
				  MAX96724_CSI_OUT_EN_VAL);
	if (oneshot)
		err |= max96724_write_reg(dev, MAX96724_ONESHOT_ADDR,
					  MAX96724_ONESHOT_ALL);
	if (enable_pipes)
		err |= max96724_write_reg(dev, MAX96724_PIPE_EN_ADDR,
					  MAX96724_PIPE_EN_4);
	return err;
}

/* Caller holds priv->lock. Pipes stay disabled and unbound until a stream. */
static int max96724_configure_pixel_datapath(struct device *dev)
{
	struct max96724 *priv = dev_get_drvdata(dev);
	unsigned int tun_en;
	unsigned int i;
	int err;

	err = max96724_write_reg(dev, MAX96724_PIPE_EN_ADDR, 0x00);
	err |= max96724_write_reg(dev, MAX96724_PIPE_SEL0_ADDR, 0x00);
	err |= max96724_write_reg(dev, MAX96724_PIPE_SEL1_ADDR, 0x00);
	err |= max96724_configure_csi_port(dev, priv);
	if (!err)
		err = max96724_configure_csi_clock(dev, priv);

	/* As on max96712: lane count, extended VCs and ALT2_MEM_MAP8 on the port-A controller. */
	err |= max96724_write_reg(dev, MAX96724_MIPI_TX10_ADDR(1),
				  MAX96724_LANE_CTRL_NUM_LANES(priv->csi_lane_count) |
				  MAX96724_MIPI_TX10_CSI2_VCX_EN);
	err |= max96724_write_reg(dev, MAX96724_MIPI_TX51_ADDR(1),
				  MAX96724_ALT2_MEM_MAP8);

	/* MAX96724-only: route every pipe to the port-A controller, and no tunnels. */
	err |= max96724_write_reg(dev, MAX96724_MIPI_CTRL_SEL_ADDR,
				  MAX96724_MIPI_CTRL_SEL_PORT_A);
	for (i = 0; !err && i < MAX96724_MAX_PIPES; i++) {
		u16 tun_addr = MAX96724_PIPE0_TUN_EN_ADDR + 0x40 * i;

		err = regmap_read(priv->regmap, tun_addr, &tun_en);
		if (!err)
			err = max96724_write_reg(dev, tun_addr,
						 tun_en & ~MAX96724_MIPI_TX54_TUN_EN);
	}

	err |= max96724_write_reg(dev, MAX96724_BACKTOP_EN_ADDR,
				  MAX96724_BACKTOP_CSIB_EN);
	return err;
}

/* FG24 bridge POC/IO enable sequence. */
#define MAX96724_POC_IO_EN_ADDR		0x0001
#define MAX96724_POC_IO_EN_VAL		0xE0
#define MAX96724_POC_MFP8_ADDR		0x0319
#define MAX96724_POC_MFP8_PRE		0x80
#define MAX96724_POC_MFP8_HIGH		0x98

static int max96724_board_poc_enable(struct device *dev)
{
	int err;

	err = max96724_write_reg(dev, MAX96724_POC_IO_EN_ADDR,
				 MAX96724_POC_IO_EN_VAL);
	err |= max96724_write_reg(dev, MAX96724_POC_MFP8_ADDR,
				  MAX96724_POC_MFP8_PRE);
	if (err)
		return err;

	msleep(100);
	err = max96724_write_reg(dev, MAX96724_POC_MFP8_ADDR,
				 MAX96724_POC_MFP8_HIGH);
	msleep(500);

	return err;
}

int max96724_power_on(struct device *dev)
{
	struct max96724 *priv = dev_get_drvdata(dev);
	int err = 0;

	mutex_lock(&priv->lock);
	if (priv->pw_ref == 0) {
		usleep_range(1, 2);
		if (priv->reset_gpio)
			gpiod_set_value_cansleep(priv->reset_gpio, 0);

		usleep_range(30, 50);

		if (priv->vdd_cam_1v2) {
			err = regulator_enable(priv->vdd_cam_1v2);
			if (unlikely(err))
				goto ret;
		}

		usleep_range(30, 50);

		/* exit reset mode: XCLR; without a reset line, the chip would
		 * otherwise keep the registers of the previous host boot */
		if (priv->reset_gpio) {
			gpiod_set_value_cansleep(priv->reset_gpio, 0);
			usleep_range(30, 50);
			gpiod_set_value_cansleep(priv->reset_gpio, 1);
			usleep_range(30, 50);
			/* The pulse clears PoC and serializer addresses, as RESET_ALL does. */
			priv->poc_enabled = false;
			priv->link_setup = false;
		} else if (max96724_reset_all(dev, priv)) {
			dev_warn(dev, "RESET_ALL failed\n");
		}

		msleep(20);
	}

	priv->pw_ref++;

ret:
	mutex_unlock(&priv->lock);
	return err;
}
EXPORT_SYMBOL(max96724_power_on);

static void max96724_power_off_locked(struct max96724 *priv)
{
	if (!priv->pw_ref || --priv->pw_ref)
		return;

	/* The chip loses its FSYNC block here, so no link stays slaved to it. */
	priv->fsync_links = 0;
	priv->fsync_period = 0;

	usleep_range(1, 2);
	if (priv->reset_gpio)
		gpiod_set_value_cansleep(priv->reset_gpio, 0);

	if (priv->vdd_cam_1v2)
		regulator_disable(priv->vdd_cam_1v2);
}

void max96724_power_off(struct device *dev)
{
	struct max96724 *priv = dev_get_drvdata(dev);

	mutex_lock(&priv->lock);
	max96724_power_off_locked(priv);
	mutex_unlock(&priv->lock);
}
EXPORT_SYMBOL(max96724_power_off);

/*
 * Access a serializer through the deserializer's I2C pass-through. The caller
 * holds priv->lock, so temporarily changing the client address is serialized
 * with every other MAX96724 transaction.
 */
static int max96724_read_slave_reg(struct max96724 *priv, u8 slave_addr,
				   u16 addr, unsigned int *val)
{
	struct i2c_client *client = priv->i2c_client;
	u16 saved_addr = client->addr;
	int err;

	client->addr = slave_addr;
	err = regmap_read(priv->regmap, addr, val);
	client->addr = saved_addr;
	usleep_range(100, 110);

	return err;
}

static int max96724_write_slave_reg(struct max96724 *priv, u8 slave_addr,
				    u16 addr, u8 val)
{
	struct i2c_client *client = priv->i2c_client;
	u16 saved_addr = client->addr;
	int err;

	client->addr = slave_addr;
	err = regmap_write(priv->regmap, addr, val);
	client->addr = saved_addr;
	if (err)
		dev_err(&client->dev,
			"%s: I2C write failed, slave 0x%02x reg 0x%04x\n",
			__func__, slave_addr, addr);
	usleep_range(100, 110);

	return err;
}

static int max96724_enable_links(struct device *dev, u8 link_mask,
				 bool reset_oneshot)
{
	struct max96724 *priv = dev_get_drvdata(dev);
	u8 link_rate = priv->link_speed == 6 ? 0x22 : 0x11;
	int err;

	err = max96724_write_reg(dev, MAX96724_LINK_RATE_AB_ADDR, link_rate);
	err |= max96724_write_reg(dev, MAX96724_LINK_RATE_CD_ADDR, link_rate);
	err |= max96724_enable_error_channels(dev, link_mask);
	err |= max96724_write_reg(dev, MAX96724_LINK_EN_ADDR,
				  MAX96724_LINK_EN_BASE | link_mask);
	if (err || !reset_oneshot)
		return err;

	/*
	 * Match the MAX96712 link bring-up sequence: let the selected link
	 * settle before retraining it, then allow the one-shot reset to finish
	 * before polling lock or accessing the serializer.
	 */
	msleep(20);
	err = max96724_write_reg(dev, MAX96724_ONESHOT_ADDR,
				 MAX96724_ONESHOT_ALL);
	if (!err)
		msleep(100);

	return err;
}

static int max96724_assign_serializer_addresses(struct device *dev)
{
	struct max96724 *priv = dev_get_drvdata(dev);
	unsigned int reg_val;
	unsigned int link;
	int restore_err;
	int err = 0;

	err = max96724_write_reg(dev, MAX96724_BACKTOP_EN_ADDR, 0x00);
	if (err)
		return err;

	priv->unlocked_link_mask = 0;
	for (link = 0; link < MAX96724_MAX_LINKS; link++) {
		u8 target_addr;

		if (!(priv->link_mask & BIT(link)))
			continue;

		target_addr = MAX96717_DEFAULT_ADDR + link;
		err = max96724_enable_links(dev, BIT(link), true);
		if (err)
			break;

		err = max96724_wait_link_lock(dev, link);
		if (err == -ETIMEDOUT) {
			/* An empty link must not take the cameras on other links down. */
			priv->unlocked_link_mask |= BIT(link);
			dev_warn(dev, "GMSL link %c skipped: no serializer locked\n",
				 'A' + link);
			err = 0;
			continue;
		}
		if (err)
			break;

		err = max96724_read_slave_reg(priv, target_addr,
					     MAX96717_DEV_ADDR, &reg_val);
		if (!err && reg_val == target_addr << 1) {
			dev_dbg(dev, "serializer on link %c already at 0x%02x\n",
				'A' + link, target_addr);
			continue;
		}

		err = max96724_write_slave_reg(priv, MAX96717_DEFAULT_ADDR,
					      MAX96717_DEV_ADDR,
					      target_addr << 1);
		if (err)
			break;

		msleep(20);
		err = max96724_read_slave_reg(priv, target_addr,
					     MAX96717_DEV_ADDR, &reg_val);
		if (err || reg_val != target_addr << 1) {
			dev_err(dev,
				"failed to assign serializer on link %c address 0x%02x\n",
				'A' + link, target_addr);
			if (!err)
				err = -ENODEV;
			break;
		}

		dev_info(dev, "serializer on link %c assigned address 0x%02x\n",
			 'A' + link, target_addr);
	}

	if (!err && !max96724_active_links(priv))
		err = -ETIMEDOUT;

	restore_err = max96724_enable_links(dev, max96724_active_links(priv),
					    true);
	if (!err)
		err = restore_err;

	return err;
}

int max96724_recover_link(struct device *dev, struct device *ser_dev, u32 link)
{
	struct i2c_client *ser_client;
	struct max96724 *priv;
	unsigned int reg_val = 0;
	u16 dev_reg = MAX96717_DEV_ADDR;
	u8 target_addr;
	int restore_err;
	int err;

	if (!dev || !ser_dev)
		return -EINVAL;

	priv = dev_get_drvdata(dev);
	if (!priv)
		return -ENODEV;
	ser_client = to_i2c_client(ser_dev);

	target_addr = ser_client->addr;
	if (link >= MAX96724_MAX_LINKS || !(priv->link_mask & BIT(link)))
		return -EINVAL;

	mutex_lock(&priv->lock);

	/*
	 * Select only the reset camera's link while its serializer is back at
	 * the default address, then retrain that link without resetting the
	 * shared deserializer. Other enabled links are briefly gated and restored
	 * before this function returns.
	 */
	err = max96724_enable_links(dev, BIT(link), true);
	if (!err)
		err = max96724_wait_link_lock(dev, link);
	if (!err) {
		err = max96724_read_slave_reg(priv, target_addr, dev_reg, &reg_val);
		if (err || reg_val != target_addr << 1) {
			err = max96724_write_slave_reg(priv, MAX96717_DEFAULT_ADDR,
						       dev_reg,
						       target_addr << 1);
			if (!err) {
				msleep(20);
				err = max96724_read_slave_reg(priv, target_addr, dev_reg, &reg_val);
				if (!err && reg_val != target_addr << 1)
					err = -ENODEV;
			}
		}
	}
	if (!err)
		priv->unlocked_link_mask &= ~BIT(link);

	restore_err = max96724_enable_links(dev, max96724_active_links(priv),
					    false);
	if (!err)
		err = restore_err;

	mutex_unlock(&priv->lock);
	return err;
}
EXPORT_SYMBOL(max96724_recover_link);

int max96724_setup_link(struct device *dev, struct device *s_dev)
{
	struct max96724 *priv = dev_get_drvdata(dev);
	int err;

	mutex_lock(&priv->lock);
	err = max96724_get_sdev_idx_locked(priv, s_dev, NULL);
	if (err) {
		dev_err(dev, "%s: no sdev found\n", __func__);
		goto ret;
	}

	if (!priv->poc_enabled) {
		err = max96724_board_poc_enable(dev);
		if (err)
			goto ret;
		priv->poc_enabled = true;
	}

	if (!priv->link_setup) {
		err = max96724_assign_serializer_addresses(dev);
		if (err)
			goto ret;

		priv->link_setup = true;
	}

ret:
	mutex_unlock(&priv->lock);
	return err;
}
EXPORT_SYMBOL(max96724_setup_link);

bool max96724_link_skipped(struct device *dev, u32 link)
{
	struct max96724 *priv = dev_get_drvdata(dev);
	bool skipped;

	if (link >= MAX96724_MAX_LINKS)
		return false;

	mutex_lock(&priv->lock);
	skipped = priv->link_setup && (priv->unlocked_link_mask & BIT(link));
	mutex_unlock(&priv->lock);
	return skipped;
}
EXPORT_SYMBOL(max96724_link_skipped);

int max96724_setup_control(struct device *dev, struct device *s_dev)
{
	struct max96724 *priv = dev_get_drvdata(dev);
	struct max96724_source_ctx *source;
	bool source_found;
	int err = 0;
	unsigned int i;
	unsigned int source_idx;

	mutex_lock(&priv->lock);
	err = max96724_get_sdev_idx_locked(priv, s_dev, &source_idx);
	if (err) {
		dev_err(dev, "%s: no sdev found\n", __func__);
		goto error;
	}
	source = &priv->sources[source_idx];

	if (!priv->link_setup) {
		dev_err(dev, "%s: invalid state\n", __func__);
		err = -EINVAL;
		goto error;
	}

	if (source->control_setup)
		goto error;

	if (!source->g_ctx) {
		dev_err(dev, "%s: source context is not live\n", __func__);
		err = -EINVAL;
		goto error;
	}

	source_found = source->g_ctx->serdev_found;

	for (i = 0; !priv->pixel_mode && i < MAX96724_MAX_PIPES; i++) {
		err = max96724_write_reg(dev,
					 MAX96724_PIPE0_TUN_EN_ADDR + 0x40 * i,
					 MAX96724_TUN_EN);
		err |= max96724_write_reg(dev,
			MAX96724_PIPE0_TUN_DEST_ADDR + 0x40 * i,
			MAX96724_TUN_DEST_CTRL1);
		if (err)
			goto error;
	}

	err = max96724_write_reg(dev, MAX96724_SRAM_LCRC_ERR_ADDR, 0x00);
	if (err)
		goto error;

	source->control_setup = true;
	source->serdev_found = source_found;
	priv->num_src_found += source_found;
	priv->sdev_ref++;

error:
	mutex_unlock(&priv->lock);
	return err;
}
EXPORT_SYMBOL(max96724_setup_control);

int max96724_reset_control(struct device *dev, struct device *s_dev)
{
	struct max96724 *priv = dev_get_drvdata(dev);
	unsigned int i;
	int err = 0;

	mutex_lock(&priv->lock);
	err = max96724_get_sdev_idx_locked(priv, s_dev, &i);
	if (err) {
		dev_err(dev, "%s: no sdev found\n", __func__);
		goto ret;
	}

	if (!priv->sources[i].control_setup) {
		dev_info(dev, "%s: source is already in reset state\n", __func__);
		goto ret;
	}

	err = max96724_reset_control_locked(dev, priv, i);

ret:
	mutex_unlock(&priv->lock);
	return err;
}
EXPORT_SYMBOL(max96724_reset_control);

int max96724_sdev_register(struct device *dev, struct gmsl_link_ctx *g_ctx)
{
	struct max96724 *priv = NULL;
	unsigned int i;
	int err = 0;

	if (!dev || !g_ctx || !g_ctx->s_dev) {
		dev_err(dev, "%s: invalid input params\n", __func__);
		return -EINVAL;
	}

	priv = dev_get_drvdata(dev);

	mutex_lock(&priv->lock);

	if (priv->csi_mode == MAX96724_CSI_MODE_2X4) {
		if (g_ctx->csi_mode != GMSL_CSI_1X4_MODE &&
		    g_ctx->csi_mode != GMSL_CSI_2X4_MODE) {
			dev_err(dev, "%s: csi mode not supported\n", __func__);
			err = -EINVAL;
			goto done;
		}
	} else {
		dev_err(dev, "%s: only csi 2x4 mode is supported\n", __func__);
		err = -EINVAL;
		goto done;
	}

	for (i = 0; i < priv->num_src; i++) {
		struct max96724_source_ctx *source = &priv->sources[i];

		if (source->s_dev == g_ctx->s_dev) {
			if (source->g_ctx == g_ctx)
				goto done;

			dev_err(dev,
				"%s: source %s is already registered\n",
				__func__, dev_name(g_ctx->s_dev));
			err = -EBUSY;
			goto done;
		}

		if (priv->pixel_mode && g_ctx->ser_reg == source->g_ctx->ser_reg) {
			dev_err(dev,
				"%s: serializer 0x%x is already registered\n",
				__func__, g_ctx->ser_reg);
			err = -EBUSY;
			goto done;
		}
		if (!priv->pixel_mode &&
		    g_ctx->serdes_csi_link == source->serdes_csi_link) {
			dev_err(dev,
				"%s: serdes csi link %u is already registered\n",
				__func__, g_ctx->serdes_csi_link);
			err = -EBUSY;
			goto done;
		}
	}

	if (priv->num_src >= priv->max_src ||
	    priv->num_src >= MAX96724_MAX_SOURCES) {
		dev_err(dev,
			"%s: MAX96724 inputs size exhausted\n", __func__);
		err = -ENOMEM;
		goto done;
	}

	memset(&priv->sources[priv->num_src], 0,
	       sizeof(priv->sources[priv->num_src]));
	priv->sources[priv->num_src].g_ctx = g_ctx;
	priv->sources[priv->num_src].s_dev = g_ctx->s_dev;
	priv->sources[priv->num_src].serdes_csi_link =
		g_ctx->serdes_csi_link;
	priv->num_src++;

done:
	mutex_unlock(&priv->lock);
	return err;
}
EXPORT_SYMBOL(max96724_sdev_register);

int max96724_sdev_unregister(struct device *dev, struct device *s_dev)
{
	struct max96724 *priv = NULL;
	int err = 0;
	unsigned int i = 0;

	if (!dev || !s_dev) {
		dev_err(dev, "%s: invalid input params\n", __func__);
		return -EINVAL;
	}

	priv = dev_get_drvdata(dev);
	mutex_lock(&priv->lock);

	if (priv->num_src == 0) {
		dev_dbg(dev, "%s: no source registered\n", __func__);
		goto done;
	}

	for (i = 0; i < priv->num_src; i++) {
		if (s_dev == priv->sources[i].s_dev)
			break;
	}

	if (i == priv->num_src) {
		dev_dbg(dev,
			"%s: requested device is not registered\n", __func__);
		goto done;
	}

	if (priv->sources[i].control_setup) {
		err = max96724_reset_control_locked(dev, priv, i);
		if (err)
			dev_warn(dev,
				 "%s: failed to reset source control: %d\n",
				 __func__, err);
	}

	for (; i + 1 < priv->num_src; i++)
		priv->sources[i] = priv->sources[i + 1];

	priv->num_src--;
	memset(&priv->sources[priv->num_src], 0,
	       sizeof(priv->sources[priv->num_src]));

done:
	mutex_unlock(&priv->lock);
	return err;
}
EXPORT_SYMBOL(max96724_sdev_unregister);

int max96724_get_available_pipe_id(struct device *dev, int vc_id)
{
	int i;
	int pipe_id = -ENOMEM;
	struct max96724 *priv = dev_get_drvdata(dev);

	if (!priv->pixel_mode && (vc_id < 0 || vc_id >= MAX96724_MAX_PIPES))
		return -EINVAL;

	mutex_lock(&priv->lock);
	for (i = 0; i < MAX96724_MAX_PIPES; i++) {
		if ((priv->pixel_mode || i == vc_id) && !priv->pipe[i].st_count) {
			priv->pipe[i].st_count++;
			pipe_id = i;
			break;
		}
	}
	mutex_unlock(&priv->lock);

	return pipe_id;
}
EXPORT_SYMBOL(max96724_get_available_pipe_id);

/* Caller holds priv->lock. */
static bool max96724_pipe_is_multi_vc(struct max96724 *priv, int pipe_id)
{
	unsigned int link;

	for (link = 0; link < MAX96724_MAX_LINKS; link++)
		if (priv->link_multi_vc_pipe[link] == pipe_id)
			return true;

	return false;
}

/* A MAX96717 sends all of its camera's VCs through one serializer pipe, so
 * its link keeps one deserializer pipe that every stream reuses. */
int max96724_get_multi_vc_pipe_id(struct device *dev, u32 link)
{
	struct max96724 *priv = dev_get_drvdata(dev);
	int pipe_id = -ENOSR;
	int i;

	/* A tunnel already carries every VC of its link. */
	if (!priv->pixel_mode)
		return -EOPNOTSUPP;
	if (link >= MAX96724_MAX_LINKS)
		return -EINVAL;

	mutex_lock(&priv->lock);
	if (priv->link_multi_vc_pipe[link] >= 0) {
		pipe_id = priv->link_multi_vc_pipe[link];
		goto out;
	}

	for (i = 0; i < MAX96724_MAX_PIPES; i++) {
		if (!priv->pipe[i].st_count) {
			priv->pipe[i].st_count++;
			priv->link_multi_vc_pipe[link] = i;
			pipe_id = i;
			break;
		}
	}
out:
	mutex_unlock(&priv->lock);

	return pipe_id;
}
EXPORT_SYMBOL(max96724_get_multi_vc_pipe_id);

/* Caller holds priv->lock. */
static int __max96724_bind_ser_to_dser_pipe(struct device *dev, int dser_pipe_id,
					    int ser_pipe_id, u32 link)
{
	struct max96724 *priv = dev_get_drvdata(dev);
	u16 sel_addr;
	u32 shift;
	unsigned int sel;
	int err;

	if (dser_pipe_id < 0 || dser_pipe_id >= MAX96724_MAX_PIPES ||
	    ser_pipe_id < 0 || ser_pipe_id >= MAX96724_MAX_SER_VCS ||
	    link >= MAX96724_MAX_LINKS)
		return -EINVAL;

	/* Each select register holds two pipes: <link[3:2] ser pipe[1:0]>. */
	sel_addr = MAX96724_PIPE_SEL0_ADDR + dser_pipe_id / 2;
	shift = 4 * (dser_pipe_id % 2);
	err = regmap_read(priv->regmap, sel_addr, &sel);
	if (err)
		return err;

	sel &= ~(0xF << shift);
	sel |= ((link << 2) | ser_pipe_id) << shift;

	return max96724_write_reg(dev, sel_addr, sel);
}

/* Caller holds priv->lock. The pipe stays allocated until its HW release succeeds. */
static int max96724_release_pixel_pipe(struct device *dev, int pipe_id)
{
	struct max96724 *priv = dev_get_drvdata(dev);
	unsigned int pipe_en;
	int err;

	err = regmap_read(priv->regmap, MAX96724_PIPE_EN_ADDR, &pipe_en);
	if (!err)
		err = max96724_write_reg(dev, MAX96724_PIPE_EN_ADDR,
					 pipe_en & ~BIT(pipe_id));
	if (!err)
		err = __max96724_bind_ser_to_dser_pipe(dev, pipe_id, 0, 0);
	if (!err)
		priv->pipe[pipe_id].st_count = 0;

	return err;
}

int max96724_release_pipe(struct device *dev, int pipe_id)
{
	struct max96724 *priv = dev_get_drvdata(dev);
	int err;
	int i;

	if (pipe_id < 0 || pipe_id >= MAX96724_MAX_PIPES)
		return -EINVAL;

	mutex_lock(&priv->lock);
	if (priv->pixel_mode) {
		/* A stream stop must not take its siblings' multi-VC pipe down. */
		err = max96724_pipe_is_multi_vc(priv, pipe_id) ? 0 :
		      max96724_release_pixel_pipe(dev, pipe_id);
		mutex_unlock(&priv->lock);
		return err;
	}
	priv->pipe[pipe_id].st_count = 0;
	priv->retriggered_pipe_mask &= ~BIT(pipe_id);
	for (i = 0; i < MAX96724_MAX_PIPES; i++) {
		if (priv->pipe[i].st_count)
			break;
	}
	if (i == MAX96724_MAX_PIPES) {
		priv->datapath_retriggered = false;
		priv->retriggered_pipe_mask = 0;
	}
	mutex_unlock(&priv->lock);

	return 0;
}
EXPORT_SYMBOL(max96724_release_pipe);

/*
 * The lock keeps the write off a serializer address borrowed by
 * max96724_{read,write}_slave_reg(); it is not held across the settle delay.
 */
static void max96724_reset_oneshot_link_mask(struct device *dev, u8 link_mask)
{
	struct max96724 *priv = dev_get_drvdata(dev);
	int err;

	mutex_lock(&priv->lock);
	err = max96724_write_reg(dev, MAX96724_ONESHOT_ADDR, link_mask);
	mutex_unlock(&priv->lock);
	if (!err)
		msleep(100);
}

void max96724_reset_oneshot(struct device *dev)
{
	struct max96724 *priv = dev_get_drvdata(dev);
	int err = 0;

	if (priv->pixel_mode) {
		max96724_reset_oneshot_link_mask(dev, MAX96724_ONESHOT_ALL);
		return;
	}

	mutex_lock(&priv->lock);
	priv->datapath_retriggered = false;
	priv->retriggered_pipe_mask = 0;
	err = max96724_enable_links(dev, max96724_active_links(priv), true);

	if (!err)
		err = max96724_configure_datapath(dev, false, true);
	msleep(200);
	if (!err)
		err = max96724_enable_error_channels(dev,
						     max96724_active_links(priv));
	if (err)
		dev_warn(dev, "failed to restore datapath: %d\n", err);
	else
		priv->datapath_retriggered = true;
	mutex_unlock(&priv->lock);
}
EXPORT_SYMBOL(max96724_reset_oneshot);

/* Flushes one link's pixel line buffer; a tunnel has none to flush. */
void max96724_reset_oneshot_link(struct device *dev, u32 link)
{
	struct max96724 *priv = dev_get_drvdata(dev);

	if (!priv->pixel_mode)
		return;
	if (link >= MAX96724_MAX_LINKS) {
		dev_err(dev, "%s: illegal link %u\n", __func__, link);
		return;
	}

	dev_info(dev, "link %u line-buffer flush\n", link);
	max96724_reset_oneshot_link_mask(dev, BIT(link));
}
EXPORT_SYMBOL(max96724_reset_oneshot_link);

static int __max96724_set_pipe(struct device *dev, int pipe_id,
			       u8 data_type1, u8 data_type2, u32 vc_id)
{
	struct max96724 *priv = dev_get_drvdata(dev);
	u8 en_mapping_num = 0x0F;
	u8 mapping_ctrl = MAX96724_ALL_MAP_CTRL1;
	unsigned int i;
	int err;
	struct reg_pair map_pipe_control[] = {
		{MAX96724_TX11_PIPE_X_EN_ADDR, 0x0F},
		{MAX96724_PIPE_X_SRC_0_MAP_ADDR, 0x1E},
		{MAX96724_PIPE_X_DST_0_MAP_ADDR, 0x1E},
		{MAX96724_PIPE_X_SRC_1_MAP_ADDR, 0x00},
		{MAX96724_PIPE_X_DST_1_MAP_ADDR, 0x00},
		{MAX96724_PIPE_X_SRC_2_MAP_ADDR, 0x01},
		{MAX96724_PIPE_X_DST_2_MAP_ADDR, 0x01},
		{MAX96724_PIPE_X_SRC_3_MAP_ADDR, 0x12},
		{MAX96724_PIPE_X_DST_3_MAP_ADDR, 0x12},
		{MAX96724_TX45_PIPE_X_DST_CTRL_ADDR, MAX96724_ALL_MAP_CTRL1},
		{MAX96724_TX46_PIPE_X_ADDR, MAX96724_ALL_MAP_CTRL1},
		{MAX96724_TX47_PIPE_X_ADDR, MAX96724_ALL_MAP_CTRL1},
		{MAX96724_TX48_PIPE_X_ADDR, MAX96724_ALL_MAP_CTRL1},
		{MAX96724_TX49_PIPE_X_ADDR, 0x00},
		{MAX96724_VID_RX0_P0_ADDR, MAX96724_VID_RX0_CFG_VAL},
		{MAX96724_VID_RX6_P0_ADDR, MAX96724_VID_RX6_CFG_VAL},
		{MAX96724_PIPE0_TUN_EN_ADDR, MAX96724_TUN_EN},
	};

	for (i = 0; i < 14; i++)
		map_pipe_control[i].addr += 0x40 * pipe_id;
	map_pipe_control[14].addr += MAX96724_VID_RX_STRIDE * pipe_id;
	map_pipe_control[15].addr += MAX96724_VID_RX_STRIDE * pipe_id;
	map_pipe_control[16].addr += 0x40 * pipe_id;

	if (!data_type2) {
		en_mapping_num = 0x07;
		mapping_ctrl = MAX96724_MAP3_CTRL1;
	}

	map_pipe_control[0].val = en_mapping_num;
	map_pipe_control[1].val = (vc_id << 6) | data_type1;
	map_pipe_control[2].val = (vc_id << 6) | data_type1;
	map_pipe_control[3].val = vc_id << 6;
	map_pipe_control[4].val = vc_id << 6;
	map_pipe_control[5].val = (vc_id << 6) | 0x01;
	map_pipe_control[6].val = (vc_id << 6) | 0x01;
	map_pipe_control[7].val = (vc_id << 6) | data_type2;
	map_pipe_control[8].val = (vc_id << 6) | data_type2;
	map_pipe_control[9].val = mapping_ctrl;

	err = max96724_set_registers(dev, map_pipe_control,
				     ARRAY_SIZE(map_pipe_control));
	if (!err) {
		priv->pipe[pipe_id].dt_type = data_type1;
		priv->pipe[pipe_id].dt_type2 = data_type2;
		priv->pipe[pipe_id].vc_id = vc_id;
		priv->pipe[pipe_id].map_configured = true;
	}

	return err;
}

/* MIPI_TX_EXT<n>: the VC bits above the two that a mapping slot holds. */
static u8 max96724_ext_vc(u32 src_vc, u32 dst_vc)
{
	return ((src_vc >> 2) << 5) | ((dst_vc >> 2) << 2);
}

/* Caller holds priv->lock. vc_id is the serializer VC. */
static int __max96724_set_pixel_pipe(struct device *dev, int pipe_id,
				     u8 data_type1, u8 data_type2, u32 link,
				     u32 vc_id)
{
	struct max96724 *priv = dev_get_drvdata(dev);
	u32 dser_vc = priv->vc_remap[link][vc_id];
	u8 src = (vc_id & 0x3) << 6;
	u8 dst = (dser_vc & 0x3) << 6;
	u8 ext_vc = max96724_ext_vc(vc_id, dser_vc);
	u16 ext_addr = MAX96724_MIPI_TX_EXT0_ADDR + 0x10 * pipe_id;
	u16 off = 0x40 * pipe_id;
	unsigned int pipe_en;
	int err;
	struct reg_pair map[] = {
		{MAX96724_TX11_PIPE_X_EN_ADDR + off, data_type2 ? 0x0F : 0x07},
		/* The pipe owns all 16 slots: 8..15 may still enable an earlier
		 * multi-VC mapping on this pipe. */
		{MAX96724_MIPI_TX12_ADDR(pipe_id), 0x00},
		{MAX96724_PIPE_X_SRC_0_MAP_ADDR + off, src | data_type1},
		{MAX96724_PIPE_X_DST_0_MAP_ADDR + off, dst | data_type1},
		/* frame start */
		{MAX96724_PIPE_X_SRC_1_MAP_ADDR + off, src | 0x00},
		{MAX96724_PIPE_X_DST_1_MAP_ADDR + off, dst | 0x00},
		/* frame end */
		{MAX96724_PIPE_X_SRC_2_MAP_ADDR + off, src | 0x01},
		{MAX96724_PIPE_X_DST_2_MAP_ADDR + off, dst | 0x01},
		{MAX96724_PIPE_X_SRC_3_MAP_ADDR + off, src | data_type2},
		{MAX96724_PIPE_X_DST_3_MAP_ADDR + off, dst | data_type2},
		{ext_addr + 0, ext_vc},
		{ext_addr + 1, ext_vc},
		{ext_addr + 2, ext_vc},
		{ext_addr + 3, ext_vc},
		{MAX96724_TX45_PIPE_X_DST_CTRL_ADDR + off, MAX96724_ALL_MAP_CTRL1},
		{MAX96724_VID_RX0_P0_ADDR + MAX96724_VID_RX_STRIDE * pipe_id,
		 MAX96724_VID_RX0_PIXEL_VAL},
	};

	err = max96724_set_registers(dev, map, ARRAY_SIZE(map));
	if (!err)
		err = regmap_read(priv->regmap, MAX96724_PIPE_EN_ADDR, &pipe_en);
	if (!err)
		err = max96724_write_reg(dev, MAX96724_PIPE_EN_ADDR,
					 pipe_en | BIT(pipe_id));

	return err;
}

/* Multi-VC pipe slots, as on the max96712: four per serializer VC (pixel DT,
 * frame start 0x00, frame end 0x01, embedded data), but the IMU's VC3 has no
 * embedded slot: slot 12 is VC2's RAW16 calibration. */
static const struct {
	u8 vc;
	u8 dt;
} max96724_multi_vc_slots[MAX96724_MAP_SLOTS] = {
	{0, GMSL_CSI_DT_YUV422_8}, {0, 0x00}, {0, 0x01}, {0, GMSL_CSI_DT_EMBED},
	{1, GMSL_CSI_DT_YUV422_8}, {1, 0x00}, {1, 0x01}, {1, GMSL_CSI_DT_EMBED},
	{2, GMSL_CSI_DT_YUV422_8}, {2, 0x00}, {2, 0x01}, {2, GMSL_CSI_DT_EMBED},
	{2, GMSL_CSI_DT_RAW_16},
	{3, GMSL_CSI_DT_RAW_8}, {3, 0x00}, {3, 0x01},
};

/* Caller holds priv->lock. Maps all four serializer VCs of the link. */
static int __max96724_set_multi_vc_pipe(struct device *dev, int pipe_id,
					u32 link)
{
	struct max96724 *priv = dev_get_drvdata(dev);
	u16 off = 0x40 * pipe_id;
	unsigned int pipe_en;
	unsigned int n;
	int err;

	for (n = 0; n < MAX96724_MAX_SER_VCS; n++) {
		if (priv->vc_remap[link][n] == MAX96724_VC_UNMAPPED) {
			dev_err(dev, "%s: link %u serializer vc %u unmapped\n",
				__func__, link, n);
			return -EINVAL;
		}
	}

	err = max96724_write_reg(dev, MAX96724_TX11_PIPE_X_EN_ADDR + off, 0xFF);
	err |= max96724_write_reg(dev, MAX96724_MIPI_TX12_ADDR(pipe_id), 0xFF);
	for (n = 0; !err && n < MAX96724_MAP_SLOTS; n++) {
		u8 vc = max96724_multi_vc_slots[n].vc;
		u8 dt = max96724_multi_vc_slots[n].dt;
		u8 dser_vc = priv->vc_remap[link][vc];

		err = max96724_write_reg(dev, MAX96724_MAP_SRC_ADDR(pipe_id, n),
					 ((vc & 0x3) << 6) | dt);
		err |= max96724_write_reg(dev, MAX96724_MAP_DST_ADDR(pipe_id, n),
					  ((dser_vc & 0x3) << 6) | dt);
		err |= max96724_write_reg(dev,
					  MAX96724_MIPI_TX_EXT_ADDR(pipe_id, n),
					  max96724_ext_vc(vc, dser_vc));
	}
	err |= max96724_write_reg(dev, MAX96724_TX45_PIPE_X_DST_CTRL_ADDR + off,
				  MAX96724_ALL_MAP_CTRL1);
	err |= max96724_write_reg(dev, MAX96724_TX46_PIPE_X_ADDR + off,
				  MAX96724_ALL_MAP_CTRL1);
	err |= max96724_write_reg(dev, MAX96724_TX47_PIPE_X_ADDR + off,
				  MAX96724_ALL_MAP_CTRL1);
	err |= max96724_write_reg(dev, MAX96724_TX48_PIPE_X_ADDR + off,
				  MAX96724_ALL_MAP_CTRL1);
	err |= max96724_write_reg(dev,
		MAX96724_VID_RX0_P0_ADDR + MAX96724_VID_RX_STRIDE * pipe_id,
		MAX96724_VID_RX0_PIXEL_VAL);
	if (!err)
		err = regmap_read(priv->regmap, MAX96724_PIPE_EN_ADDR, &pipe_en);
	if (!err)
		err = max96724_write_reg(dev, MAX96724_PIPE_EN_ADDR,
					 pipe_en | BIT(pipe_id));

	return err;
}

/* Caller holds priv->lock. Slots 0/4/8 follow the stream's DT; an unmapped DT
 * overflows the pipe's line memory. VC2 RAW16 keeps its own slot 12. */
static int __max96724_update_multi_vc_pipe(struct device *dev, int pipe_id,
					   u32 link, u32 vc_id, u8 data_type1)
{
	struct max96724 *priv = dev_get_drvdata(dev);
	u8 dser_vc = priv->vc_remap[link][vc_id];
	unsigned int n = 4 * vc_id;
	int err;

	if (vc_id > 2 || (vc_id == 2 && data_type1 == GMSL_CSI_DT_RAW_16))
		return 0;

	err = max96724_write_reg(dev, MAX96724_MAP_SRC_ADDR(pipe_id, n),
				 ((vc_id & 0x3) << 6) | data_type1);
	err |= max96724_write_reg(dev, MAX96724_MAP_DST_ADDR(pipe_id, n),
				  ((dser_vc & 0x3) << 6) | data_type1);

	return err;
}

void max96724_retrigger_datapath(struct device *dev)
{
	struct max96724 *priv = dev_get_drvdata(dev);
	unsigned int pipe_en = MAX96724_PIPE_EN_4;
	u8 active_mask = 0;
	u8 retrigger_mask;
	bool full_retrigger;
	unsigned int i;
	int err = 0;

	/* Only the tunnel detector needs arming against live CSI data. */
	if (priv->pixel_mode)
		return;

	mutex_lock(&priv->lock);
	for (i = 0; i < MAX96724_MAX_PIPES; i++)
		if (priv->pipe[i].st_count)
			active_mask |= BIT(i);

	if (!active_mask) {
		dev_warn(dev, "datapath retrigger requested with no active pipes\n");
		goto out;
	}

	/*
	 * reset_oneshot() restores the static datapath registers, but with no
	 * active pipe it cannot arm the tunnel detector against real CSI data.
	 * The first camera stream therefore still needs a full retrigger.
	 */
	full_retrigger = !priv->datapath_retriggered ||
			 !priv->retriggered_pipe_mask;
	retrigger_mask = active_mask & ~priv->retriggered_pipe_mask;
	if (!full_retrigger && !retrigger_mask)
		goto out;

	if (!full_retrigger && priv->retriggered_pipe_mask) {
		/*
		 * All logical pipes share one tunnel detector. Once the first
		 * stream has armed it, set_pipe() is enough for streams joining
		 * an already-live tunnel; toggling PIPE_EN would disrupt them.
		 */
		priv->retriggered_pipe_mask |= retrigger_mask;
		goto out;
	}

	/*
	 * The camera's START status becomes visible before its first CSI packet
	 * reaches the deserializer. Give the tunnel detector time to see that
	 * input before cycling the affected pipe.
	 */
	msleep(20);

	if (full_retrigger) {
		retrigger_mask = active_mask;
		err = max96724_write_reg(dev, MAX96724_PIPE_EN_ADDR, 0x00);
		msleep(20);
		if (!err)
			err = max96724_configure_datapath(dev, false, false);
	} else {
		if (regmap_read(priv->regmap, MAX96724_PIPE_EN_ADDR, &pipe_en))
			pipe_en = MAX96724_PIPE_EN_4;
		err = max96724_write_reg(dev, MAX96724_PIPE_EN_ADDR,
					 pipe_en & ~retrigger_mask);
		msleep(20);
	}

	for (i = 0; i < MAX96724_MAX_PIPES; i++) {
		struct pipe_ctx *pipe = &priv->pipe[i];

		if (!(retrigger_mask & BIT(i)) || !pipe->st_count ||
		    !pipe->map_configured)
			continue;
		err |= __max96724_set_pipe(dev, i, pipe->dt_type,
					   pipe->dt_type2, pipe->vc_id);
	}

	if (!err) {
		if (full_retrigger)
			err = max96724_write_reg(dev, MAX96724_PIPE_EN_ADDR,
						 MAX96724_PIPE_EN_4);
		else
			err = max96724_write_reg(dev, MAX96724_PIPE_EN_ADDR,
						 pipe_en | retrigger_mask);
	}

	if (err) {
		dev_warn(dev, "failed to retrigger CSI datapath: %d\n", err);
	} else {
		if (full_retrigger)
			priv->datapath_retriggered = true;
		priv->retriggered_pipe_mask |= retrigger_mask;
	}

out:
	mutex_unlock(&priv->lock);
}
EXPORT_SYMBOL(max96724_retrigger_datapath);

int max96724_init_settings(struct device *dev)
{
	int err = 0;
	int i;
	struct max96724 *priv = dev_get_drvdata(dev);

	mutex_lock(&priv->lock);

	/* A fresh dser slot owns no links yet, so drop a mask left by an earlier
	 * bind; the next External write then reprograms the generator. */
	priv->fsync_links = 0;
	priv->fsync_period = 0;

	if (priv->pixel_mode) {
		err = max96724_configure_pixel_datapath(dev);
		/* PIPE_EN is now clear, so every multi-VC mapping must be rewritten. */
		memset(priv->multi_vc_configured, 0,
		       sizeof(priv->multi_vc_configured));
		mutex_unlock(&priv->lock);
		return err;
	}

	for (i = 0; i < MAX96724_MAX_PIPES; i++)
		err |= __max96724_set_pipe(dev, i, GMSL_CSI_DT_YUV422_8,
					   GMSL_CSI_DT_EMBED, i);
	if (!err)
		err = max96724_configure_datapath(dev, true, true);

	mutex_unlock(&priv->lock);

	if (err)
		return err;

	msleep(1500);
	max96724_reset_oneshot(dev);

	return err;
}
EXPORT_SYMBOL(max96724_init_settings);

int max96724_bind_ser_to_dser_pipe(struct device *dev, int dser_pipe_id,
				   int ser_pipe_id, u32 link)
{
	struct max96724 *priv = dev_get_drvdata(dev);
	int err;

	/* Tunnel mode binds each link to its pipe in the datapath setup. */
	if (!priv->pixel_mode)
		return 0;

	mutex_lock(&priv->lock);
	err = __max96724_bind_ser_to_dser_pipe(dev, dser_pipe_id, ser_pipe_id,
					       link);
	mutex_unlock(&priv->lock);

	return err;
}
EXPORT_SYMBOL(max96724_bind_ser_to_dser_pipe);

/* pixel_mode is set once at probe, so this needs no lock. */
bool max96724_pixel_mode(struct device *dev)
{
	struct max96724 *priv = dev_get_drvdata(dev);

	return priv->pixel_mode;
}
EXPORT_SYMBOL(max96724_pixel_mode);

/* vc_remap is written once at probe, so this needs no lock. */
int max96724_get_ser_vc_id(struct device *dev, u32 link, u32 dser_vc)
{
	struct max96724 *priv = dev_get_drvdata(dev);
	unsigned int i;

	/* A tunnel carries the serializer's VCs through unchanged. */
	if (!priv->pixel_mode)
		return dser_vc;
	if (link >= MAX96724_MAX_LINKS)
		return -EINVAL;

	for (i = 0; i < MAX96724_MAX_SER_VCS; i++)
		if (priv->vc_remap[link][i] == dser_vc)
			return i;

	dev_err(dev, "link %u has no serializer VC mapped to dser VC %u\n",
		link, dser_vc);
	return -EINVAL;
}
EXPORT_SYMBOL(max96724_get_ser_vc_id);

int max96724_set_pipe(struct device *dev, int pipe_id,
		      u8 data_type1, u8 data_type2, u32 link, u32 vc_id)
{
	struct max96724 *priv = dev_get_drvdata(dev);
	int err = 0;

	if (pipe_id < 0 || pipe_id >= MAX96724_MAX_PIPES ||
	    vc_id >= MAX96724_MAX_PIPES) {
		dev_info(dev, "%s: input pipe_id: %d exceeds max96724 max pipes\n",
			 __func__, pipe_id);
		return -EINVAL;
	}

	if (priv->pixel_mode &&
	    (link >= MAX96724_MAX_LINKS ||
	     priv->vc_remap[link][vc_id] == MAX96724_VC_UNMAPPED)) {
		dev_err(dev, "%s: link %u serializer vc %u has no deserializer VC\n",
			__func__, link, vc_id);
		return -EINVAL;
	}

	dev_dbg(dev, "%s pipe_id %d, data_type1 %u, data_type2 %u, vc_id %u\n",
		__func__, pipe_id, data_type1, data_type2, vc_id);

	mutex_lock(&priv->lock);

	if (priv->pixel_mode && max96724_pipe_is_multi_vc(priv, pipe_id)) {
		if (!priv->multi_vc_configured[pipe_id]) {
			err = __max96724_set_multi_vc_pipe(dev, pipe_id, link);
			priv->multi_vc_configured[pipe_id] = !err;
		}
		if (!err)
			err = __max96724_update_multi_vc_pipe(dev, pipe_id, link,
							      vc_id, data_type1);
	} else if (priv->pixel_mode) {
		err = __max96724_set_pixel_pipe(dev, pipe_id, data_type1,
						data_type2, link, vc_id);
	} else {
		err = __max96724_set_pipe(dev, pipe_id, data_type1, data_type2,
					  vc_id);
	}

	mutex_unlock(&priv->lock);

	return err;
}
EXPORT_SYMBOL(max96724_set_pipe);

/* Internal FSYNC generator, broadcast to serializers on GPIO channel 23. */
#define MAX96724_FSYNC_0_ADDR		0x04A0	/* mode / method / enable      */
#define MAX96724_FSYNC_PER_L_ADDR	0x04A5	/* FSYNC_PERIOD[7:0]           */
#define MAX96724_FSYNC_PER_M_ADDR	0x04A6	/* FSYNC_PERIOD[15:8]          */
#define MAX96724_FSYNC_PER_H_ADDR	0x04A7	/* FSYNC_PERIOD[23:16]         */
#define MAX96724_FSYNC_15_ADDR		0x04AF	/* link select / XTAL time base*/
#define MAX96724_FSYNC_TXID_ADDR	0x04B1	/* FSYNC_TX_ID[7:3]            */

#define MAX96724_FSYNC_XTAL_HZ		25000000U
#define MAX96724_FSYNC_FPS_DEFAULT	30U
#define MAX96724_FSYNC_PERIOD_MAX	0x00FFFFFFU
#define MAX96724_FSYNC_TX_CH		23
#define MAX96724_FSYNC_15_ALL		0xCF
#define MAX96724_FSYNC_TXID_VAL		(MAX96724_FSYNC_TX_CH << 3)
#define MAX96724_FSYNC_0_ENABLE		0x04
#define MAX96724_FSYNC_0_DISABLE	0x0C

int max96724_setup_fsync(struct device *dev, u32 link, u32 fps)
{
	struct max96724 *priv = dev_get_drvdata(dev);
	struct reg_pair map[6];
	u32 period;
	int err = 0;

	if (link >= MAX96724_MAX_LINKS)
		return -EINVAL;

	if (!fps)
		fps = MAX96724_FSYNC_FPS_DEFAULT;

	/* Convert frame rate to a 24-bit period in 25MHz XTAL cycles. */
	period = MAX96724_FSYNC_XTAL_HZ / fps;
	if (!period || period > MAX96724_FSYNC_PERIOD_MAX) {
		dev_err(dev, "%s: fps %u out of range (period %u)\n",
			__func__, fps, period);
		return -EINVAL;
	}

	/* Link select + 25MHz XTAL time base (all 4 links). */
	map[0].addr = MAX96724_FSYNC_15_ADDR;
	map[0].val  = MAX96724_FSYNC_15_ALL;
	/* FSYNC period (24-bit, in XTAL cycles). */
	map[1].addr = MAX96724_FSYNC_PER_L_ADDR;
	map[1].val  = period & 0xFF;
	map[2].addr = MAX96724_FSYNC_PER_M_ADDR;
	map[2].val  = (period >> 8) & 0xFF;
	map[3].addr = MAX96724_FSYNC_PER_H_ADDR;
	map[3].val  = (period >> 16) & 0xFF;
	/* Transmit FSYNC over GMSL reverse channel 23 to all SERs. */
	map[4].addr = MAX96724_FSYNC_TXID_ADDR;
	map[4].val  = MAX96724_FSYNC_TXID_VAL;
	/* Enable internal FSYNC, manual mode (must be written last). */
	map[5].addr = MAX96724_FSYNC_0_ADDR;
	map[5].val  = MAX96724_FSYNC_0_ENABLE;

	mutex_lock(&priv->lock);

	if (!priv->fsync_links) {
		err = max96724_set_registers(dev, map, ARRAY_SIZE(map));
		if (!err)
			priv->fsync_period = period;
	} else if (period != priv->fsync_period) {
		/* Retuning now would drag the links already slaved off their rate. */
		dev_warn(dev, "%s: link %u asked %u Hz, generator stays at %u Hz\n",
			 __func__, link, fps,
			 MAX96724_FSYNC_XTAL_HZ / priv->fsync_period);
	}

	if (err) {
		dev_err(dev, "%s: FSYNC setup failed (%d)\n", __func__, err);
	} else {
		priv->fsync_links |= BIT(link);
		dev_info(dev,
			 "%s: internal FSYNC enabled (%u Hz, period %u, broadcast ch%u, links 0x%x)\n",
			 __func__, MAX96724_FSYNC_XTAL_HZ / priv->fsync_period,
			 priv->fsync_period, MAX96724_FSYNC_TX_CH,
			 priv->fsync_links);
	}

	mutex_unlock(&priv->lock);

	return err;
}
EXPORT_SYMBOL(max96724_setup_fsync);

int max96724_disable_fsync(struct device *dev, u32 link)
{
	struct max96724 *priv = dev_get_drvdata(dev);
	struct reg_pair map[] = {
		{MAX96724_FSYNC_0_ADDR, MAX96724_FSYNC_0_DISABLE},
	};
	int err = 0;

	if (link >= MAX96724_MAX_LINKS)
		return -EINVAL;

	mutex_lock(&priv->lock);

	/* One generator feeds every link, so stop it only with the last slave. */
	if (priv->fsync_links == BIT(link)) {
		err = max96724_set_registers(dev, map, ARRAY_SIZE(map));
		if (err)
			dev_err(dev, "%s: FSYNC disable failed (%d)\n",
				__func__, err);
		else
			dev_dbg(dev, "%s: internal FSYNC disabled\n", __func__);
	}

	/* Keep the link marked when the write failed: it is still running. */
	if (!err)
		priv->fsync_links &= ~BIT(link);

	mutex_unlock(&priv->lock);

	return err;
}
EXPORT_SYMBOL(max96724_disable_fsync);

static const struct of_device_id max96724_of_match[] = {
	{ .compatible = "adi,max96724", },
	{ },
};
MODULE_DEVICE_TABLE(of, max96724_of_match);

/*
 * maxim,link<N>-vc-remap = <ser_vc dser_vc>, ...; a link without a table maps
 * its VCs to themselves. Output VCs must be unique across the deserializer.
 */
static int max96724_parse_vc_remap(struct max96724 *priv,
				   struct device_node *np)
{
	struct device *dev = &priv->i2c_client->dev;
	u32 dser_vc_seen = 0;
	unsigned int link;
	int n, err, i;

	for (link = 0; link < MAX96724_MAX_LINKS; link++) {
		char prop[32];
		u32 src, dst;

		for (i = 0; i < MAX96724_MAX_SER_VCS; i++)
			priv->vc_remap[link][i] = i;

		snprintf(prop, sizeof(prop), "maxim,link%u-vc-remap", link);
		n = of_property_count_u32_elems(np, prop);
		if (n == -EINVAL)
			continue;
		if (n < 0) {
			dev_err(dev, "%s: unreadable (%d)\n", prop, n);
			return n;
		}
		if (!(priv->link_mask & BIT(link))) {
			dev_err(dev, "%s: link not enabled by link-mask 0x%x\n",
				prop, priv->link_mask);
			return -EINVAL;
		}
		if (n % MAX96724_VC_REMAP_CELLS ||
		    n > MAX96724_MAX_SER_VCS * MAX96724_VC_REMAP_CELLS) {
			dev_err(dev, "%s: %d cells, expected up to %d <ser dser> pairs\n",
				prop, n, MAX96724_MAX_SER_VCS);
			return -EINVAL;
		}

		for (i = 0; i < MAX96724_MAX_SER_VCS; i++)
			priv->vc_remap[link][i] = MAX96724_VC_UNMAPPED;
		for (i = 0; i < n; i += MAX96724_VC_REMAP_CELLS) {
			err = of_property_read_u32_index(np, prop, i, &src);
			if (!err)
				err = of_property_read_u32_index(np, prop, i + 1,
								 &dst);
			if (err) {
				dev_err(dev, "%s: read failed (%d)\n", prop, err);
				return err;
			}
			if (src >= MAX96724_MAX_SER_VCS || dst >= MAX96724_MAX_VCS) {
				dev_err(dev, "%s: illegal pair <%u %u>\n",
					prop, src, dst);
				return -EINVAL;
			}
			priv->vc_remap[link][src] = dst;
		}
	}

	for (link = 0; link < MAX96724_MAX_LINKS; link++) {
		if (!(priv->link_mask & BIT(link)))
			continue;
		for (i = 0; i < MAX96724_MAX_SER_VCS; i++) {
			u8 vc = priv->vc_remap[link][i];

			if (vc == MAX96724_VC_UNMAPPED)
				continue;
			if (dser_vc_seen & BIT(vc)) {
				dev_err(dev, "dser VC %u mapped more than once\n",
					vc);
				return -EINVAL;
			}
			dser_vc_seen |= BIT(vc);
		}
	}
	return 0;
}

static int max96724_parse_dt(struct max96724 *priv,
			     struct i2c_client *client)
{
	struct device_node *node = client->dev.of_node;
	int err = 0;
	const char *str_value;
	u32 value;
	const struct of_device_id *match;

	if (!node)
		return -EINVAL;

	match = of_match_device(max96724_of_match, &client->dev);
	if (!match) {
		dev_err(&client->dev, "Failed to find matching dt id\n");
		return -EFAULT;
	}

	/* CSI mode: "2x4" or "4x2" */
	err = of_property_read_string(node, "csi-mode", &str_value);
	if (err < 0) {
		dev_err(&client->dev, "csi-mode property not found\n");
		return err;
	}

	if (!strcmp(str_value, "2x4")) {
		priv->csi_mode = MAX96724_CSI_MODE_2X4;
		priv->lane_mp1 = MAX96724_LANE_MAP1_2X4;
	} else {
		dev_err(&client->dev, "invalid csi mode\n");
		return -EINVAL;
	}

	/* Max sources */
	err = of_property_read_u32(node, "max-src", &value);
	if (err < 0) {
		dev_err(&client->dev, "No max-src info\n");
		return err;
	}
	priv->max_src = value;
	if (!priv->max_src || priv->max_src > MAX96724_MAX_SOURCES) {
		dev_err(&client->dev, "invalid max-src %u\n", priv->max_src);
		return -EINVAL;
	}

	err = of_property_read_u32(node, "link-mask", &value);
	if (err < 0) {
		value = BIT(0);
		dev_warn(&client->dev,
			 "link-mask not specified, defaulting to 0x1\n");
	} else if (!value || value > GENMASK(MAX96724_MAX_LINKS - 1, 0)) {
		dev_err(&client->dev, "invalid link-mask 0x%x\n", value);
		return -EINVAL;
	}
	priv->link_mask = value;

	priv->pixel_mode = of_property_read_bool(node, "adi,pixel-mode");
	if (priv->pixel_mode) {
		err = max96724_parse_vc_remap(priv, node);
		if (err)
			return err;
	}

	priv->csi_lane_count = MAX96724_CSI_LANE_COUNT_DEFAULT;
	if (of_find_property(node, "csi-lane-count", NULL)) {
		err = of_property_read_u32(node, "csi-lane-count", &value);
		if (err) {
			dev_err(&client->dev, "invalid csi-lane-count property\n");
			return err;
		}
		if (value != MAX96724_CSI_LANE_COUNT_DEFAULT) {
			dev_err(&client->dev,
				"unsupported csi-lane-count %u (only %u lanes supported)\n",
				value, MAX96724_CSI_LANE_COUNT_DEFAULT);
			return -EINVAL;
		}
		priv->csi_lane_count = value;
	}
	priv->csi_lane_rate_mbps = MAX96724_CSI_LANE_RATE_DEFAULT_MBPS;
	if (of_find_property(node, "csi-lane-rate-mbps", NULL)) {
		err = of_property_read_u32(node, "csi-lane-rate-mbps", &value);
		if (err) {
			dev_err(&client->dev,
				"invalid csi-lane-rate-mbps property\n");
			return err;
		}
		if (value < MAX96724_CSI_LANE_RATE_MIN_MBPS ||
		    value > MAX96724_CSI_LANE_RATE_MAX_MBPS ||
		    value % MAX96724_CSI_LANE_RATE_STEP_MBPS) {
			dev_err(&client->dev,
				"invalid csi-lane-rate-mbps %u\n", value);
			return -EINVAL;
		}
		priv->csi_lane_rate_mbps = value;
	}

	priv->reset_gpio = devm_gpiod_get_optional(&client->dev, "reset",
						   GPIOD_OUT_LOW);
	if (IS_ERR(priv->reset_gpio))
		return dev_err_probe(&client->dev, PTR_ERR(priv->reset_gpio),
				     "failed to get reset GPIO\n");

	/* GMSL link speed from DT: 3 or 6 (Gbps) */
	err = of_property_read_u32(node, "gmsl-link-speed", &value);
	if (err < 0) {
		/* Default to 3 Gbps if not specified */
		priv->link_speed = 3;
		dev_info(&client->dev,
			 "gmsl-link-speed not specified, defaulting to 3 Gbps\n");
	} else {
		if (value != 3 && value != 6) {
			dev_err(&client->dev,
				"invalid gmsl-link-speed %d (must be 3 or 6)\n",
				value);
			return -EINVAL;
		}
		priv->link_speed = value;
	}

	priv->vdd_cam_1v2 = devm_regulator_get_optional(&client->dev,
							"vdd_cam_1v2");
	if (IS_ERR(priv->vdd_cam_1v2)) {
		err = PTR_ERR(priv->vdd_cam_1v2);
		priv->vdd_cam_1v2 = NULL;
		if (err != -ENODEV)
			return dev_err_probe(&client->dev, err,
					     "failed to get vdd_cam_1v2\n");
	}

	return 0;
}

static struct regmap_config max96724_regmap_config = {
	.reg_bits = 16,
	.val_bits = 8,
	.cache_type = REGCACHE_NONE,
};

#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 3, 0)
static int max96724_probe(struct i2c_client *client)
#else
static int max96724_probe(struct i2c_client *client,
			  const struct i2c_device_id *id)
#endif
{
	struct max96724 *priv;
	int err = 0;

	dev_info(&client->dev,
		 "[MAX96724]: probing Quad GMSL2 Deserializer\n");

	priv = devm_kzalloc(&client->dev, sizeof(*priv), GFP_KERNEL);
	if (!priv)
		return -ENOMEM;

	priv->i2c_client = client;
	priv->regmap = devm_regmap_init_i2c(priv->i2c_client,
					    &max96724_regmap_config);
	if (IS_ERR(priv->regmap)) {
		dev_err(&client->dev,
			"regmap init failed: %ld\n", PTR_ERR(priv->regmap));
		return -ENODEV;
	}

	err = max96724_parse_dt(priv, client);
	if (err) {
		dev_err(&client->dev, "unable to parse dt\n");
		return -EFAULT;
	}

	max96724_pipes_reset(priv);

	mutex_init(&priv->lock);

	dev_set_drvdata(&client->dev, priv);

	dev_info(&client->dev,
		 "%s: success (%s mode, link_speed=%d Gbps, max_src=%d, link_mask=0x%x)\n",
		 __func__, priv->pixel_mode ? "pixel" : "tunnel",
		 priv->link_speed, priv->max_src, priv->link_mask);

	return err;
}

#if LINUX_VERSION_CODE < KERNEL_VERSION(6, 8, 12)
static int max96724_remove(struct i2c_client *client)
#else
static void max96724_remove(struct i2c_client *client)
#endif
{
	struct max96724 *priv = dev_get_drvdata(&client->dev);

	/* All logical power users share one regulator enable owned by this bind. */
	mutex_lock(&priv->lock);
	if (priv->pw_ref) {
		priv->pw_ref = 1;
		max96724_power_off_locked(priv);
	}
	mutex_unlock(&priv->lock);
	mutex_destroy(&priv->lock);

#if LINUX_VERSION_CODE < KERNEL_VERSION(6, 8, 12)
	return 0;
#endif
}

static const struct i2c_device_id max96724_id[] = {
	{ "max96724", 0 },
	{ },
};

MODULE_DEVICE_TABLE(i2c, max96724_id);

static struct i2c_driver max96724_i2c_driver = {
	.driver = {
		.name = "max96724",
		.owner = THIS_MODULE,
		.of_match_table = of_match_ptr(max96724_of_match),
	},
	.probe = max96724_probe,
	.remove = max96724_remove,
	.id_table = max96724_id,
};

module_i2c_driver(max96724_i2c_driver);

MODULE_DESCRIPTION("Quad GMSL2 Deserializer driver max96724");
MODULE_AUTHOR("RealSense AI");
MODULE_LICENSE("GPL v2");
