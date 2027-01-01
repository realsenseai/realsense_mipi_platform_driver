// SPDX-License-Identifier: GPL-2.0
// Copyright (c) 2026 RealSense, Inc.
/*
 * d4xx_main.c - Intel(R) RealSense(TM) D4XX camera driver
 *
 * Copyright (c) 2017-2023, INTEL CORPORATION.  All rights reserved.
 *
 * This program is free software; you can redistribute it and/or modify it
 * under the terms and conditions of the GNU General Public License,
 * version 2, as published by the Free Software Foundation.
 *
 * This program is distributed in the hope it will be useful, but WITHOUT
 * ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or
 * FITNESS FOR A PARTICULAR PURPOSE.  See the GNU General Public License for
 * more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program.  If not, see <http://www.gnu.org/licenses/>.
 */

#include <linux/bitops.h>
#include <linux/delay.h>
#include <linux/gpio.h>
#include <linux/i2c.h>
#include <linux/kernel.h>
#include <linux/media.h>
#include <linux/module.h>
#include <linux/of_gpio.h>
#include <linux/regmap.h>
#include <linux/regulator/consumer.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/videodev2.h>
#include <linux/version.h>
#include <linux/mutex.h>
#include <linux/rwsem.h>
#include <media/media-entity.h>
#include <media/v4l2-ctrls.h>
#include <media/v4l2-device.h>
#include <media/v4l2-subdev.h>
#include <media/v4l2-mediabus.h>

#include <linux/list.h>		/* list_for_each_entry() over a handler's ctrl_refs */
#include "d4xx.h"
#ifdef CONFIG_TEGRA_CAMERA_PLATFORM
#include <media/mc_common.h>	/* TEGRA_CHANNEL_CMD_REFRESH_CTRLS */
#endif

#ifdef CONFIG_VIDEO_D4XX_SERDES
/* Deserializer interface structure for abstraction */
struct dser_interface {
	int (*set_i2c_fast_plus_mode)(struct device *dev, u32 link, bool enable);
	/* Pipeline management. */
	int (*get_available_pipe_id)(struct device *dev, int vc_id);
	/* Reverse the link's VC map, the same VC where nothing is remapped:
	 * Optional - NULL means the same VC too */
	int (*get_ser_vc_id)(struct device *dev, u32 link, u32 dser_vc);
	/* Forward it, serializer VC to deserializer VC: Optional - NULL, and a
	 * node serving every stream counts up from its vc-id instead */
	int (*get_dser_vc_id)(struct device *dev, u32 link, u32 ser_vc);
	/* Allocate/return a sticky multi-VC pipe for a link. Used for MAX96717
	 * serializers, which funnel all of a camera's VCs through one pipe.
	 * Optional - NULL, or -EOPNOTSUPP in a mode without one (max96724
	 * tunnel), and the stream takes a pipe of its own. */
	int (*get_multi_vc_pipe_id)(struct device *dev, u32 link);
	/* Optional: the link mode of a deserializer that has both (max96724). */
	bool (*pixel_mode)(struct device *dev);
	int (*bind_ser_to_dser_pipe)(struct device *dev, int dser_pipe_id, int ser_pipe_id,
				     u32 link);

	int (*set_pipe)(struct device *dev, int pipe_id, u8 data_type1, u8 data_type2,
			u32 link, u32 vc_id);
	int (*release_pipe)(struct device *dev, int pipe_id);
	void (*reset_oneshot)(struct device *dev);
	/* Flush one link's pixel line buffer, after a camera HW reset and on
	 * link cold bring-up; NULL if the deser leaves no stale buffer
	 * (max9296), a no-op in a mode without one (max96724 tunnel).
	 * Must not be called while the link has live streams.
	 */
	void (*reset_oneshot_link)(struct device *dev, u32 link);
	void (*retrigger_datapath)(struct device *dev);

	/* Setup and control */
	int (*setup_link)(struct device *dev, struct device *s_dev);
	int (*setup_control)(struct device *dev, struct device *s_dev);
	int (*reset_control)(struct device *dev, struct device *s_dev);
	int (*recover_link)(struct device *dev, struct device *ser_dev, u32 link);
	/* Slave/release one link to the deserializer's own FSYNC generator.
	 * The generator is shared, so it stops with the last slaved link. */
	int (*setup_fsync)(struct device *dev, u32 link, u32 fps);
	int (*disable_fsync)(struct device *dev, u32 link);

	/* Device registration */
	int (*sdev_register)(struct device *dev, struct gmsl_link_ctx *g_ctx);
	int (*sdev_unregister)(struct device *dev, struct device *s_dev);

	/* Power management */
	int (*power_on)(struct device *dev);
	void (*power_off)(struct device *dev);
	int (*init_settings)(struct device *dev);

	/* Identification */
	const char *name;
};

/* Serializer interface structure for abstraction */
struct ser_interface {
	int (*set_i2c_fast_plus_mode)(struct device *dev, bool enable);
	/* Pipeline management */
	int (*set_pipe)(struct device *dev, int pipe_id, u8 data_type1, u8 data_type2, u32 vc_id);
	/* Notify serializer a stream stopped; re-arms MIPI RX on last stop.
	 * Optional - NULL if the serializer does not need it. */
	int (*stream_stop)(struct device *dev, u32 vc_id);

	/* Setup and control */
	int (*setup_control)(struct device *dev);
	int (*reset_control)(struct device *dev);
	/* 0 while the camera I2C translation is intact, else an errno.
	 * Optional - NULL if the serializer is not reset with the camera. */
	int (*check_control)(struct device *dev);
	int (*init_settings)(struct device *dev);

	/* Device pairing */
	int (*sdev_pair)(struct device *dev, struct gmsl_link_ctx *g_ctx);
	int (*sdev_unpair)(struct device *dev, struct device *s_dev);

	/* GPIO tunneling (external frame sync) */
	int (*enable_gpio_tunneling)(struct device *dev);
	int (*disable_gpio_tunneling)(struct device *dev);
	/* External-sync input MFPs (-1 = none), set before the two calls above.
	 * Optional - NULL if the serializer has fixed sync pins. */
	int (*set_sync_mfps)(struct device *dev, int mfp_a, int mfp_b);

	/* Identification */
	const char *name;
};

#endif

/* D40x FW CSI-PT mode selector for the OV9782 (not a MIPI wire DT). */
#define DS5_FW_CSI_PT	0x2E

/* FW tokens that ask for the 16-bit depth formats. Not MIPI wire DTs: both are
 * transmitted as YUV422-8, because Tegra VI throttles a user-defined DT.
 */
#define DS5_FW_DT_Z16	0x31
#define DS5_FW_DT_R8L8	0x32

//#define DS5_DRIVER_NAME "DS5 RealSense camera driver"
#define DS5_DRIVER_NAME "d4xx"
#define DS5_DRIVER_NAME_AWG "d4xx-awg"
#define DS5_DRIVER_NAME_ASR "d4xx-asr"
#define DS5_DRIVER_NAME_CLASS "d4xx-class"
#define DS5_DRIVER_NAME_DFU "d4xx-dfu"

#define DS5_MIPI_SUPPORT_LINES		0x0300
#define DS5_MIPI_SUPPORT_PHY		0x0304
#define DS5_MIPI_DATARATE_MIN		0x0308
#define DS5_MIPI_DATARATE_MAX		0x030A
#define DS5_FW_VERSION			0x030C
#define DS5_FW_BUILD			0x030E
#define DS5_DEVICE_TYPE			0x0310
#define DS5_DEVICE_TYPE_D58X		9
#define DS5_DEVICE_TYPE_D40X		8
#define DS5_DEVICE_TYPE_D41X		7
#define DS5_DEVICE_TYPE_D45X		6
#define DS5_DEVICE_TYPE_D43X		5
#define DS5_DEVICE_TYPE_UNKNOWN		0

/*
 * FW version major byte identifies the family in recovery, where DEVICE_TYPE
 * (0x0310) is not served: D58x reports 7 or 8, D4xx reports 5.
 */
#define DS5_D58X_FW_MAJOR_MIN		7
#define DS5_D58X_FW_MAJOR_MAX		8

/* GVD response payload size per product line */
#define DS5_GVD_LEN_D4XX		276
#define DS5_GVD_LEN_D5XX		606
#define D585_GVD_PID_OFFSET		18
#define D585F_PID			0x0C06
#define D585_2C_PROTO_PID		0x0C07
#define D585_3C_PROTO_PID		0x0C08

/* max96717 MFPs that receive the external sync */
#define SER_SYNC_MFP_NONE		(-1)
#define D585_PROTO_SYNC_MFP		0	/* HKR GP_40 */
#define D585_SYNC_MFP_A			3	/* HKR GP_52 */
#define D585_SYNC_MFP_B			4	/* HKR GP_75 */

#define DS5_MIPI_LANE_NUMS		0x0400
#define DS5_MIPI_LANE_DATARATE		0x0402
#define DS5_MIPI_SERDES_PIXEL_MODE	0x0404
#define DS5_MIPI_CONF_STATUS		0x0500

#define DS5_START_STOP_STREAM		0x1000
#define DS5_DEPTH_STREAM_STATUS		0x1004
#define DS5_RGB_STREAM_STATUS		0x1008
#define DS5_IMU_STREAM_STATUS		0x100C
#define DS5_IR_STREAM_STATUS		0x1014

#define DS5_STREAM_STOP			0x100
#define DS5_STREAM_START		0x200
#define DS5_STREAM_IDLE			0x1
#define DS5_STREAM_STREAMING		0x2

#define DS5_DEPTH_STREAM_DT		 0x4000
#define DS5_DEPTH_STREAM_MD		 0x4002
#define DS5_DEPTH_RES_WIDTH		 0x4004
#define DS5_DEPTH_RES_HEIGHT	 0x4008
#define DS5_DEPTH_FPS			 0x400C
#define DS5_DEPTH_OVERRIDE		 0x401C

#define DS5_RGB_STREAM_DT		0x4020
#define DS5_RGB_STREAM_MD		0x4022
#define DS5_RGB_RES_WIDTH		0x4024
#define DS5_RGB_RES_HEIGHT		0x4028
#define DS5_RGB_FPS				0x402C
#define DS5_RGB_OVERRIDE		0x403C

/* SerDes startup I2C readiness polling (defer probe if not responsive) */
#define DS5_SERDES_STARTUP_TIMEOUT_MS 2000
#define DS5_SERDES_STARTUP_RETRY_DELAY_MS 100

#define DS5_IMU_STREAM_DT		0x4040
#define DS5_IMU_STREAM_MD		0x4042
#define DS5_IMU_RES_WIDTH		0x4044
#define DS5_IMU_RES_HEIGHT		0x4048
#define DS5_IMU_FPS				0x404C

#define DS5_IR_STREAM_DT		0x4080
#define DS5_IR_STREAM_MD		0x4082
#define DS5_IR_RES_WIDTH		0x4084
#define DS5_IR_RES_HEIGHT		0x4088
#define DS5_IR_FPS				0x408C
#define DS5_IR_OVERRIDE			0x409C

#define DS5_DEPTH_CONTROL_BASE		0x4100
#define DS5_RGB_CONTROL_BASE		0x4200
#define DS5_MANUAL_EXPOSURE_LSB		0x0000
#define DS5_MANUAL_EXPOSURE_MSB		0x0002
#define DS5_MANUAL_GAIN			0x0004
#define DS5_LASER_POWER			0x0008
#define DS5_AUTO_EXPOSURE_MODE		0x000C
#define DS5_EXPOSURE_ROI_TOP		0x0010
#define DS5_EXPOSURE_ROI_LEFT		0x0014
#define DS5_EXPOSURE_ROI_BOTTOM		0x0018
#define DS5_EXPOSURE_ROI_RIGHT		0x001C
#define DS5_VISUAL_PRESET		0x0020
#define DS5_MANUAL_LASER_POWER		0x0024
#define DS5_PWM_FREQUENCY		0x0028
#define DS5_CAMERA_SYNC_MODE		0x002C
#define DS5_READOUT_SHAPING		0x0030  /* depth-only; FW value is % of HTS-extended readout shaping (0-100) */

/* D4xx RGB-only control offsets relative to DS5_RGB_CONTROL_BASE (0x4200).
 * These overlap numerically with depth-block offsets (laser power, AE ROI),
 * but the is_rgb / is_depth guards in ds5_s_ctrl()/ds5_g_volatile_ctrl()
 * keep the per-sensor interpretations disjoint.
 */
#define DS5_RGB_AE_PRIORITY		0x0008
#define DS5_RGB_SATURATION		0x0010
#define DS5_RGB_SHARPNESS		0x0014
#define DS5_RGB_WHITE_BALANCE_TEMP	0x0018
#define DS5_RGB_AUTO_WHITE_BALANCE	0x001C
#define DS5_RGB_POWER_LINE_FREQ		0x0020
#define DS5_RGB_BRIGHTNESS		0x0024
#define DS5_RGB_CONTRAST		0x0028
#define DS5_RGB_GAMMA			0x002C

/* Telemetry offsets relative to DS5_DEPTH_CONTROL_BASE (temperatures: D58x only).
 * DS5_SOC_PVT_TEMPERATURE overlaps the D4xx readout-shaping offset, so
 * ds5_ctrl_init() registers exactly one interpretation per detected SKU.
 */
#define DS5_SOC_PVT_TEMPERATURE		0x0030
#define DS5_OHM_TEMPERATURE		0x0034
#define DS5_PROJECTOR_TEMPERATURE	0x0038
/* Read-to-clear on D58x and on D4xx FW >= DS5_FW_ERROR_CODE_MIN. */
#define DS5_ERROR_CODE			0x003C

#define DS5_FW_VER(major, minor, patch) \
	((u32)(major) << 16 | (u32)(minor) << 8 | (patch))
/* Older D4xx FW answers DS5_ERROR_CODE with the manual-exposure register. */
#define DS5_FW_ERROR_CODE_MIN		DS5_FW_VER(5, 17, 6)

/* D58x RGB controls use a separate extension window. The same offsets in the
 * depth block carry temperature and error telemetry.
 */
#define D58X_RGB_SATURATION		0x0030
#define D58X_RGB_SHARPNESS		0x0032
#define D58X_RGB_WHITE_BALANCE_TEMP	0x0034
#define D58X_RGB_HUE			0x0036
#define D58X_RGB_AUTO_WHITE_BALANCE	0x0038
#define D58X_RGB_POWER_LINE_FREQ		0x003A
#define D58X_RGB_AE_PRIORITY		0x003C

#define DS5_DEPTH_CONFIG_STATUS		0x4800
#define DS5_RGB_CONFIG_STATUS		0x4802
#define DS5_IMU_CONFIG_STATUS		0x4804
#define DS5_IR_CONFIG_STATUS		0x4808

#define DS5_STATUS_STREAMING		0x1
#define DS5_STATUS_INVALID_DT		0x2
#define DS5_STATUS_INVALID_RES		0x4
#define DS5_STATUS_INVALID_FPS		0x8

#define MIPI_LANE_RATE_DS5			1254
#define MIPI_LANE_RATE_HKR			1200

#define MAX_DEPTH_EXP			200000
#define MAX_RGB_EXP			10000
#define DEF_DEPTH_EXP			33000
#define DEF_RGB_EXP			1660

#define DS5_N_CONTROLS			8

#define DS5_MAX_STREAMS	4
/* Room for any camera's embedded metadata line, as the Tegra VI's 255 B: a CAMSS
 * RDI writes the line as it arrives and a narrower format hides its tail. */
#define DS5_METADATA_BUFSIZE	255
#define DS5_MAX_GMSL_LINKS	4
/* No "maxim,gmsl-link-id" on the serializer node: derive it the old way. */
#define DS5_GMSL_LINK_UNSET	0xFFFFFFFFu

#define PIPE_NOT_CONFIGURED	-1

#define DFU_WAIT_RET_LEN 6
#define DFU_STATUS_DOWNGRADE_LOCKED 9

/*
 * Deadline for the D58x manifest wait; the manifest can legitimately take
 * up to ~90 s, so the bound is generous and only guards against a device
 * stuck in an intermediate manifest state.
 */
#define DFU_MANIFEST_TIMEOUT_MS 180000

#define DS5_START_POLL_TIME	10
#define DS5_START_MAX_TIME	2000
#define DS5_START_MAX_COUNT	(DS5_START_MAX_TIME / DS5_START_POLL_TIME)
/* Existing SDK Prepare Flash Download command; SET has no paired GET. */
#define DS5_HWMC_PFD_OPCODE	0x3b
/*
 * RSDEV-12089: max wall-clock to wait for an HWMC command to complete. Must cover
 * a worst-case low-fps stream re-arm (ds5_stream_set, bounded by
 * DS5_START_MAX_TIME) that monopolises the shared I2C bus while an HWMC is in
 * flight; a shorter budget makes the HWMC falsely time out (-110 to the host).
 */
#define DS5_HWMC_MAX_TIME	2000
/* RSDEV-17228: tries for a command the firmware reports as DS5_HWMC_ERR_NOT_RUN */
#define DS5_HWMC_MAX_TRIES	10
#define MAX_DS5_CONFIG_RETRIES	5

/* I2C retry configuration */
#define DS5_I2C_RETRY_COUNT	5
#define DS5_I2C_LOGGED_RETRIES	(DS5_I2C_RETRY_COUNT - 1)
#define DS5_I2C_RETRY_DELAY_US	5000
#define DS5_DFU_DOWNLOAD_RETRY_MS	250

/* DFU definition section */
#define DFU_MAGIC_NUMBER "/0x01/0x02/0x03/0x04"
#define DFU_BLOCK_SIZE 1024
#ifdef CONFIG_TEGRA_CAMERA_PLATFORM
#define DFU_I2C_STANDARD_MODE		100000
#define DFU_I2C_FAST_MODE			400000
#define DFU_I2C_BUS_CLK_RATE		DFU_I2C_FAST_MODE
#define D585_DFU_I2C_RATE		980000
#endif
#define ds5_read_with_check(state, addr, val) {\
	if (ds5_read(state, addr, val))	\
		return -EINVAL; }
#define ds5_raw_read_with_check(state, addr, buf, size)	{\
	if (ds5_raw_read(state, addr, buf, size))	\
		return -EINVAL; }
#define ds5_write_with_check(state, addr, val) {\
	if (ds5_write(state, addr, val))	\
		return -EINVAL; }
#define ds5_raw_write_with_check(state, addr, buf, size) {\
	if (ds5_raw_write(state, addr, buf, size)) \
		return -EINVAL; }

struct hwm_cmd {
	u16 header;
	u16 magic_word;
	u32 opcode;
	u32 param1;
	u32 param2;
	u32 param3;
	u32 param4;
	unsigned char Data[];
};

static const struct hwm_cmd cmd_switch_to_dfu = {
	.header = 0x14,
	.magic_word = 0xCDAB,
	.opcode = 0x1e,
	.param1 = 0x01,
};

enum table_id {
	COEF_CALIBRATION_ID = 0x19,
	DEPTH_CALIBRATION_ID = 0x1f,
	RGB_CALIBRATION_ID = 0x20,
	IMU_CALIBRATION_ID = 0x22
} table_id_t;

static const struct hwm_cmd get_calib_data = {
	.header = 0x14,
	.magic_word = 0xCDAB,
	.opcode = 0x15,
	.param1 = 0x00,	//table_id
};

static const struct hwm_cmd set_calib_data = {
	.header = 0x0114,
	.magic_word = 0xCDAB,
	.opcode = 0x62,
	.param1 = 0x00,	//table_id
	.param2 = 0x02,	//region
};

static const struct hwm_cmd gvd = {
	.header = 0x14,
	.magic_word = 0xCDAB,
	.opcode = 0x10,
};

static const struct hwm_cmd set_ae_roi = {
	.header = 0x14,
	.magic_word = 0xCDAB,
	.opcode = 0x44,
};

static const struct hwm_cmd get_ae_roi = {
	.header = 0x014,
	.magic_word = 0xCDAB,
	.opcode = 0x45,
};

static const struct hwm_cmd set_ae_setpoint = {
	.header = 0x18,
	.magic_word = 0xCDAB,
	.opcode = 0x2B,
	.param1 = 0xa, // AE control
};

static const struct hwm_cmd get_ae_setpoint = {
	.header = 0x014,
	.magic_word = 0xCDAB,
	.opcode = 0x2C,
	.param1 = 0xa, // AE control
	.param2 = 0, // get current
};

static const struct hwm_cmd set_ae_type = {
	.header = 0x14,
	.magic_word = 0xCDAB,
	.opcode = 0x87,	// SETAETYPE - AE algo selector passed in param1
};

static const struct hwm_cmd get_ae_type = {
	.header = 0x014,
	.magic_word = 0xCDAB,
	.opcode = 0x88,	// GETAETYPE - returns ETAeType (0=Legacy, 1=V2)
};

static const struct hwm_cmd erb = {
	.header = 0x14,
	.magic_word = 0xCDAB,
	.opcode = 0x17,
};

static const struct hwm_cmd ewb = {
	.header = 0x14,
	.magic_word = 0xCDAB,
	.opcode = 0x18,
};

static const struct hwm_cmd cmd_hw_reset = {
	.header = 0x14,
	.magic_word = 0xCDAB,
	.opcode = 0x20,  /* HW reset opcode */
};

static const struct hwm_cmd log_prepare = {
	.header = 0x014,
	.magic_word = 0xCDAB,
	.opcode = 0xf,
	.param1 = 0x400, .param2 = 0, .param3 = 0, .param4 = 0,
};
struct __fw_status {
	uint32_t	spare1;
	uint32_t	FW_lastVersion;
	uint32_t	FW_highestVersion;
	uint16_t	FW_DownloadStatus;
	uint16_t	DFU_isLocked;
	uint16_t	DFU_version;
	uint8_t		ivcamSerialNum[8];
	uint8_t		spare2[42];
};

/*************************/

struct ds5_variant {
	const struct ds5_format *formats;
	unsigned int n_formats;
};

enum {
	DS5_DS5U,
	DS5_ASR,
	DS5_AWG,
};

#ifdef CONFIG_VIDEO_D4XX_SERDES
static DEFINE_MUTEX(serdes_lock__);
static bool ds5_slots_inited;

#define MAX_DSER_NUM 4
struct dser_control {
	/* All fields are protected by serdes_lock__. */
	struct device *dser_dev;
	bool powered;
	unsigned int users;
	unsigned int teardown_users;
};
static struct dser_control dser_inited[MAX_DSER_NUM];

#define MAX_DS5_NUM (MAX_DSER_NUM * 4) /* assuming max 4 DS5 cameras per deserializer (true for max96712) */
static struct ds5_dev ds5_inited[MAX_DS5_NUM];

static void ds5_init_global_slots_once(void)
{
	int i;

	if (ds5_slots_inited) {
		return;
	}

	for (i = 0; i < MAX_DS5_NUM; i++) {
		mutex_init(&ds5_inited[i].lock);
		mutex_init(&ds5_inited[i].hwmc_lock);
	}

	ds5_slots_inited = true;
}

static inline atomic_t *ds5_get_reset_gen(struct ds5 *state)
{
	return &state->ds5_dev->reset_gen;
}

/* MAX9296 deserializer interface implementation */
static const struct dser_interface max9296_interface = {
	.get_available_pipe_id = max9296_get_available_pipe_id,
	.get_ser_vc_id = max9296_get_ser_vc_id,
	.get_dser_vc_id = max9296_get_dser_vc_id,
	.bind_ser_to_dser_pipe = max9296_bind_ser_to_dser_pipe,
	.set_pipe = max9296_set_pipe,
	.release_pipe = max9296_release_pipe,
	.reset_oneshot = max9296_reset_oneshot,
	.setup_link = max9296_setup_link,
	.setup_control = max9296_setup_control,
	.reset_control = max9296_reset_control,
	.sdev_register = max9296_sdev_register,
	.sdev_unregister = max9296_sdev_unregister,
	.power_on = max9296_power_on,
	.power_off = max9296_power_off,
	.init_settings = max9296_init_settings,
	.name = "max9296",
};

#ifdef D4XX_HAVE_MAX96712
/* MAX96712 deserializer interface implementation */
static const struct dser_interface max96712_interface = {
	.set_i2c_fast_plus_mode = max96712_set_i2c_fast_plus_mode,
	.get_available_pipe_id = max96712_get_available_pipe_id,
	.get_ser_vc_id = max96712_get_ser_vc_id,
	.get_multi_vc_pipe_id = max96712_get_multi_vc_pipe_id,
	.bind_ser_to_dser_pipe = max96712_bind_ser_to_dser_pipe,
	.set_pipe = max96712_set_pipe,
	.release_pipe = max96712_release_pipe,
	.reset_oneshot = max96712_reset_oneshot,
	.reset_oneshot_link = max96712_reset_oneshot_link,
	.setup_link = max96712_setup_link,
	.setup_control = max96712_setup_control,
	.reset_control = max96712_reset_control,
	.recover_link = max96712_recover_link,
	.setup_fsync = max96712_setup_fsync,
	.disable_fsync = max96712_disable_fsync,
	.sdev_register = max96712_sdev_register,
	.sdev_unregister = max96712_sdev_unregister,
	.power_on = max96712_power_on,
	.power_off = max96712_power_off,
	.init_settings = max96712_init_settings,
	.name = "max96712",
};
#endif /* D4XX_HAVE_MAX96712 */

#ifdef D4XX_HAVE_MAX96724
static const struct dser_interface max96724_interface = {
	.set_i2c_fast_plus_mode = max96724_set_i2c_fast_plus_mode,
	.get_available_pipe_id = max96724_get_available_pipe_id,
	.get_ser_vc_id = max96724_get_ser_vc_id,
	.get_multi_vc_pipe_id = max96724_get_multi_vc_pipe_id,
	.pixel_mode = max96724_pixel_mode,
	.bind_ser_to_dser_pipe = max96724_bind_ser_to_dser_pipe,
	.set_pipe = max96724_set_pipe,
	.release_pipe = max96724_release_pipe,
	.reset_oneshot = max96724_reset_oneshot,
	.reset_oneshot_link = max96724_reset_oneshot_link,
	.retrigger_datapath = max96724_retrigger_datapath,
	.setup_link = max96724_setup_link,
	.setup_control = max96724_setup_control,
	.reset_control = max96724_reset_control,
	.recover_link = max96724_recover_link,
	.setup_fsync = max96724_setup_fsync,
	.disable_fsync = max96724_disable_fsync,
	.sdev_register = max96724_sdev_register,
	.sdev_unregister = max96724_sdev_unregister,
	.power_on = max96724_power_on,
	.power_off = max96724_power_off,
	.init_settings = max96724_init_settings,
	.name = "max96724",
};
#endif /* D4XX_HAVE_MAX96724 */

/* MAX9295 serializer interface implementation */
static const struct ser_interface max9295_interface = {
	.set_pipe = max9295_set_pipe,
	.setup_control = max9295_setup_control,
	.reset_control = max9295_reset_control,
	.init_settings = max9295_init_settings,
	.sdev_pair = max9295_sdev_pair,
	.sdev_unpair = max9295_sdev_unpair,
	.enable_gpio_tunneling = max9295_enable_gpio_tunneling,
	.disable_gpio_tunneling = max9295_disable_gpio_tunneling,
	.name = "max9295",
};

#ifdef D4XX_HAVE_MAX96717
/* MAX96717 serializer interface implementation */
static const struct ser_interface max96717_interface = {
	.set_i2c_fast_plus_mode = max96717_set_i2c_fast_plus_mode,
	.set_pipe = max96717_set_pipe,
	.stream_stop = max96717_stream_stop,
	.setup_control = max96717_setup_control,
	.reset_control = max96717_reset_control,
	.check_control = max96717_check_control,
	.init_settings = max96717_init_settings,
	.sdev_pair = max96717_sdev_pair,
	.sdev_unpair = max96717_sdev_unpair,
	.enable_gpio_tunneling = max96717_enable_gpio_tunneling,
	.disable_gpio_tunneling = max96717_disable_gpio_tunneling,
	.set_sync_mfps = max96717_set_sync_mfps,
	.name = "max96717",
};
#endif /* D4XX_HAVE_MAX96717 */
/* Max96717 only has one pipe, and its ID is 2 */
#define MAX96717_PIPE_ID 2

/* Which SerDes a camera sits behind. Predicates rather than open-coded ops
 * comparisons, so a build that leaves a driver out needs no #ifdef at the
 * dozen call sites - an absent part simply never matches.
 */
static inline bool ds5_dser_is_max9296(const struct ds5 *state)
{
	return state->dser_ops == &max9296_interface;
}

static inline bool ds5_dser_is_max96712(const struct ds5 *state)
{
#ifdef D4XX_HAVE_MAX96712
	return state->dser_ops == &max96712_interface;
#else
	return false;
#endif
}

static inline bool ds5_dser_is_max96724(const struct ds5 *state)
{
#ifdef D4XX_HAVE_MAX96724
	return state->dser_ops == &max96724_interface;
#else
	return false;
#endif
}

static inline bool ds5_ser_is_max96717(const struct ds5 *state)
{
#ifdef D4XX_HAVE_MAX96717
	return state->ser_ops == &max96717_interface;
#else
	return false;
#endif
}

#else /* !CONFIG_VIDEO_D4XX_SERDES */

static atomic_t ds5_reset_gen = ATOMIC_INIT(0);
static inline atomic_t *ds5_get_reset_gen(struct ds5 *state)
{
	return &ds5_reset_gen;
}

#define MAX_DS5_NUM (1) /* assuming max 1 DS5 camera with RDK(?) */
static struct ds5_dev ds5_inited[MAX_DS5_NUM];
static bool ds5_slots_inited;
static DEFINE_MUTEX(ds5_slots_lock__);

static void ds5_init_global_slots_once(void)
{
	mutex_lock(&ds5_slots_lock__);
	if (!ds5_slots_inited) {
		mutex_init(&ds5_inited[0].lock);
		mutex_init(&ds5_inited[0].hwmc_lock);
		ds5_slots_inited = true;
	}
	mutex_unlock(&ds5_slots_lock__);
}

#endif /* !CONFIG_VIDEO_D4XX_SERDES */

static inline u16 ds5_dev_type(struct ds5 *state, u16 dev_type)
{
	if (dev_type == 0 && state->ds5_dev->cached_device_type != 0) {
		dev_info(&state->client->dev,
			"%s(): device type register returned 0, using cached type 0x%x\n",
			__func__, state->ds5_dev->cached_device_type);
		dev_type = state->ds5_dev->cached_device_type;
	}
	return dev_type;
}

static inline bool ds5_is_d58x(struct ds5 *state)
{
	return state->ds5_dev &&
		READ_ONCE(state->ds5_dev->cached_device_type) ==
			DS5_DEVICE_TYPE_D58X;
}

/* Whether this instance serves @role: its own, or every one when DT pins none. */
static inline bool ds5_serves(const struct ds5 *state, enum ds5_mux_pad role)
{
	return state->role == role || state->role == DS5_ROLE_ANY;
}

/* The stream an operation on @sensor acts on: the instance's pinned role,
 * else the sensor's own.
 */
static inline enum ds5_mux_pad ds5_role(const struct ds5 *state,
					const struct ds5_sensor *sensor)
{
	if (state->role != DS5_ROLE_ANY || !sensor)
		return state->role;
	return sensor->mux_pad;
}

/* The VC a stream leaves the deserializer on: DT's vc-id on a pinned node. One serving
 * every stream sends stream k on serializer VC k, which the deserializer's VC map places;
 * without that op it counts up from vc-id. */
static inline u16 ds5_output_vc_id(const struct ds5 *state, enum ds5_mux_pad role)
{
#ifdef CONFIG_VIDEO_D4XX_SERDES
	int vc;

	if (state->role != DS5_ROLE_ANY)
		return state->g_ctx.dst_vc;
	if (state->dser_ops && state->dser_ops->get_dser_vc_id) {
		vc = state->dser_ops->get_dser_vc_id(state->dser_dev, state->gmsl_link,
						     role - DS5_MUX_PAD_DEPTH);
		if (vc >= 0)
			return vc;
	}
	return state->g_ctx.dst_vc + role - DS5_MUX_PAD_DEPTH;
#else
	return role - DS5_MUX_PAD_DEPTH;
#endif
}

/* Whether a stream carries embedded metadata: DT's embedded_metadata_height on
 * a node pinned to it; on one serving every stream, all but the IMU's, as
 * every shipped node has it.
 */
static inline bool ds5_metadata(const struct ds5 *state, enum ds5_mux_pad role)
{
	if (state->role != DS5_ROLE_ANY)
		return state->metadata_enabled;
	return role != DS5_MUX_PAD_IMU;
}

static inline struct ds5_sensor *ds5_role_sensor(struct ds5 *state,
						 enum ds5_mux_pad role)
{
	switch (role) {
	case DS5_MUX_PAD_DEPTH:
		return &state->depth.sensor;
	case DS5_MUX_PAD_RGB:
		return &state->rgb.sensor;
	case DS5_MUX_PAD_IR:
		return &state->ir.sensor;
	case DS5_MUX_PAD_IMU:
		return &state->imu.sensor;
	default:
		return NULL;
	}
}

static int ds5_hw_init(struct i2c_client *c, struct ds5 *state);
static int d500_refresh_product_id_locked(struct ds5 *state);

/* Compares major.minor.patch (fw_build's high byte); refreshed on DFU and HW reset. */
static inline bool ds5_fw_at_least(struct ds5 *state, u32 fw_ver)
{
	return ((u32)state->fw_version << 8 | state->fw_build >> 8) >= fw_ver;
}

static inline u16 ds5_rgb_ctrl_offset(struct ds5 *state, u16 d4xx_offset,
				      u16 d58x_offset)
{
	return ds5_is_d58x(state) ? d58x_offset : d4xx_offset;
}

static bool ds5_is_valid_device_type(u16 dev_type)
{
	switch (dev_type) {
	case DS5_DEVICE_TYPE_D40X:
	case DS5_DEVICE_TYPE_D41X:
	case DS5_DEVICE_TYPE_D43X:
	case DS5_DEVICE_TYPE_D45X:
	case DS5_DEVICE_TYPE_D58X:
		return true;
	default:
		return false;
	}
}

#define ds5_from_depth_sd(sd) container_of(sd, struct ds5, depth.sd)
#define ds5_from_ir_sd(sd) container_of(sd, struct ds5, ir.sd)
#define ds5_from_rgb_sd(sd) container_of(sd, struct ds5, rgb.sd)
/* msleep_range() is NVIDIA's, from camera_common.h: define it wherever that
 * header is absent (every non-Tegra platform) or did not carry it. */
#if !defined(CONFIG_TEGRA_CAMERA_PLATFORM) || \
	(LINUX_VERSION_CODE > KERNEL_VERSION(5, 15, 136) && \
	 LINUX_VERSION_CODE < KERNEL_VERSION(5, 15, 148))
static inline void msleep_range(unsigned int delay_base)
{
	usleep_range(delay_base * 1000, delay_base * 1000 + 500);
}
#endif

#if defined(CONFIG_TEGRA_CAMERA_PLATFORM) && LINUX_VERSION_CODE < KERNEL_VERSION(6, 8, 0)
#define ds5_dfu_read_lock(sem) down_read(sem)
#define ds5_dfu_read_unlock(sem) up_read(sem)
#define ds5_dfu_write_lock(sem) down_write(sem)
#define ds5_dfu_write_unlock(sem) up_write(sem)

/*
 * Wait for ongoing camera operations to finish before changing I2C speed.
 *
 * maintenance_sem protects a complete probe, control operation or stream
 * start/stop, so the speed cannot change halfway through that operation.
 * io_sem keeps the access check and its I2C transfer together. For example,
 * a D400 request checked at normal speed must not run after a switch to 980 kHz.
 *
 * These are Linux read/write semaphores. Normal operations take shared
 * (read) locks; speed changes take exclusive (write) locks. "Read" and
 * "write" describe the lock, not the direction of the I2C command.
 * Neither semaphore is held across the whole firmware download.
 *
 * Lock order: state->lock -> maintenance_sem -> serdes_lock__ -> io_sem.
 * Skip locks that the current path does not use.
 */
static DECLARE_RWSEM(ds5_maintenance_sem);
static DECLARE_RWSEM(ds5_io_sem);
/* DFU state per physical I2C bus: original speed and active sessions. */
static LIST_HEAD(ds5_dfu_buses);

struct ds5_dfu_status {
	struct list_head list;
	struct i2c_adapter *root;
	unsigned int users;
	int normal_rate;
	bool fast_plus;
	bool fault;
#ifdef CONFIG_VIDEO_D4XX_SERDES
	/* Pin the endpoints actually prepared, independent of probe/DFU state. */
	unsigned int num_links;
	struct {
		struct device *ser_dev, *dser_dev;
		const struct ser_interface *ser_ops;
		const struct dser_interface *dser_ops;
		u32 link;
	} links[MAX_DS5_NUM];
#endif
};

/* Mux branches share the physical controller clock and its DFU owner count. */
static struct i2c_adapter *ds5_get_i2c_root_adapter(struct ds5 *state)
{
	struct i2c_adapter *root = state->client->adapter;
	struct i2c_adapter *parent;

	while ((parent = i2c_parent_is_i2c_adapter(root)))
		root = parent;
	return root;
}

/* Readers pin session state through admission and the regmap transfer.
 * Writers drain transfers before changing timing or session ownership.
 * I2C core serializes each bus; independent adapters may transfer in parallel.
 */
static struct ds5_dfu_status *ds5_find_root_dfu_status(struct ds5 *state)
{
	struct ds5_dfu_status *bus;
	struct i2c_adapter *root = ds5_get_i2c_root_adapter(state);

	list_for_each_entry(bus, &ds5_dfu_buses, list)
		if (bus->root == root)
			return bus;
	return NULL;
}

/* Caller holds ds5_io_sem for read through the subsequent regmap transfer.
 * The legacy 400 kHz DFU rate admits both families; only 980 kHz excludes D400. An
 * updating D585 rejects normal controls on every sensor role; peers need
 * not join DFU.
 * Internal transfers may serve the DFU owner; normal controls may not.
 * Both still require a prepared link at 980 kHz.
 * Blocking means -EBUSY, not electrical SCL stretching.
 */
static int ds5_check_i2c_access(struct ds5 *state, bool internal)
{
	struct ds5_dfu_status *bus = ds5_find_root_dfu_status(state);

	if (bus && bus->fault)
		return -EIO;
	if (bus && bus->fast_plus) {
#ifdef CONFIG_VIDEO_D4XX_SERDES
		unsigned int i;

		if (!internal && state->ds5_dev && state->ds5_dev->dfu_status)
			return -EBUSY;
		/* Admission follows the prepared link, not the changing DFU state. */
		for (i = 0; i < bus->num_links; i++)
			if (bus->links[i].ser_dev == state->ser_dev &&
			    bus->links[i].dser_dev == state->dser_dev &&
			    bus->links[i].link == state->gmsl_link)
				return 0;
#endif
		return -EBUSY;
	}
	return 0;
}

#else
/* Builds without runtime clock switching keep the original access path. */
#define ds5_dfu_read_lock(sem) do { } while (0)
#define ds5_dfu_read_unlock(sem) do { } while (0)
#define ds5_dfu_write_lock(sem) do { } while (0)
#define ds5_dfu_write_unlock(sem) do { } while (0)
static int ds5_check_i2c_access(struct ds5 *state, bool internal) { return 0; }
#endif

/* Only qualified GPIO mux paths may run above 400 kHz. In particular do not
 * overclock the PCA9546/PCA9548 select/deselect path on other board profiles.
 */
static bool d5xx_i2c_fast_plus_capable(struct ds5 *state)
{
#if defined(CONFIG_TEGRA_CAMERA_PLATFORM) && defined(CONFIG_VIDEO_D4XX_SERDES) && \
	LINUX_VERSION_CODE < KERNEL_VERSION(6, 8, 0)
	struct i2c_adapter *adap = state->client->adapter;
	struct i2c_adapter *parent;
	u16 pid = state->ds5_dev ? READ_ONCE(state->ds5_dev->d585_product_id) : 0;
	bool identity = ds5_is_d58x(state) &&
		(pid == D585_2C_PROTO_PID || pid == D585_3C_PROTO_PID);

	/* Recovery has no GVD/device-type response. Require the supported D5xx
	 * DT plus MAX96717; never infer a legacy camera from partial enumeration.
	 */
	if (state->dfu_dev.dfu_state_flag == DS5_DFU_RECOVERY)
		identity = of_device_is_compatible(state->client->dev.of_node,
						  "realsense,d5xx");
	if (!identity || !state->ser_ops || !state->dser_ops ||
	    !state->ser_ops->set_i2c_fast_plus_mode ||
	    !state->dser_ops->set_i2c_fast_plus_mode)
		return false;
	while ((parent = i2c_parent_is_i2c_adapter(adap))) {
		struct device_node *mux = of_get_parent(adap->dev.of_node);
		bool gpio_mux = of_device_is_compatible(mux, "i2c-mux-gpio");

		/* dev.parent is the parent adapter, not the mux device. */
		of_node_put(mux);
		if (!gpio_mux)
			return false;
		adap = parent;
	}
	return true;
#else
	return false;
#endif
}

#if defined(CONFIG_TEGRA_CAMERA_PLATFORM) && LINUX_VERSION_CODE < KERNEL_VERSION(6, 8, 0)
#ifdef CONFIG_VIDEO_D4XX_SERDES
/* Pin each eligible endpoint before preparing it, including a failed attempt,
 * so rollback and the final restore use exactly the same links. Caller holds
 * serdes_lock__ and ds5_io_sem exclusively; the host is still at baseline.
 */
static int d5xx_prepare_root_links(struct ds5_dfu_status *bus)
{
	unsigned int i;

	for (i = 0; i < MAX_DS5_NUM; i++) {
		struct ds5 *peer = ds5_inited[i].ds5_primary;
		unsigned int slot;
		int ret;

		if (!peer || !ds5_inited[i].serdes_setup_complete ||
		    ds5_get_i2c_root_adapter(peer) != bus->root ||
		    !d5xx_i2c_fast_plus_capable(peer))
			continue;
		slot = bus->num_links++;
		bus->links[slot].ser_dev = get_device(peer->ser_dev);
		bus->links[slot].dser_dev = get_device(peer->dser_dev);
		bus->links[slot].ser_ops = peer->ser_ops;
		bus->links[slot].dser_ops = peer->dser_ops;
		bus->links[slot].link = peer->gmsl_link;
		ret = peer->ser_ops->set_i2c_fast_plus_mode(peer->ser_dev, true);
		if (!ret)
			ret = peer->dser_ops->set_i2c_fast_plus_mode(peer->dser_dev,
								 peer->gmsl_link, true);
		if (ret)
			return ret;
	}
	return 0;
}

/* Restore both endpoints of every saved link, even after an earlier error.
 * Endpoint helpers no-op if setup failed before changing their timing.
 */
static int d5xx_restore_root_links(struct ds5_dfu_status *bus)
{
	unsigned int i;
	int ret = 0;

	for (i = 0; i < bus->num_links; i++) {
		int err, other;

		err = bus->links[i].ser_ops->set_i2c_fast_plus_mode(bus->links[i].ser_dev, false);
		other = bus->links[i].dser_ops->set_i2c_fast_plus_mode(
			bus->links[i].dser_dev, bus->links[i].link, false);
		if (!ret)
			ret = err ? err : other;
		put_device(bus->links[i].ser_dev);
		put_device(bus->links[i].dser_dev);
	}
	bus->num_links = 0;
	return ret;
}

#else
static int d5xx_prepare_root_links(struct ds5_dfu_status *bus) { return 0; }
static int d5xx_restore_root_links(struct ds5_dfu_status *bus) { return 0; }
#endif

static void ds5_free_dfu_status(struct ds5_dfu_status *bus)
{
	list_del(&bus->list);
	put_device(&bus->root->dev);
	kfree(bus);
}

/* Join this camera to the shared clock session. Caller holds state->lock.
 * Preserve legacy 400 kHz entry at open; qualified
 * D585 enters only on the first nonempty write, at 980 kHz.
 * Drain complete normal operations and camera transfers before changing speed.
 * Require an idle target for 980 kHz; legacy information opens keep working
 * while streaming, as before. Leave other cameras' video paths alone.
 * One root context owns the saved clock for concurrent same-rate participants;
 * the first owner prepares all capable links; later owners only join the count.
 */
static int ds5_dfu_session_begin(struct ds5 *state)
{
	struct ds5_dfu_status *bus;
	bool fast_plus;
	int ret = 0, restore;

	down_write(&ds5_maintenance_sem);
#ifdef CONFIG_VIDEO_D4XX_SERDES
	mutex_lock(&serdes_lock__);
#endif
	down_write(&ds5_io_sem);
	/* Single-pass block: every failure reaches the same unlock sequence. */
	do {
		if (state->ds5_dev->dfu_status)
			break;
		fast_plus = d5xx_i2c_fast_plus_capable(state);
		/* The old 400 kHz path applies only behind a mux; keep direct adapters unchanged. */
		if (!fast_plus && !i2c_parent_is_i2c_adapter(state->client->adapter))
			break;
		bus = ds5_find_root_dfu_status(state);
		if (bus && (bus->fault || bus->fast_plus != fast_plus)) {
			ret = bus->fault ? -EIO : -EBUSY;
			break;
		}
		if (bus && fast_plus) {
			/* A joining DFU owner must use a link prepared by the first owner. */
			ret = ds5_check_i2c_access(state, true);
			if (ret)
				break;
		}
		/* Normal stream transitions have drained; the DFU target must be idle. */
		if (fast_plus && state->ds5_dev &&
		    (state->ds5_dev->depth_streaming || state->ds5_dev->rgb_streaming ||
		     state->ds5_dev->ir_streaming || state->ds5_dev->imu_streaming)) {
			ret = -EBUSY;
			break;
		}
		if (!bus) {
			bus = kzalloc(sizeof(*bus), GFP_KERNEL);
			if (!bus) {
				ret = -ENOMEM;
				break;
			}
			bus->root = ds5_get_i2c_root_adapter(state);
			get_device(&bus->root->dev);
			bus->normal_rate = i2c_get_adapter_bus_clk_rate(bus->root);
			if (fast_plus && (bus->normal_rate <= 0 ||
				     bus->normal_rate > DFU_I2C_FAST_MODE)) {
				put_device(&bus->root->dev);
				kfree(bus);
				ret = -EINVAL;
				break;
			}
			bus->fast_plus = fast_plus;
			list_add(&bus->list, &ds5_dfu_buses);
		}
		if (!bus->users) {
			/* Only 980 kHz needs matched SerDes timing; retain legacy 400 kHz DFU. */
			if (fast_plus) {
				ret = d5xx_prepare_root_links(bus);
				/* Refuse to raise the host unless the target link was prepared. */
				if (!ret)
					ret = ds5_check_i2c_access(state, true);
			}
			if (!ret)
				ret = i2c_set_adapter_bus_clk_rate(bus->root,
						fast_plus ? D585_DFU_I2C_RATE : DFU_I2C_BUS_CLK_RATE);
			if (ret) {
				bus->fault = !!i2c_set_adapter_bus_clk_rate(bus->root,
									bus->normal_rate);
				restore = fast_plus ? d5xx_restore_root_links(bus) : 0;
				if (restore)
					dev_warn(&state->client->dev,
						 "DFU link timing rollback failed: %d\n", restore);
				if (!bus->users && !bus->fault)
					ds5_free_dfu_status(bus);
				break;
			}
		}
		bus->users++;
		state->ds5_dev->dfu_status = bus;
		if (fast_plus)
			dev_info(&state->client->dev, "DFU I2C begin: root=%d rate=%d users=%u\n",
				 bus->root->nr, D585_DFU_I2C_RATE, bus->users);
	} while (0);
	up_write(&ds5_io_sem);
#ifdef CONFIG_VIDEO_D4XX_SERDES
	mutex_unlock(&serdes_lock__);
#endif
	up_write(&ds5_maintenance_sem);
	return ret;
}

/* Caller holds state->lock. Idempotently release this camera's session after
 * manifestation, an error, close or teardown. Keep every capable link at Fm+
 * while another owner remains; the last owner restores all links and the host.
 * Only a failed host-clock restore blocks the shared bus. Link restore errors
 * are logged separately; once the host clock is restored they do not fault peers.
 * This releases clock ownership; it does not reset a camera or SerDes link.
 */
static int ds5_dfu_session_end(struct ds5 *state)
{
	struct ds5_dfu_status *bus;
	int ret = 0, other;

	/* remove() also calls this for RGB/IR/IMU: they must not release
	 * the depth instance's shared clock ownership.
	 */
	if (!ds5_serves(state, DS5_MUX_PAD_DEPTH) || !state->ds5_dev)
		return 0;

	down_write(&ds5_maintenance_sem);
#ifdef CONFIG_VIDEO_D4XX_SERDES
	mutex_lock(&serdes_lock__);
#endif
	down_write(&ds5_io_sem);
	bus = state->ds5_dev->dfu_status;
	if (bus) {
		if (bus->users == 1) {
			ret = i2c_set_adapter_bus_clk_rate(bus->root, bus->normal_rate);
			other = bus->fast_plus ? d5xx_restore_root_links(bus) : 0;
			if (other)
				dev_warn(&state->client->dev,
					 "DFU link timing restore failed: %d\n", other);
		}
		bus->fault |= !!ret;
		bus->users--;
		state->ds5_dev->dfu_status = NULL;
		if (bus->fast_plus)
			dev_info(&state->client->dev, "DFU I2C end: root=%d users=%u restore=%d\n",
				 bus->root->nr, bus->users, ret);
		/* Fail closed after a host-clock restore failure. Retain only the adapter reference,
		 * never a camera pointer; module reload/reboot recovers the faulted bus.
		 */
		if (!bus->users && !bus->fault)
			ds5_free_dfu_status(bus);
	}
	up_write(&ds5_io_sem);
#ifdef CONFIG_VIDEO_D4XX_SERDES
	mutex_unlock(&serdes_lock__);
#endif
	up_write(&ds5_maintenance_sem);
	return ret;
}
/* RSDSO-21053: DS5 FW before the RSDSO-21558 i2c-slave irq drain (5.17.5.4) wedges at
 * 400 kHz, so the first such camera drops the shared bus to 100 kHz until a reload.
 * The check cannot see the build field, hence 5.17.6. */
#define DS5_FAST_I2C_FW_MIN	DS5_FW_VER(5, 17, 6)
#define DS5_SLOW_I2C_RATE	100000

static DEFINE_MUTEX(ds5_fast_i2c_lock);
/* One camera i2c root is assumed: every overlay puts all cameras behind one controller. */
static int ds5_fast_i2c_dt_rate;
/* The root adapter, held once the slowdown is set: live, or at an open DFU session's
 * close. Module exit restores the DT rate. */
static struct i2c_adapter *ds5_fast_i2c_root;

/* D58x runs the HKR stack, which never carried the defect, so its DS5 version is
 * not comparable; a camera in the bootloader reports none and votes against. */
static bool ds5_fast_i2c_ok(struct ds5 *state)
{
	if (state->dfu_dev.dfu_state_flag == DS5_DFU_RECOVERY)
		return false;
	return ds5_is_d58x(state) || ds5_fw_at_least(state, DS5_FAST_I2C_FW_MIN);
}

/* Called when this camera's firmware version becomes known: at the end of probe,
 * and again after a HW reset, which a DFU may have moved below the floor. */
static void ds5_fast_i2c_check(struct ds5 *state)
{
	struct ds5_dfu_status *bus;
	struct i2c_adapter *root;
	int ret = 0;

	if (!ds5_serves(state, DS5_MUX_PAD_DEPTH))
		return;
	mutex_lock(&ds5_fast_i2c_lock);
	root = ds5_get_i2c_root_adapter(state);
	if (!ds5_fast_i2c_dt_rate)
		ds5_fast_i2c_dt_rate = i2c_get_adapter_bus_clk_rate(root);
	if (!ds5_fast_i2c_root && !ds5_fast_i2c_ok(state)) {
		/* An open DFU session restores its saved rate on close: lower that one. */
		ds5_dfu_write_lock(&ds5_io_sem);
		bus = ds5_find_root_dfu_status(state);
		if (bus)
			bus->normal_rate = DS5_SLOW_I2C_RATE;
		else
			ret = i2c_set_adapter_bus_clk_rate(root, DS5_SLOW_I2C_RATE);
		ds5_dfu_write_unlock(&ds5_io_sem);
		if (ret) {
			dev_warn(&state->client->dev, "camera i2c slowdown failed\n");
		} else {
			get_device(&root->dev);
			ds5_fast_i2c_root = root;
			dev_info(&state->client->dev,
				 "camera i2c %s %d Hz: fw %u.%u.%u is below the floor\n",
				 bus ? "drops at the DFU session's close to" : "dropped to",
				 DS5_SLOW_I2C_RATE, state->fw_version >> 8,
				 state->fw_version & 0xff, state->fw_build >> 8);
		}
	}
	mutex_unlock(&ds5_fast_i2c_lock);
}

/* Called from module exit, once every instance is gone, so a reload re-evaluates
 * the bus after a camera has been given firmware that can take it. */
static void ds5_fast_i2c_teardown(void)
{
	if (!ds5_fast_i2c_root)
		return;
	if (ds5_fast_i2c_dt_rate > 0)
		i2c_set_adapter_bus_clk_rate(ds5_fast_i2c_root, ds5_fast_i2c_dt_rate);
	put_device(&ds5_fast_i2c_root->dev);
	ds5_fast_i2c_root = NULL;
}
#else
static int ds5_dfu_session_begin(struct ds5 *state) { return 0; }
static int ds5_dfu_session_end(struct ds5 *state) { return 0; }
static void ds5_fast_i2c_check(struct ds5 *state) { }
#endif

static bool ds5_i2c_should_retry(struct ds5 *state, int tries, unsigned long start)
{
	if (tries < DS5_I2C_RETRY_COUNT)
		return true;
	return READ_ONCE(state->dfu_dev.download_task) == current &&
		time_before(jiffies, start + msecs_to_jiffies(DS5_DFU_DOWNLOAD_RETRY_MS));
}

#ifdef CONFIG_VIDEO_D4XX_SERDES
static bool ds5_nack(int ret)
{
	return ret == -EREMOTEIO || ret == -ENXIO;
}
#endif

static void ds5_i2c_window_note(struct ds5 *state, const char *func, u16 reg,
				int tries, int ret, unsigned long start)
{
#ifdef CONFIG_VIDEO_D4XX_SERDES
	/* Only flag the last error. Never replay a command or take hwmc_lock here. */
	if (ds5_nack(ret) && state->ds5_dev &&
	    READ_ONCE(state->ds5_dev->d585_product_id) == D585F_PID)
		WRITE_ONCE(state->ds5_dev->d585f_check, true);
#endif
	if (!ret && tries > DS5_I2C_RETRY_COUNT)
		dev_notice(&state->client->dev,
			   "%s(): 0x%04x done on try %d, %u ms into the DFU retry window\n",
			   func, reg, tries, jiffies_to_msecs(jiffies - start));
}

static int ds5_write(struct ds5 *state, u16 reg, u16 val)
{
	int ret;
	int retry;
	unsigned long start = 0;
	u8 value[2];

	value[1] = val >> 8;
	value[0] = val & 0x00FF;

	dev_dbg(&state->client->dev,
			"%s(): writing to register: 0x%04x, value1: 0x%x, value2:0x%x\n",
			__func__, reg, value[1], value[0]);

	for (retry = 0; ; retry++) {
		ds5_dfu_read_lock(&ds5_io_sem);
		if (!retry)
			start = jiffies;
		ret = ds5_check_i2c_access(state, true);
		if (ret) {
			ds5_dfu_read_unlock(&ds5_io_sem);
			return ret;
		}
		ret = regmap_raw_write(state->regmap, reg, value, sizeof(value));
		ds5_dfu_read_unlock(&ds5_io_sem);
		if (ret == 0 || !ds5_i2c_should_retry(state, retry + 1, start))
			break;
		if (retry < DS5_I2C_LOGGED_RETRIES)
			dev_warn_ratelimited(&state->client->dev,
				"%s(): i2c write retry %d, 0x%04x = 0x%x, err %d\n",
				__func__, retry + 1, reg, val, ret);
		usleep_range(DS5_I2C_RETRY_DELAY_US,
			     DS5_I2C_RETRY_DELAY_US + 500);
	}
	ds5_i2c_window_note(state, __func__, reg, retry + 1, ret, start);
	if (ret < 0)
		dev_err_ratelimited(&state->client->dev,
			"%s(): i2c write failed after %d retries, 0x%04x = 0x%x, err %d\n",
			__func__, retry + 1, reg, val, ret);
	else if (state->dfu_dev.dfu_state_flag == DS5_DFU_IDLE)
		dev_dbg(&state->client->dev, "%s(): i2c write 0x%04x: 0x%x\n",
			__func__, reg, val);

	return ret;
}

static int ds5_raw_write(struct ds5 *state, u16 reg,
		const void *val, size_t val_len)
{
	int ret;
	int retry;
	unsigned long start = 0;

	for (retry = 0; ; retry++) {
		ds5_dfu_read_lock(&ds5_io_sem);
		if (!retry)
			start = jiffies;
		ret = ds5_check_i2c_access(state, true);
		if (ret) {
			ds5_dfu_read_unlock(&ds5_io_sem);
			return ret;
		}
		ret = regmap_raw_write(state->regmap, reg, val, val_len);
		ds5_dfu_read_unlock(&ds5_io_sem);
		if (ret == 0 || !ds5_i2c_should_retry(state, retry + 1, start))
			break;
		if (retry < DS5_I2C_LOGGED_RETRIES)
			dev_warn_ratelimited(&state->client->dev,
				"%s(): i2c raw write retry %d, 0x%04x size(%d), err %d\n",
				__func__, retry + 1, reg, (int)val_len, ret);
		usleep_range(DS5_I2C_RETRY_DELAY_US,
			     DS5_I2C_RETRY_DELAY_US + 500);
	}
	ds5_i2c_window_note(state, __func__, reg, retry + 1, ret, start);
	if (ret < 0)
		dev_err_ratelimited(&state->client->dev,
			"%s(): i2c raw write failed after %d retries, 0x%04x size(%d), err %d\n",
			__func__, retry + 1, reg, (int)val_len, ret);
	else if (state->dfu_dev.dfu_state_flag == DS5_DFU_IDLE)
		dev_dbg(&state->client->dev,
			"%s(): i2c raw write 0x%04x: %d bytes\n",
			__func__, reg, (int)val_len);

	return ret;
}

static int ds5_read(struct ds5 *state, u16 reg, u16 *val)
{
	int ret;
	int retry;
	unsigned long start = 0;

	for (retry = 0; ; retry++) {
		ds5_dfu_read_lock(&ds5_io_sem);
		if (!retry)
			start = jiffies;
		ret = ds5_check_i2c_access(state, true);
		if (ret) {
			ds5_dfu_read_unlock(&ds5_io_sem);
			return ret;
		}
		ret = regmap_raw_read(state->regmap, reg, val, 2);
		ds5_dfu_read_unlock(&ds5_io_sem);
		if (ret == 0 || !ds5_i2c_should_retry(state, retry + 1, start))
			break;
		if (retry < DS5_I2C_LOGGED_RETRIES)
			dev_warn_ratelimited(&state->client->dev,
				"%s(): i2c read retry %d, 0x%04x, err %d\n",
				__func__, retry + 1, reg, ret);
		usleep_range(DS5_I2C_RETRY_DELAY_US,
			     DS5_I2C_RETRY_DELAY_US + 500);
	}
	ds5_i2c_window_note(state, __func__, reg, retry + 1, ret, start);
	if (ret < 0)
		dev_err_ratelimited(&state->client->dev,
			"%s(): i2c read failed after %d retries, 0x%04x, err %d\n",
			__func__, retry + 1, reg, ret);
	else if (state->dfu_dev.dfu_state_flag == DS5_DFU_IDLE)
		dev_dbg(&state->client->dev, "%s(): i2c read 0x%04x: 0x%x\n",
			__func__, reg, *val);

	return ret;
}

static int ds5_read_poll(struct ds5 *state, u16 reg, u16 *val)
{
	int ret;

	ds5_dfu_read_lock(&ds5_io_sem);
	ret = ds5_check_i2c_access(state, true);
	if (!ret)
		ret = regmap_raw_read(state->regmap, reg, val, 2);
	ds5_dfu_read_unlock(&ds5_io_sem);
	return ret;
}

int ds5_raw_read(struct ds5 *state, u16 reg, void *val, size_t val_len)
{
	int ret;
	int retry;
	unsigned long start = 0;

	for (retry = 0; ; retry++) {
		ds5_dfu_read_lock(&ds5_io_sem);
		if (!retry)
			start = jiffies;
		ret = ds5_check_i2c_access(state, true);
		if (ret) {
			ds5_dfu_read_unlock(&ds5_io_sem);
			return ret;
		}
		ret = regmap_raw_read(state->regmap, reg, val, val_len);
		ds5_dfu_read_unlock(&ds5_io_sem);
		if (ret == 0 || !ds5_i2c_should_retry(state, retry + 1, start))
			break;
		if (retry < DS5_I2C_LOGGED_RETRIES)
			dev_warn_ratelimited(&state->client->dev,
				"%s(): i2c raw read retry %d, 0x%04x size(%d), err %d\n",
				__func__, retry + 1, reg, (int)val_len, ret);
		usleep_range(DS5_I2C_RETRY_DELAY_US,
			     DS5_I2C_RETRY_DELAY_US + 500);
	}
	ds5_i2c_window_note(state, __func__, reg, retry + 1, ret, start);
	if (ret < 0)
		dev_err_ratelimited(&state->client->dev,
			"%s(): i2c raw read failed after %d retries, 0x%04x size(%d), err %d\n",
			__func__, retry + 1, reg, (int)val_len, ret);

	return ret;
}

/* Pad ops */

static const u16 ds5_default_framerate = 30;

// **********************
// FIXME: D16 width must be doubled, because an 8-bit format is used. Check how
// the Tegra driver propagates resolutions and formats.
// **********************

//TODO: keep 6, till 5 is supported by FW
static const u16 ds5_framerates[] = {5, 30};

#define DS5_FRAMERATE_DEFAULT_IDX 1

static const u16 ds5_framerate_30 = 30;
static const u16 ds5_framerate_25 = 25;
static const u16 ds5_depth_framerate_to_30[] = {5, 15, 30};
static const u16 ds5_framerate_to_30[] = {5, 10, 15, 30};
static const u16 ds5_framerate_to_60[] = {5, 15, 30, 60};
static const u16 ds5_framerate_to_90[] = {5, 15, 30, 60, 90};
static const u16 ds5_41x_depth_framerate_to_30[] = {6, 15, 30};
static const u16 ds5_41x_framerate_to_30[] = {6, 15, 30};
static const u16 ds5_41x_framerate_to_60_no_15[] = {6, 30, 60};
static const u16 ds5_41x_framerate_to_60[] = {6, 15, 30, 60};
static const u16 ds5_41x_framerate_to_90[] = {6, 15, 30, 60, 90};
static const u16 ds5_raw8_framerate_to_60[] = {5, 10, 15, 30, 60};
static const u16 ds5_framerate_15_25[] = {15, 25};
static const u16 ds5_framerate_15_30[] = {15, 30};
static const u16 ds5_framerate_15_60[] = {15, 30, 60};
static const u16 ds5_framerate_15_90[] = {15, 30, 60, 90};
static const u16 ds5_imu_framerates[] = {50, 100, 200, 400};
/* D58x carries accel and gyro on one CSI node; expose their USB-rate union. */
static const u16 d58x_imu_framerates[] = {100, 200, 400};
static const u16 ds5_framerate_90[] = {90};
static const u16 ds5_framerate_100[] = {100};

/* Helper macro to define resolution entries concisely. */
#define DS5_RES(w, h, fr) \
    { .width = (w), .height = (h), .framerates = (fr), .n_framerates = ARRAY_SIZE(fr) },

#define D401_COMMON_RES	\
	DS5_RES(1280, 720, ds5_framerate_to_30)\
	DS5_RES(848, 480, ds5_framerate_to_60)\
	DS5_RES(640, 480, ds5_framerate_to_60)\
	DS5_RES(640, 360, ds5_framerate_to_60)\
	DS5_RES(480, 270, ds5_framerate_to_60)\
	DS5_RES(424, 240, ds5_framerate_to_60)\

static const struct ds5_resolution d40x_depth_sizes[] = {
	D401_COMMON_RES
	DS5_RES(256, 144, ds5_framerate_90)
};

static const struct ds5_resolution d40x_y8_sizes[] = {
	D401_COMMON_RES
};

static const struct ds5_resolution d40x_rgb_sizes[] = {
	D401_COMMON_RES
};

static const struct ds5_resolution d40x_calibration_sizes[] = {
	DS5_RES(1288, 808, ds5_framerate_15_25)
};

static const struct ds5_resolution d41x_depth_sizes[] = {
	{
		.width = 1280,
		.height = 720,
		.framerates = ds5_41x_depth_framerate_to_30,
		.n_framerates = ARRAY_SIZE(ds5_41x_depth_framerate_to_30),
	}, {
		.width =  848,
		.height = 480,
		.framerates = ds5_41x_framerate_to_90,
		.n_framerates = ARRAY_SIZE(ds5_41x_framerate_to_90),
	}, {
		.width =  848,
		.height = 100,
		.framerates = ds5_framerate_100,
		.n_framerates = ARRAY_SIZE(ds5_framerate_100),
	}, {
		.width =  640,
		.height = 480,
		.framerates = ds5_41x_framerate_to_90,
		.n_framerates = ARRAY_SIZE(ds5_41x_framerate_to_90),
	}, {
		.width =  640,
		.height = 360,
		.framerates = ds5_41x_framerate_to_90,
		.n_framerates = ARRAY_SIZE(ds5_41x_framerate_to_90),
	}, {
		.width =  480,
		.height = 270,
		.framerates = ds5_41x_framerate_to_90,
		.n_framerates = ARRAY_SIZE(ds5_41x_framerate_to_90),
	}, {
		.width =  424,
		.height = 240,
		.framerates = ds5_41x_framerate_to_90,
		.n_framerates = ARRAY_SIZE(ds5_41x_framerate_to_90),
	}, {
		.width =  256,
		.height = 144,
		.framerates = ds5_framerate_90,
		.n_framerates = ARRAY_SIZE(ds5_framerate_90),
	},
};

static const struct ds5_resolution d43x_depth_sizes[] = {
	{
		.width = 1280,
		.height = 720,
		.framerates = ds5_depth_framerate_to_30,
		.n_framerates = ARRAY_SIZE(ds5_depth_framerate_to_30),
	}, {
		.width =  848,
		.height = 480,
		.framerates = ds5_framerate_to_90,
		.n_framerates = ARRAY_SIZE(ds5_framerate_to_90),
	}, {
		.width =  848,
		.height = 100,
		.framerates = ds5_framerate_100,
		.n_framerates = ARRAY_SIZE(ds5_framerate_100),
	}, {
		.width =  640,
		.height = 480,
		.framerates = ds5_framerate_to_90,
		.n_framerates = ARRAY_SIZE(ds5_framerate_to_90),
	}, {
		.width =  640,
		.height = 360,
		.framerates = ds5_framerate_to_90,
		.n_framerates = ARRAY_SIZE(ds5_framerate_to_90),
	}, {
		.width =  480,
		.height = 270,
		.framerates = ds5_framerate_to_90,
		.n_framerates = ARRAY_SIZE(ds5_framerate_to_90),
	}, {
		.width =  424,
		.height = 240,
		.framerates = ds5_framerate_to_90,
		.n_framerates = ARRAY_SIZE(ds5_framerate_to_90),
	}, {
		.width =  256,
		.height = 144,
		.framerates = ds5_framerate_90,
		.n_framerates = ARRAY_SIZE(ds5_framerate_90),
	},
};

static const struct ds5_resolution y8_sizes[] = {
	{
		.width = 1280,
		.height = 720,
		.framerates = ds5_depth_framerate_to_30,
		.n_framerates = ARRAY_SIZE(ds5_depth_framerate_to_30),
	}, {
		.width =  848,
		.height = 480,
		.framerates = ds5_framerate_to_90,
		.n_framerates = ARRAY_SIZE(ds5_framerate_to_90),
	}, {
		.width =  640,
		.height = 480,
		.framerates = ds5_framerate_to_90,
		.n_framerates = ARRAY_SIZE(ds5_framerate_to_90),
	}, {
		.width =  640,
		.height = 360,
		.framerates = ds5_framerate_to_90,
		.n_framerates = ARRAY_SIZE(ds5_framerate_to_90),
	}, {
		.width =  480,
		.height = 270,
		.framerates = ds5_framerate_to_90,
		.n_framerates = ARRAY_SIZE(ds5_framerate_to_90),
	}, {
		.width =  424,
		.height = 240,
		.framerates = ds5_framerate_to_90,
		.n_framerates = ARRAY_SIZE(ds5_framerate_to_90),
	}
};

static const struct ds5_resolution y8_41x_sizes[] = {
	{
		.width = 1920,
		.height = 1080,
		.framerates = ds5_framerate_15_25,
		.n_framerates = ARRAY_SIZE(ds5_framerate_15_25),
	}, {
		.width = 1280,
		.height = 720,
		.framerates = ds5_41x_depth_framerate_to_30,
		.n_framerates = ARRAY_SIZE(ds5_41x_depth_framerate_to_30),
	}, {
		.width = 960,
		.height = 540,
		.framerates = ds5_framerate_15_25,
		.n_framerates = ARRAY_SIZE(ds5_framerate_15_25),
	}, {
		.width =  848,
		.height = 480,
		.framerates = ds5_41x_framerate_to_90,
		.n_framerates = ARRAY_SIZE(ds5_41x_framerate_to_90),
	}, {
		.width =  848,
		.height = 100,
		.framerates = ds5_framerate_100,
		.n_framerates = ARRAY_SIZE(ds5_framerate_100),
	}, {
		.width =  640,
		.height = 480,
		.framerates = ds5_41x_framerate_to_90,
		.n_framerates = ARRAY_SIZE(ds5_41x_framerate_to_90),
	}, {
		.width =  640,
		.height = 360,
		.framerates = ds5_41x_framerate_to_90,
		.n_framerates = ARRAY_SIZE(ds5_41x_framerate_to_90),
	}, {
		.width =  480,
		.height = 270,
		.framerates = ds5_41x_framerate_to_90,
		.n_framerates = ARRAY_SIZE(ds5_41x_framerate_to_90),
	}, {
		.width =  424,
		.height = 240,
		.framerates = ds5_41x_framerate_to_90,
		.n_framerates = ARRAY_SIZE(ds5_41x_framerate_to_90),
	}
};

static const struct ds5_resolution ds5_41x_rgb_sizes[] = {
	{
		.width = 1920,
		.height = 1080,
		.framerates = ds5_41x_framerate_to_30,
		.n_framerates = ARRAY_SIZE(ds5_41x_framerate_to_30),
	}, {
		.width = 1280,
		.height = 720,
		.framerates = ds5_41x_framerate_to_30,
		.n_framerates = ARRAY_SIZE(ds5_41x_framerate_to_30),
	}, {
		.width = 960,
		.height = 540,
		.framerates = ds5_41x_framerate_to_60,
		.n_framerates = ARRAY_SIZE(ds5_41x_framerate_to_60),
	}, {
		.width = 848,
		.height = 480,
		.framerates = ds5_41x_framerate_to_60,
		.n_framerates = ARRAY_SIZE(ds5_41x_framerate_to_60),
	}, {
		.width = 640,
		.height = 480,
		.framerates = ds5_41x_framerate_to_60,
		.n_framerates = ARRAY_SIZE(ds5_41x_framerate_to_60),
	}, {
		.width = 640,
		.height = 360,
		.framerates = ds5_41x_framerate_to_60,
		.n_framerates = ARRAY_SIZE(ds5_41x_framerate_to_60),
	}, {
		.width = 424,
		.height = 240,
		.framerates = ds5_41x_framerate_to_60,
		.n_framerates = ARRAY_SIZE(ds5_41x_framerate_to_60),
	}, {
		.width = 320,
		.height = 240,
		.framerates = ds5_41x_framerate_to_60_no_15,
		.n_framerates = ARRAY_SIZE(ds5_41x_framerate_to_60_no_15),
	}, {
		.width = 320,
		.height = 180,
		.framerates = ds5_41x_framerate_to_60_no_15,
		.n_framerates = ARRAY_SIZE(ds5_41x_framerate_to_60_no_15),
	},
};

static const struct ds5_resolution ds5_rlt_rgb_sizes[] = {
	{
		.width = 1280,
		.height = 800,
		.framerates = ds5_framerate_to_30,
		.n_framerates = ARRAY_SIZE(ds5_framerate_to_30),
	}, {
		.width = 1280,
		.height = 720,
		.framerates = ds5_framerate_to_30,
		.n_framerates = ARRAY_SIZE(ds5_framerate_to_30),
	}, {
		.width = 848,
		.height = 480,
		.framerates = ds5_framerate_to_60,
		.n_framerates = ARRAY_SIZE(ds5_framerate_to_60),
	}, {
		.width = 640,
		.height = 480,
		.framerates = ds5_framerate_to_60,
		.n_framerates = ARRAY_SIZE(ds5_framerate_to_60),
	}, {
		.width = 640,
		.height = 360,
		.framerates = ds5_framerate_to_90,
		.n_framerates = ARRAY_SIZE(ds5_framerate_to_90),
	}, {
		.width = 480,
		.height = 270,
		.framerates = ds5_framerate_to_90,
		.n_framerates = ARRAY_SIZE(ds5_framerate_to_90),
	}, {
		.width = 424,
		.height = 240,
		.framerates = ds5_framerate_to_90,
		.n_framerates = ARRAY_SIZE(ds5_framerate_to_90),
	},
};

static const struct ds5_resolution ds5_onsemi_rgb_sizes[] = {
	{
		.width = 640,
		.height = 480,
		.framerates = ds5_framerate_to_90,
		.n_framerates = ARRAY_SIZE(ds5_framerate_to_90),
	}, {
		.width = 960,
		.height = 720,
		.framerates = ds5_framerate_to_60,
		.n_framerates = ARRAY_SIZE(ds5_framerate_to_60),
	}, {
		.width = 1280,
		.height = 720,
		.framerates = ds5_framerates,
		.n_framerates = ARRAY_SIZE(ds5_framerates),
	}, {
		.width = 1920,
		.height = 1080,
		.framerates = ds5_framerates,
		.n_framerates = ARRAY_SIZE(ds5_framerates),
	}, {
		.width = 2048,
		.height = 1536,
		.framerates = ds5_framerates,
		.n_framerates = ARRAY_SIZE(ds5_framerates),
	},
};

static const struct ds5_resolution ds5_size_w10 = {
	.width =  1920,
	.height = 1080,
	.framerates = &ds5_framerate_30,
	.n_framerates = 1,
};

static const struct ds5_resolution d41x_calibration_sizes[] = {
	{
		.width =  1920,
		.height = 1080,
		.framerates = ds5_framerate_15_25,
		.n_framerates = ARRAY_SIZE(ds5_framerate_15_25),
	},
};

static const struct ds5_resolution d43x_calibration_sizes[] = {
	{
		.width =  1280,
		.height = 800,
		.framerates = ds5_framerate_15_30,
		.n_framerates = ARRAY_SIZE(ds5_framerate_15_30),
	},
};

static const struct ds5_resolution d45x_calibration_sizes[] = {
	{
		.width =  1280,
		.height = 800,
		.framerates = ds5_framerate_15_25,
		.n_framerates = ARRAY_SIZE(ds5_framerate_15_25),
	},
};

static const struct ds5_resolution raw10p_1288x808_sizes[] = {
	DS5_RES(1288, 808, ds5_raw8_framerate_to_60)
};

static const struct ds5_resolution ds5_size_imu[] = {
	{
	.width = 32,
	.height = 1,
	.framerates = ds5_imu_framerates,
	.n_framerates = ARRAY_SIZE(ds5_imu_framerates),
	},
};

// 32 bit IMU introduced with IMU sensitivity attribute Firmware
static const struct ds5_resolution ds5_size_imu_extended[] = {
	{
	.width = 38,
	.height = 1,
	.framerates = ds5_imu_framerates,
	.n_framerates = ARRAY_SIZE(ds5_imu_framerates),
	},
};

static const struct ds5_resolution d58x_size_imu_extended_tunnel_mode[] = {
	{
	.width = 38,
	.height = 1,
	.framerates = d58x_imu_framerates,
	.n_framerates = ARRAY_SIZE(d58x_imu_framerates),
	},
};

/* D58x behind a PIXEL-mode serdes (d58x_pixel_mode): the 38-byte extended
 * IMU record is zero-padded to a wider wire slot (256) to meet GMSL2
 * pixel-mode minimum sync spacing when sharing the serdes pipe with video. */
static const struct ds5_resolution ds5_size_imu_extended_d58x_pixel_mode[] = {
	{
	.width = 256,
	.height = 1,
	.framerates = d58x_imu_framerates,
	.n_framerates = ARRAY_SIZE(d58x_imu_framerates),
	},
};

static const struct ds5_format ds5_depth_formats_d40x[] = {
	{
		.data_type = DS5_FW_DT_Z16,		/* Z16 */
		.override_data_type = GMSL_CSI_DT_YUV422_8,
		.mbus_code = MEDIA_BUS_FMT_UYVY8_1X16,
		.n_resolutions = ARRAY_SIZE(d40x_depth_sizes),
		.resolutions = d40x_depth_sizes,
	}, {
		.data_type = GMSL_CSI_DT_RAW_8,	/* Y8 */
		.mbus_code = MEDIA_BUS_FMT_Y8_1X8,
		.n_resolutions = ARRAY_SIZE(d40x_depth_sizes),
		.resolutions = d40x_depth_sizes,
	}, {
		.data_type = GMSL_CSI_DT_RGB_888,	/* 24-bit Calibration */
		.mbus_code = MEDIA_BUS_FMT_RGB888_1X24,	/* FIXME */
		.n_resolutions = ARRAY_SIZE(d40x_calibration_sizes),
		.resolutions = d40x_calibration_sizes,
	},
};

static const struct ds5_format ds5_depth_formats_d41x[] = {
	{
		.data_type = DS5_FW_DT_Z16,		/* Z16 */
		.override_data_type = GMSL_CSI_DT_YUV422_8,
		.mbus_code = MEDIA_BUS_FMT_UYVY8_1X16,
		.n_resolutions = ARRAY_SIZE(d41x_depth_sizes),
		.resolutions = d41x_depth_sizes,
	}, {
		.data_type = GMSL_CSI_DT_RAW_8,	/* Y8 */
		.mbus_code = MEDIA_BUS_FMT_Y8_1X8,
		.n_resolutions = ARRAY_SIZE(d41x_depth_sizes),
		.resolutions = d41x_depth_sizes,
	}, {
		.data_type = GMSL_CSI_DT_RGB_888,	/* 24-bit Calibration */
		.mbus_code = MEDIA_BUS_FMT_RGB888_1X24,	/* FIXME */
		.n_resolutions = ARRAY_SIZE(d41x_calibration_sizes),
		.resolutions = d41x_calibration_sizes,
	},
};

static const struct ds5_format ds5_depth_formats_d43x[] = {
	{
		.data_type = DS5_FW_DT_Z16,		/* Z16 */
		.override_data_type = GMSL_CSI_DT_YUV422_8,
		.mbus_code = MEDIA_BUS_FMT_UYVY8_1X16,
		.n_resolutions = ARRAY_SIZE(d43x_depth_sizes),
		.resolutions = d43x_depth_sizes,
	}, {
		.data_type = GMSL_CSI_DT_RAW_8,	/* Y8 */
		.mbus_code = MEDIA_BUS_FMT_Y8_1X8,
		.n_resolutions = ARRAY_SIZE(d43x_depth_sizes),
		.resolutions = d43x_depth_sizes,
	}, {
		.data_type = GMSL_CSI_DT_RGB_888,	/* 24-bit Calibration */
		.mbus_code = MEDIA_BUS_FMT_RGB888_1X24,	/* FIXME */
		.n_resolutions = ARRAY_SIZE(d43x_calibration_sizes),
		.resolutions = d43x_calibration_sizes,
	},
};

static const struct ds5_format ds5_y_formats_ds5u[] = {
	{
		/* First format: default */
		.data_type = GMSL_CSI_DT_RAW_8,	/* Y8 */
		.mbus_code = MEDIA_BUS_FMT_Y8_1X8,
		.n_resolutions = ARRAY_SIZE(y8_sizes),
		.resolutions = y8_sizes,
	}, {
		.data_type = DS5_FW_DT_R8L8,		/* Y8I */
		.override_data_type = GMSL_CSI_DT_YUV422_8,
		.mbus_code = MEDIA_BUS_FMT_RS_Y8I_1X16,
		.n_resolutions = ARRAY_SIZE(y8_sizes),
		.resolutions = y8_sizes,
	}, {
		.data_type = GMSL_CSI_DT_RGB_888,	/* 24-bit Calibration */
		.mbus_code = MEDIA_BUS_FMT_RGB888_1X24,	/* FIXME */
		.n_resolutions = ARRAY_SIZE(d43x_calibration_sizes),
		.resolutions = d43x_calibration_sizes,
	},
};

static const struct ds5_format ds5_y_formats_40x[] = {
	{
		/* First format: default */
		.data_type = GMSL_CSI_DT_RAW_8,	/* Y8 */
		.mbus_code = MEDIA_BUS_FMT_Y8_1X8,
		.n_resolutions = ARRAY_SIZE(d40x_y8_sizes),
		.resolutions = d40x_y8_sizes,
	}, {
		.data_type = DS5_FW_DT_R8L8,		/* Y8I */
		.override_data_type = GMSL_CSI_DT_YUV422_8,
		.mbus_code = MEDIA_BUS_FMT_RS_Y8I_1X16,
		.n_resolutions = ARRAY_SIZE(d40x_y8_sizes),
		.resolutions = d40x_y8_sizes,
	}, {
		.data_type = GMSL_CSI_DT_RGB_888,	/* Y12I, 24-bit Calibration */
		.mbus_code = MEDIA_BUS_FMT_RGB888_1X24,
		.n_resolutions = ARRAY_SIZE(d40x_calibration_sizes),
		.resolutions = d40x_calibration_sizes,
	}, {
		.data_type = DS5_FW_CSI_PT,		/* EP3 left OV9782: activates FW CSI-PT mode */
		.override_data_type = GMSL_CSI_DT_RAW_8, /* FW remaps wire DT to RAW8 */
		.mbus_code = MEDIA_BUS_FMT_RS_SBGGR10P_1X8,
		.n_resolutions = ARRAY_SIZE(raw10p_1288x808_sizes),
		.resolutions = raw10p_1288x808_sizes,
	},
};

static const struct ds5_format ds5_y_formats_41x[] = {
	{
		/* First format: default */
		.data_type = GMSL_CSI_DT_RAW_8,	/* Y8 */
		.mbus_code = MEDIA_BUS_FMT_Y8_1X8,
		.n_resolutions = ARRAY_SIZE(y8_41x_sizes),
		.resolutions = y8_41x_sizes,
	}, {
		.data_type = DS5_FW_DT_R8L8,		/* Y8I */
		.override_data_type = GMSL_CSI_DT_YUV422_8,
		.mbus_code = MEDIA_BUS_FMT_RS_Y8I_1X16,
		.n_resolutions = ARRAY_SIZE(y8_41x_sizes),
		.resolutions = y8_41x_sizes,
	}, {
		.data_type = GMSL_CSI_DT_RGB_888,	/* Y12I, 24-bit Calibration */
		.mbus_code = MEDIA_BUS_FMT_RGB888_1X24,
		.n_resolutions = ARRAY_SIZE(d41x_calibration_sizes),
		.resolutions = d41x_calibration_sizes,
	},
};

static const struct ds5_format ds5_y_formats_45x[] = {
	{
		/* First format: default */
		.data_type = GMSL_CSI_DT_RAW_8,	/* Y8 */
		.mbus_code = MEDIA_BUS_FMT_Y8_1X8,
		.n_resolutions = ARRAY_SIZE(y8_sizes),
		.resolutions = y8_sizes,
	}, {
		.data_type = DS5_FW_DT_R8L8,		/* Y8I */
		.override_data_type = GMSL_CSI_DT_YUV422_8,
		.mbus_code = MEDIA_BUS_FMT_RS_Y8I_1X16,
		.n_resolutions = ARRAY_SIZE(y8_sizes),
		.resolutions = y8_sizes,
	}, {
		.data_type = GMSL_CSI_DT_RGB_888,	/* Y12I, 24-bit Calibration */
		.mbus_code = MEDIA_BUS_FMT_RGB888_1X24,
		.n_resolutions = ARRAY_SIZE(d45x_calibration_sizes),
		.resolutions = d45x_calibration_sizes,
	},
};

static const struct ds5_format ds5_41x_rgb_format = {
	.data_type = GMSL_CSI_DT_YUV422_8,	/* UYVY */
	.mbus_code = MEDIA_BUS_FMT_RS_YUYV8_1X16,
	.n_resolutions = ARRAY_SIZE(ds5_41x_rgb_sizes),
	.resolutions = ds5_41x_rgb_sizes,
};

static const struct ds5_format ds5_40x_rgb_formats[] = {
	{
		.data_type = GMSL_CSI_DT_YUV422_8,	/* UYVY */
		.mbus_code = MEDIA_BUS_FMT_RS_YUYV8_1X16,
		.n_resolutions = ARRAY_SIZE(d40x_rgb_sizes),
		.resolutions = d40x_rgb_sizes,
	}, {
		.data_type = DS5_FW_CSI_PT,	/* activates FW CSI-PT mode */
		.override_data_type = GMSL_CSI_DT_RAW_8, /* FW remaps wire DT to RAW8 */
		.mbus_code = MEDIA_BUS_FMT_RS_SBGGR10P_1X8,
		.n_resolutions = ARRAY_SIZE(raw10p_1288x808_sizes),
		.resolutions = raw10p_1288x808_sizes,
	},
};

static const struct ds5_format ds5_rlt_rgb_format = {
	.data_type = GMSL_CSI_DT_YUV422_8,	/* UYVY */
	.mbus_code = MEDIA_BUS_FMT_RS_YUYV8_1X16,
	.n_resolutions = ARRAY_SIZE(ds5_rlt_rgb_sizes),
	.resolutions = ds5_rlt_rgb_sizes,
};
#define DS5_RLT_RGB_N_FORMATS 1

static const struct ds5_format ds5_onsemi_rgb_format = {
	.data_type = GMSL_CSI_DT_YUV422_8,	/* UYVY */
	.mbus_code = MEDIA_BUS_FMT_RS_YUYV8_1X16,
	.n_resolutions = ARRAY_SIZE(ds5_onsemi_rgb_sizes),
	.resolutions = ds5_onsemi_rgb_sizes,
};
#define DS5_ONSEMI_RGB_N_FORMATS 1

static const struct ds5_resolution d58x_depth_sizes[] = {
	DS5_RES(640, 360, ds5_framerate_to_90)
	DS5_RES(1280, 960, ds5_framerate_to_60)
	DS5_RES(1280, 720, ds5_framerate_to_60)
	DS5_RES(848, 480, ds5_framerate_to_60)
	DS5_RES(640, 480, ds5_framerate_to_90)
	DS5_RES(480, 270, ds5_framerate_to_90)
	DS5_RES(424, 240, ds5_framerate_to_90)
	DS5_RES(256, 144, ds5_framerate_90)
};

static const struct ds5_resolution d58x_y8_sizes[] = {
	DS5_RES(640, 360, ds5_framerate_to_90)
	DS5_RES(1280, 960, ds5_framerate_to_60)
	DS5_RES(1280, 720, ds5_framerate_to_60)
	DS5_RES(848, 480, ds5_framerate_to_60)
	DS5_RES(640, 480, ds5_framerate_to_90)
	DS5_RES(480, 270, ds5_framerate_to_90)
	DS5_RES(424, 240, ds5_framerate_to_90)
	DS5_RES(256, 144, ds5_framerate_90)
};

static const struct ds5_resolution d58x_calibration_sizes[] = {
	DS5_RES(1600, 1300, ds5_framerate_15_25)
};

static const struct ds5_resolution d58x_rgb_sizes[] = {
	DS5_RES(640, 360, ds5_framerate_to_90)
	DS5_RES(1280, 960, ds5_framerate_to_60)
	DS5_RES(1280, 720, ds5_framerate_to_60)
	DS5_RES(848, 480, ds5_framerate_to_60)
	DS5_RES(640, 480, ds5_framerate_to_90)
	DS5_RES(480, 270, ds5_framerate_to_90)
	DS5_RES(424, 240, ds5_framerate_to_90)
};

static const struct ds5_format ds5_depth_formats_d58x[] = {
	{
		.data_type = DS5_FW_DT_Z16,		/* Z16 */
		.override_data_type = GMSL_CSI_DT_YUV422_8,
		.mbus_code = MEDIA_BUS_FMT_UYVY8_1X16,
		.n_resolutions = ARRAY_SIZE(d58x_depth_sizes),
		.resolutions = d58x_depth_sizes,
	}, {
		.data_type = GMSL_CSI_DT_RAW_8,		/* Y8 */
		.mbus_code = MEDIA_BUS_FMT_Y8_1X8,
		.n_resolutions = ARRAY_SIZE(d58x_depth_sizes),
		.resolutions = d58x_depth_sizes,
	},
};

static const struct ds5_format ds5_y_formats_d58x[] = {
	{
		/* First format: default */
		.data_type = GMSL_CSI_DT_RAW_8,		/* Y8 */
		.mbus_code = MEDIA_BUS_FMT_Y8_1X8,
		.n_resolutions = ARRAY_SIZE(d58x_y8_sizes),
		.resolutions = d58x_y8_sizes,
	}, {
		.data_type = DS5_FW_DT_R8L8,		/* Y8I */
		.override_data_type = GMSL_CSI_DT_YUV422_8,
		.mbus_code = MEDIA_BUS_FMT_RS_Y8I_1X16,
		.n_resolutions = ARRAY_SIZE(d58x_y8_sizes),
		.resolutions = d58x_y8_sizes,
	}, {
		.data_type = GMSL_CSI_DT_RAW_16,
		.mbus_code = MEDIA_BUS_FMT_ARGB8888_1X32,
		.n_resolutions = ARRAY_SIZE(d58x_calibration_sizes),
		.resolutions = d58x_calibration_sizes,
	},
};

static const struct ds5_format ds5_rgb_formats_d58x[] = {
	{
		/* First format: default */
		.data_type = GMSL_CSI_DT_YUV422_8,	/* UYVY */
		.mbus_code = MEDIA_BUS_FMT_RS_YUYV8_1X16,
		.n_resolutions = ARRAY_SIZE(d58x_rgb_sizes),
		.resolutions = d58x_rgb_sizes,
	}, {
		/* Flat NV12 bytes use RAW8 as an opaque 8-bit CSI carrier. */
		.data_type = GMSL_CSI_DT_YUV420_8,
		.override_data_type = GMSL_CSI_DT_RAW_8,
		.mbus_code = MEDIA_BUS_FMT_RS_NV12_FLAT_1X8,
		.n_resolutions = ARRAY_SIZE(d58x_rgb_sizes),
		.resolutions = d58x_rgb_sizes,
	}, {
		/* RGB calibration: unpacked GRBG10, one little-endian
		 * 10-bit sample per 16-bit container, 2 bytes/pixel.
		 */
		.data_type = GMSL_CSI_DT_RAW_16,
		.mbus_code = MEDIA_BUS_FMT_SGRBG16_1X16,
		.n_resolutions = ARRAY_SIZE(d58x_calibration_sizes),
		.resolutions = d58x_calibration_sizes,
	},
};

static const struct ds5_variant ds5_variants[] = {
	[DS5_DS5U] = {
		.formats = ds5_y_formats_ds5u,
		.n_formats = ARRAY_SIZE(ds5_y_formats_ds5u),
	},
};

static const struct ds5_format ds5_imu_formats[] = {
	{
		/* First format: default */
		.data_type = GMSL_CSI_DT_RAW_8,	/* IMU DT */
		.mbus_code = MEDIA_BUS_FMT_Y8_1X8,
		.n_resolutions = ARRAY_SIZE(ds5_size_imu),
		.resolutions = ds5_size_imu,
	},
};

static const struct ds5_format ds5_imu_formats_extended[] = {
	{
		/* First format: default */
		.data_type = GMSL_CSI_DT_RAW_8,	/* IMU DT */
		.mbus_code = MEDIA_BUS_FMT_Y8_1X8,
		.n_resolutions = ARRAY_SIZE(ds5_size_imu_extended),
		.resolutions = ds5_size_imu_extended,
	},
};

static const struct ds5_format d58x_imu_formats_extended_tunnel_mode[] = {
	{
		/* First format: default */
		.data_type = GMSL_CSI_DT_RAW_8,	/* IMU DT */
		.mbus_code = MEDIA_BUS_FMT_Y8_1X8,
		.n_resolutions = ARRAY_SIZE(d58x_size_imu_extended_tunnel_mode),
		.resolutions = d58x_size_imu_extended_tunnel_mode,
	},
};

static const struct ds5_format ds5_imu_formats_extended_d58x_pixel_mode[] = {
	{
		/* First format: default */
		.data_type = GMSL_CSI_DT_RAW_8,	/* IMU DT */
		.mbus_code = MEDIA_BUS_FMT_Y8_1X8,
		.n_resolutions = ARRAY_SIZE(ds5_size_imu_extended_d58x_pixel_mode),
		.resolutions = ds5_size_imu_extended_d58x_pixel_mode,
	},
};

static const struct v4l2_mbus_framefmt ds5_mbus_framefmt_template = {
	.width = 0,
	.height = 0,
	.code = MEDIA_BUS_FMT_FIXED,
	.field = V4L2_FIELD_NONE,
	.colorspace = V4L2_COLORSPACE_DEFAULT,
	.ycbcr_enc = V4L2_YCBCR_ENC_DEFAULT,
	.quantization = V4L2_QUANTIZATION_DEFAULT,
	.xfer_func = V4L2_XFER_FUNC_DEFAULT,
};

/* Assign the built-in per-SKU format tables to @state's four sensors and
 * drop their control records. Used at probe when the camera serves no
 * descriptor, and by the post-HW-reset reload when it stops serving one.
 * Pure pointer assignment - no I2C.
 */
void ds5_apply_builtin_tables(struct ds5 *state, u16 dev_type)
{
	struct ds5_sensor *sensors[] = {
		&state->depth.sensor, &state->ir.sensor,
		&state->rgb.sensor, &state->imu.sensor,
	};
	struct ds5_sensor *sensor;
	unsigned int i;

	/* No records: dispatch takes the built-in arms */
	for (i = 0; i < ARRAY_SIZE(sensors); i++) {
		sensors[i]->desc_ctrls = NULL;
		sensors[i]->n_desc_ctrls = 0;
	}

	sensor = &state->depth.sensor;
	switch (dev_type) {
	case DS5_DEVICE_TYPE_D41X:
		sensor->formats = ds5_depth_formats_d41x;
		break;
	case DS5_DEVICE_TYPE_D40X:
		sensor->formats = ds5_depth_formats_d40x;
		break;
	case DS5_DEVICE_TYPE_D43X:
		sensor->formats = ds5_depth_formats_d43x;
		break;
	case DS5_DEVICE_TYPE_D45X:
		sensor->formats = ds5_depth_formats_d43x;
		break;
	case DS5_DEVICE_TYPE_D58X:
		sensor->formats = ds5_depth_formats_d58x;
		break;
	default:
		dev_warn(&state->client->dev,
			 "%s(): unknown device type 0x%x, using D43X format tables\n",
			 __func__, dev_type);
		sensor->formats = ds5_depth_formats_d43x;
	}
	sensor->n_formats = 1;
	sensor->mux_pad = DS5_MUX_PAD_DEPTH;

	sensor = &state->ir.sensor;
	switch (dev_type) {
	case DS5_DEVICE_TYPE_D40X:
		sensor->formats = ds5_y_formats_40x;
		sensor->n_formats = ARRAY_SIZE(ds5_y_formats_40x);
		break;
	case DS5_DEVICE_TYPE_D41X:
		sensor->formats = ds5_y_formats_41x;
		sensor->n_formats = ARRAY_SIZE(ds5_y_formats_41x);
		break;
	case DS5_DEVICE_TYPE_D45X:
		sensor->formats = ds5_y_formats_45x;
		sensor->n_formats = ARRAY_SIZE(ds5_y_formats_45x);
		break;
	case DS5_DEVICE_TYPE_D58X:
		sensor->formats = ds5_y_formats_d58x;
		sensor->n_formats = ARRAY_SIZE(ds5_y_formats_d58x);
		break;
	default:
		sensor->formats = state->variant->formats;
		sensor->n_formats = state->variant->n_formats;
	}
	sensor->mux_pad = DS5_MUX_PAD_IR;

	sensor = &state->rgb.sensor;
	switch (dev_type) {
	case DS5_DEVICE_TYPE_D43X:
		sensor->formats = &ds5_onsemi_rgb_format;
		sensor->n_formats = DS5_ONSEMI_RGB_N_FORMATS;
		break;
	case DS5_DEVICE_TYPE_D41X:
		sensor->formats = &ds5_41x_rgb_format;
		sensor->n_formats = DS5_RLT_RGB_N_FORMATS;
		break;
	case DS5_DEVICE_TYPE_D40X:
		sensor->formats = ds5_40x_rgb_formats;
		sensor->n_formats = ARRAY_SIZE(ds5_40x_rgb_formats);
		break;
	case DS5_DEVICE_TYPE_D45X:
		sensor->formats = &ds5_rlt_rgb_format;
		sensor->n_formats = DS5_RLT_RGB_N_FORMATS;
		break;
	case DS5_DEVICE_TYPE_D58X:
		sensor->formats = ds5_rgb_formats_d58x;
		sensor->n_formats = ARRAY_SIZE(ds5_rgb_formats_d58x);
		break;
	default:
		sensor->formats = &ds5_onsemi_rgb_format;
		sensor->n_formats = DS5_ONSEMI_RGB_N_FORMATS;
	}
	sensor->mux_pad = DS5_MUX_PAD_RGB;

	sensor = &state->imu.sensor;
	/* Firmware 5.16 (0x0510) and later report 32-bit IMU axis values. D58x
	 * always carries the 38-byte extended record; in serdes pixel mode the
	 * line is zero-padded to 256 to meet GMSL2 minimum sync spacing.
	 */
	if (dev_type == DS5_DEVICE_TYPE_D58X) {
		if (state->d58x_pixel_mode)
			sensor->formats = ds5_imu_formats_extended_d58x_pixel_mode;
		else
			sensor->formats = d58x_imu_formats_extended_tunnel_mode;
	} else if (state->fw_version >= 0x510) {
		sensor->formats = ds5_imu_formats_extended;
	} else {
		sensor->formats = ds5_imu_formats;
	}
	sensor->n_formats = 1;
	sensor->mux_pad = DS5_MUX_PAD_IMU;
}

/* Get readable sensor name */
static const char *ds5_get_sensor_name(struct ds5 *state)
{
	static const char * const sensor_name[DS5_ROLE_ANY + 1] = {
		[DS5_MUX_PAD_EXTERNAL] = "unknown",
		[DS5_ROLE_ANY] = "ANY",
		[DS5_MUX_PAD_DEPTH] = "DEPTH",
		[DS5_MUX_PAD_RGB] = "RGB",
		[DS5_MUX_PAD_IR] = "Y8",
		[DS5_MUX_PAD_IMU] = "IMU",
	};

	return sensor_name[state->role];
}

static void ds5_set_state_last_set(struct ds5 *state)
{
	struct ds5_sensor *sensor = ds5_role_sensor(state, state->role);

	 dev_dbg(&state->client->dev, "%s(): %s\n",
		__func__, ds5_get_sensor_name(state));

	/* One serving every stream starts on depth, the camera's owner. */
	state->mux.last_set = sensor ? sensor : &state->depth.sensor;
}

static u16 ds5_resolution_default_framerate(const struct ds5_resolution *res)
{
	unsigned int i;

	for (i = 0; i < res->n_framerates; i++)
		if (res->framerates[i] == ds5_framerate_30)
			return ds5_framerate_30;

	return res->framerates[0];
}

/* This is needed for .get_fmt()
 * and if streaming is started without .set_fmt()
 */
static void ds5_sensor_format_init(struct ds5_sensor *sensor)
{
	const struct ds5_format *fmt;
	struct v4l2_mbus_framefmt *ffmt;

	if (sensor->config.format)
		return;

	dev_dbg(sensor->sd.dev, "%s(): on pad %u\n", __func__, sensor->mux_pad);

	ffmt = &sensor->format;
	*ffmt = ds5_mbus_framefmt_template;
	/* Use the first format */
	fmt = sensor->formats;
	ffmt->code = fmt->mbus_code;
	/* and the first resolution */
	ffmt->width = fmt->resolutions->width;
	ffmt->height = fmt->resolutions->height;

	sensor->config.format = fmt;
	sensor->config.resolution = fmt->resolutions;
	/* Set default framerate to 30, or to 1st one if not supported */
	sensor->config.framerate =
		ds5_resolution_default_framerate(sensor->config.resolution);
}

/* The formats/n_formats pair is republished at runtime by the post-reset
 * descriptor reload under ds5_dev->lock; readers snapshot under the same lock.
 */
static int ds5_sensor_enum_mbus_code(struct v4l2_subdev *sd,
#if LINUX_VERSION_CODE < KERNEL_VERSION(5, 15, 10)
				     struct v4l2_subdev_pad_config *cfg,
#else
				     struct v4l2_subdev_state *v4l2_state,
#endif
				     struct v4l2_subdev_mbus_code_enum *mce)
{
	struct ds5_sensor *sensor = container_of(sd, struct ds5_sensor, sd);
	struct ds5 *state = v4l2_get_subdevdata(sd);
	int ret = 0;

	dev_dbg(sensor->sd.dev, "%s(): sensor %s pad: %d index: %d\n",
		__func__, sensor->sd.name, mce->pad, mce->index);
	if (mce->pad)
		return -EINVAL;

	mutex_lock(&state->ds5_dev->lock);
	if (mce->index >= sensor->n_formats)
		ret = -EINVAL;
	else
		mce->code = sensor->formats[mce->index].mbus_code;
	mutex_unlock(&state->ds5_dev->lock);

	return ret;
}

static int ds5_sensor_enum_frame_size(struct v4l2_subdev *sd,
#if LINUX_VERSION_CODE < KERNEL_VERSION(5, 15, 10)
		struct v4l2_subdev_pad_config *cfg,
#else
		struct v4l2_subdev_state *v4l2_state,
#endif
		struct v4l2_subdev_frame_size_enum *fse)
{
	struct ds5_sensor *sensor = container_of(sd, struct ds5_sensor, sd);
	struct ds5 *state = v4l2_get_subdevdata(sd);
	const struct ds5_format *fmt;
	unsigned int i;

	dev_dbg(sensor->sd.dev, "%s(): sensor %s is %s\n",
		__func__, sensor->sd.name, ds5_get_sensor_name(state));

	/* Table contents are immutable; only the pair needs the lock. */
	mutex_lock(&state->ds5_dev->lock);
	for (i = 0, fmt = sensor->formats; i < sensor->n_formats; i++, fmt++)
		if (fse->code == fmt->mbus_code)
			break;

	if (i == sensor->n_formats) {
		mutex_unlock(&state->ds5_dev->lock);
		return -EINVAL;
	}
	mutex_unlock(&state->ds5_dev->lock);

	if (fse->index >= fmt->n_resolutions)
		return -EINVAL;

	fse->min_width = fse->max_width = fmt->resolutions[fse->index].width;
	fse->min_height = fse->max_height = fmt->resolutions[fse->index].height;

	return 0;
}

static int ds5_sensor_enum_frame_interval(struct v4l2_subdev *sd,
#if LINUX_VERSION_CODE < KERNEL_VERSION(5, 15, 10)
		struct v4l2_subdev_pad_config *cfg,
#else
		struct v4l2_subdev_state *v4l2_state,
#endif
		struct v4l2_subdev_frame_interval_enum *fie)
{
	struct ds5_sensor *sensor = container_of(sd, struct ds5_sensor, sd);
	struct ds5 *state = v4l2_get_subdevdata(sd);
	const struct ds5_format *fmt;
	const struct ds5_resolution *res;
	unsigned int i;

	mutex_lock(&state->ds5_dev->lock);
	for (i = 0, fmt = sensor->formats; i < sensor->n_formats; i++, fmt++)
		if (fie->code == fmt->mbus_code)
			break;

	if (i == sensor->n_formats) {
		mutex_unlock(&state->ds5_dev->lock);
		return -EINVAL;
	}
	mutex_unlock(&state->ds5_dev->lock);

	for (i = 0, res = fmt->resolutions; i < fmt->n_resolutions; i++, res++)
		if (res->width == fie->width && res->height == fie->height)
			break;

	if (i == fmt->n_resolutions)
		return -EINVAL;

	if (fie->index >= res->n_framerates)
		return -EINVAL;

	fie->interval.numerator = 1;
	fie->interval.denominator = res->framerates[fie->index];

	return 0;
}

static int ds5_sensor_get_fmt(struct v4l2_subdev *sd,
#if LINUX_VERSION_CODE < KERNEL_VERSION(5, 15, 10)
		struct v4l2_subdev_pad_config *cfg,
#else
		struct v4l2_subdev_state *v4l2_state,
#endif
		struct v4l2_subdev_format *fmt)
{
	struct ds5_sensor *sensor = container_of(sd, struct ds5_sensor, sd);
	struct ds5 *state = v4l2_get_subdevdata(sd);
	int ret = 0;

	if (fmt->pad)
		return -EINVAL;

	mutex_lock(&state->lock);

	if (fmt->which == V4L2_SUBDEV_FORMAT_TRY)
#if LINUX_VERSION_CODE < KERNEL_VERSION(5, 15, 10)
		fmt->format = *v4l2_subdev_get_try_format(sd, cfg, fmt->pad);
#elif LINUX_VERSION_CODE < KERNEL_VERSION(6, 8, 0)
		fmt->format = *v4l2_subdev_get_try_format(sd, v4l2_state, fmt->pad);
#else
	{
		struct v4l2_mbus_framefmt* framefmt;
		framefmt = v4l2_subdev_state_get_format(v4l2_state, fmt->pad);
		if (framefmt)
			fmt->format = *framefmt;
		else
			ret = -EINVAL;
	}
#endif
	else
		fmt->format = sensor->format;

	mutex_unlock(&state->lock);

	dev_dbg(sd->dev, "%s(): pad %x, code %x, res %ux%u\n",
			__func__, fmt->pad, fmt->format.code,
			fmt->format.width, fmt->format.height);

	return ret;
}

/* Called with state->lock held. @state is passed in, not derived from the
 * subdev: the probe path reaches this before ds5_sensor_init() sets subdevdata.
 */
static const struct ds5_format *ds5_sensor_find_format(
		struct ds5 *state,
		struct ds5_sensor *sensor,
		struct v4l2_mbus_framefmt *ffmt,
		const struct ds5_resolution **best)
{
	const struct ds5_resolution *res;
	const struct ds5_format *fmt;
	unsigned long best_delta = ~0;
	unsigned int i;

	mutex_lock(&state->ds5_dev->lock);
	for (i = 0, fmt = sensor->formats; i < sensor->n_formats; i++, fmt++) {
		if (fmt->mbus_code == ffmt->code)
			break;
	}
	if (i == sensor->n_formats) {
		/* Not found, use default */
		dev_dbg(sensor->sd.dev, "%s:%d Not found, use default\n",
			__func__, __LINE__);
		fmt = sensor->formats;
	}
	mutex_unlock(&state->ds5_dev->lock);
	dev_dbg(sensor->sd.dev, "%s(): mbus_code = %x, code = %x\n",
		__func__, fmt->mbus_code, ffmt->code);
	for (i = 0, res = fmt->resolutions; i < fmt->n_resolutions; i++, res++) {
		unsigned long delta = abs(ffmt->width * ffmt->height -
				res->width * res->height);
		if (delta < best_delta) {
			best_delta = delta;
			*best = res;
		}
	}

	ffmt->code = fmt->mbus_code;
	ffmt->width = (*best)->width;
	ffmt->height = (*best)->height;

	ffmt->field = V4L2_FIELD_NONE;
	/* Should we use V4L2_COLORSPACE_RAW for Y12I? */
	ffmt->colorspace = V4L2_COLORSPACE_SRGB;

	return fmt;
}

#define MIPI_CSI2_TYPE_NULL	0x10
#define MIPI_CSI2_TYPE_BLANKING		0x11
#define MIPI_CSI2_TYPE_EMBEDDED8	0x12
#define MIPI_CSI2_TYPE_YUV422_8		0x1e
#define MIPI_CSI2_TYPE_YUV422_10	0x1f
#define MIPI_CSI2_TYPE_RGB565	0x22
#define MIPI_CSI2_TYPE_RGB888	0x24
#define MIPI_CSI2_TYPE_RAW6	0x28
#define MIPI_CSI2_TYPE_RAW7	0x29
#define MIPI_CSI2_TYPE_RAW8	0x2a
#define MIPI_CSI2_TYPE_RAW10	0x2b
#define MIPI_CSI2_TYPE_RAW12	0x2c
#define MIPI_CSI2_TYPE_RAW14	0x2d
/* 1-8 */
#define MIPI_CSI2_TYPE_USER_DEF(i)	(0x30 + (i) - 1)

static u16 __ds5_probe_framerate(const struct ds5_resolution *res, u16 target);

static int __ds5_sensor_set_fmt(struct ds5 *state, struct ds5_sensor *sensor,
#if LINUX_VERSION_CODE < KERNEL_VERSION(5, 15, 10)
		struct v4l2_subdev_pad_config *cfg,
#else
		struct v4l2_subdev_state *v4l2_state,
#endif
		struct v4l2_subdev_format *fmt)
{
	struct v4l2_mbus_framefmt *mf;// = &fmt->format;
	int ret = 0;

	dev_dbg(sensor->sd.dev, "%s(): state %p, "
		"sensor %p, fmt %p, fmt->format %p\n",
		__func__, state, sensor, fmt,  &fmt->format);

	mf = &fmt->format;

	if (fmt->pad)
		return -EINVAL;

	mutex_lock(&state->lock);

	sensor->config.format = ds5_sensor_find_format(state, sensor, mf,
						       &sensor->config.resolution);
	if (sensor->config.framerate)
		sensor->config.framerate = __ds5_probe_framerate(
			sensor->config.resolution, sensor->config.framerate);
	else
		sensor->config.framerate =
			ds5_resolution_default_framerate(sensor->config.resolution);

#if LINUX_VERSION_CODE < KERNEL_VERSION(5, 15, 10)
	if (cfg && fmt->which == V4L2_SUBDEV_FORMAT_TRY)
		*v4l2_subdev_get_try_format(&sensor->sd, cfg, fmt->pad) = *mf;
#else
	if (v4l2_state && fmt->which == V4L2_SUBDEV_FORMAT_TRY)
#if LINUX_VERSION_CODE < KERNEL_VERSION(6, 8, 0)
		*v4l2_subdev_get_try_format(&sensor->sd, v4l2_state, fmt->pad) = *mf;
#else
	{
		struct v4l2_mbus_framefmt* framefmt = v4l2_subdev_state_get_format(v4l2_state, fmt->pad);
		if (framefmt)
			*framefmt = *mf;
		else
			ret = -EINVAL;
	}
#endif
#endif

	else
// FIXME: use this format in .s_stream()
		sensor->format = *mf;

	state->mux.last_set = sensor;

	mutex_unlock(&state->lock);
	return ret;
}

static int ds5_sensor_set_fmt(struct v4l2_subdev *sd,
#if LINUX_VERSION_CODE < KERNEL_VERSION(5, 15, 10)
		struct v4l2_subdev_pad_config *cfg,
#else
		struct v4l2_subdev_state *v4l2_state,
#endif
		struct v4l2_subdev_format *fmt)
{
	struct ds5_sensor *sensor = container_of(sd, struct ds5_sensor, sd);
	struct ds5 *state = v4l2_get_subdevdata(sd);
#if LINUX_VERSION_CODE < KERNEL_VERSION(5, 15, 10)
	return __ds5_sensor_set_fmt(state, sensor, cfg, fmt);
#else
	return __ds5_sensor_set_fmt(state, sensor, v4l2_state, fmt);
#endif
}

#ifdef CONFIG_VIDEO_D4XX_SERDES
/*
 * Resolve the serializer pipe id for the current SerDes topology:
 *   - MAX96717 serializer: ser_pipe_id = 2 (fixed)
 *   - MAX9295 serializer:  ser_pipe_id = the VC the camera sends the stream on
 */
static int serdes_get_ser_pipe_id(struct ds5 *state, int ser_vc_id)
{
	if (ds5_ser_is_max96717(state))
		return MAX96717_PIPE_ID;

	return ser_vc_id;
}

/* The VC the camera sends a stream on: a MAX9296 pipe takes only the VC of its number */
static int ds5_pipe_vc_id(struct ds5 *state, int pipe_id, int ser_vc_id)
{
	return ds5_dser_is_max9296(state) ? pipe_id : ser_vc_id;
}

/* Takes serdes_lock__ itself: the serializer write may wait out a sibling's link
 * one-shot, and must not hold back the siblings' deserializer setup meanwhile. */
static int ds5_setup_pipeline(struct ds5 *state, u8 data_type1, u8 data_type2,
			      int pipe_id, u32 vc_id, int ser_vc_id,
			      bool *ser_pipe_setup_attempted)
{
	int ret = 0;
	/* ser_pipe_id depends on both the serializer and the deserializer
	 * (see serdes_get_ser_pipe_id()). */
	int pipe_vc_id = ds5_pipe_vc_id(state, pipe_id, ser_vc_id);
	int ser_pipe_id = serdes_get_ser_pipe_id(state, pipe_vc_id);

	mutex_lock(&serdes_lock__);
	ret |= state->dser_ops->bind_ser_to_dser_pipe(state->dser_dev, pipe_id, ser_pipe_id,
				state->gmsl_link);
	dev_dbg(&state->client->dev,
			"set ser pipe %d, dser pipe %d, data_type1: 0x%x, data_type2: 0x%x, link: %u, ser_vc_id: %u, vc_id: %u\n",
			ser_pipe_id, pipe_id, data_type1, data_type2, state->gmsl_link,
			ser_vc_id, vc_id);
	/* A failed set_pipe may still arm the VC. Keep this attempt across
	 * retries so a later allocation error cannot skip its cleanup. */
	*ser_pipe_setup_attempted = true;
	ret |= state->dser_ops->set_pipe(state->dser_dev, pipe_id,
				data_type1, data_type2, state->gmsl_link, ser_vc_id);
	mutex_unlock(&serdes_lock__);
	/* The serializer is reached over the link, which a one-shot drops (RSDSO-21053). */
	ds5_dfu_read_lock(&ds5_io_sem);
	ret |= state->ser_ops->set_pipe(state->ser_dev, ser_pipe_id,
				data_type1, data_type2, pipe_vc_id);
	ds5_dfu_read_unlock(&ds5_io_sem);
	if (ret)
		dev_warn(&state->client->dev,
			 "failed to set pipe %d, data_type1: 0x%x, data_type2: 0x%x, vc_id: %u\n",
			 pipe_id, data_type1, data_type2, vc_id);

	return ret;
}
#endif

static void ds5_config_cache_clear(struct ds5_sensor *sensor)
{
	sensor->cached_dt_value = 0xFFFF;
	sensor->cached_md_value = 0xFFFF;
	sensor->cached_override_value = 0xFFFF;
	sensor->cached_fps_value = 0xFFFF;
	sensor->cached_width_value = 0xFFFF;
	sensor->cached_height_value = 0xFFFF;
}

static void ds5_invalidate_sensor(struct ds5 *state, struct ds5_sensor *sensor)
{
	ds5_config_cache_clear(sensor);
	/* Do NOT release SERDES pipes or clear pipe_id here.
	 * Preserve the existing pipe_id so that ds5_configure() can
	 * release-then-reallocate the pipe at stream-start time.
	 * Clearing pipe_data_type forces ds5_configure() to enter the
	 * re-allocation path (data_type mismatch triggers pipe setup).
	 */
	sensor->pipe_data_type1 = 0;
	sensor->pipe_data_type2 = 0;
	sensor->pipe_vc_id = 0xFFFF;
}

/* A reset stales every stream of the camera. An instance pinned to one drops
 * its own; one serving every stream has no sibling to drop the others.
 */
static void ds5_invalidate_stale(struct ds5 *state, struct ds5_sensor *sensor)
{
	enum ds5_mux_pad role;

	if (state->role != DS5_ROLE_ANY) {
		ds5_invalidate_sensor(state, sensor);
		sensor->streaming = false;
		return;
	}

	for (role = DS5_MUX_PAD_DEPTH; role < DS5_MUX_PAD_COUNT; role++) {
		sensor = ds5_role_sensor(state, role);
		ds5_invalidate_sensor(state, sensor);
		sensor->streaming = false;
	}
}

static u8 ds5_wire_data_type(const struct ds5_format *format)
{
	return format->override_data_type ? format->override_data_type :
		format->data_type;
}

#ifdef CONFIG_VIDEO_D4XX_SERDES
static int ds5_release_pipe_for_reconfigure(struct ds5 *state,
					    struct ds5_sensor *sensor)
{
	int ret;

	mutex_lock(&serdes_lock__);
	if (sensor->pipe_id < 0) {
		mutex_unlock(&serdes_lock__);
		return 0;
	}
	ret = state->dser_ops->release_pipe(state->dser_dev, sensor->pipe_id);
	mutex_unlock(&serdes_lock__);
	if (ret < 0)
		dev_warn(&state->client->dev, "release pipe %d before reconfigure failed: %d\n",
			 sensor->pipe_id, ret);
	return ret;
}

/* One-shot reset of this camera's GMSL link; false if the deserializer has no
 * such op. A reset drops the link (~43 ms), so camera transfers wait it out
 * (RSDSO-21053).
 */
static bool ds5_reset_oneshot_link(struct ds5 *state)
{
	if (!state->dser_ops->reset_oneshot_link)
		return false;
	ds5_dfu_write_lock(&ds5_io_sem);
	state->dser_ops->reset_oneshot_link(state->dser_dev, state->gmsl_link);
	ds5_dfu_write_unlock(&ds5_io_sem);
	return true;
}
#endif

static int ds5_configure(struct ds5 *state, enum ds5_mux_pad role,
			 bool *ser_pipe_setup_attempted)
{
	struct ds5_sensor *sensor;
	u16 md_fmt, vc_id;
#ifdef CONFIG_VIDEO_D4XX_SERDES
	u16 data_type1, data_type2;
	bool is_calib = 0;
	int ser_vc_id, pipe_id;
#endif
	u16 md_vc = 0;
	u16 dt_addr, md_addr, override_addr, fps_addr, width_addr, height_addr;
	u16 dt_value = 0;
	u16 md_value = 0;
	u16 fps_value = 0;
	u16 width_value = 0;
	u16 height_value = 0;
	int ret;

	if (role == DS5_MUX_PAD_DEPTH) {
		sensor = &state->depth.sensor;
		dt_addr = DS5_DEPTH_STREAM_DT;
		md_addr = DS5_DEPTH_STREAM_MD;
		override_addr = DS5_DEPTH_OVERRIDE;
		fps_addr = DS5_DEPTH_FPS;
		width_addr = DS5_DEPTH_RES_WIDTH;
		height_addr = DS5_DEPTH_RES_HEIGHT;
	} else if (role == DS5_MUX_PAD_RGB) {
		sensor = &state->rgb.sensor;
		dt_addr = DS5_RGB_STREAM_DT;
		md_addr = DS5_RGB_STREAM_MD;
		override_addr = DS5_RGB_OVERRIDE;
		fps_addr = DS5_RGB_FPS;
		width_addr = DS5_RGB_RES_WIDTH;
		height_addr = DS5_RGB_RES_HEIGHT;
	} else if (role == DS5_MUX_PAD_IR) {
		sensor = &state->ir.sensor;
		dt_addr = DS5_IR_STREAM_DT;
		md_addr = DS5_IR_STREAM_MD;
		override_addr = DS5_IR_OVERRIDE;
		fps_addr = DS5_IR_FPS;
		width_addr = DS5_IR_RES_WIDTH;
		height_addr = DS5_IR_RES_HEIGHT;
	} else if (role == DS5_MUX_PAD_IMU) {
		sensor = &state->imu.sensor;
		dt_addr = DS5_IMU_STREAM_DT;
		md_addr = DS5_IMU_STREAM_MD;
		override_addr = 0;
		fps_addr = DS5_IMU_FPS;
		width_addr = DS5_IMU_RES_WIDTH;
		height_addr = DS5_IMU_RES_HEIGHT;
	} else {
		return -EINVAL;
	}

	md_fmt = ds5_metadata(state, role) ? GMSL_CSI_DT_EMBED : 0x00;

#ifdef CONFIG_VIDEO_D4XX_SERDES
	data_type1 = ds5_wire_data_type(sensor->config.format);
	data_type2 = md_fmt;
	is_calib = (role == DS5_MUX_PAD_IR && (data_type1 == GMSL_CSI_DT_RGB_888));

	vc_id = ds5_output_vc_id(state, role);
	/* vc_id is the deserializer-side VC, from DT and used by the VI graph.
	 * The serializer and the camera speak the serializer VC, which only the
	 * remap table resolves; on a max9296 it is the pipe's number instead. */
	ser_vc_id = state->dser_ops->get_ser_vc_id ?
		state->dser_ops->get_ser_vc_id(state->dser_dev, state->gmsl_link, vc_id) :
		(int)vc_id;
	if (ser_vc_id < 0) {
		dev_err(&state->client->dev, "no serializer VC for link %u dser vc %u\n",
			state->gmsl_link, vc_id);
		return ser_vc_id;
	}
	/* A node serving every stream sends stream k on serializer VC k */
	if (state->role == DS5_ROLE_ANY && ser_vc_id != (int)(role - DS5_MUX_PAD_DEPTH)) {
		dev_err(&state->client->dev,
			"link %u dser vc %u is serializer VC %d, not stream %d's: check the VC remap\n",
			state->gmsl_link, vc_id, ser_vc_id, (int)(role - DS5_MUX_PAD_DEPTH));
		return -EINVAL;
	}
	/* This start takes a held pipe over, so a camera reset must not free it. */
	mutex_lock(&serdes_lock__);
	sensor->pipe_held = false;
	mutex_unlock(&serdes_lock__);
    if (PIPE_NOT_CONFIGURED == sensor->pipe_id ||
			sensor->pipe_data_type1 != data_type1 ||
			sensor->pipe_data_type2 != data_type2 ||
			sensor->pipe_vc_id != vc_id) {
		/* Release old pipe only if it changed and was valid */
		if (sensor->pipe_id >= 0) {
			ret = ds5_release_pipe_for_reconfigure(state, sensor);
			if (ret < 0)
				return ret;
		}
		/* Serialize pipe allocation across the d4xx instances sharing the
		 * deserializer; ds5_setup_pipeline() serializes the configuration. */
		mutex_lock(&serdes_lock__);
		/* A MAX96717 sends all its VCs through one serializer pipe, so the
		 * deserializer keeps one pipe per link where it has the scheme;
		 * MAX9295, and a mode without it (-EOPNOTSUPP), take one per stream. */
		pipe_id = -EOPNOTSUPP;
		if (ds5_ser_is_max96717(state) &&
		    state->dser_ops->get_multi_vc_pipe_id)
			pipe_id =
				state->dser_ops->get_multi_vc_pipe_id(state->dser_dev,
								      state->gmsl_link);
		if (pipe_id == -EOPNOTSUPP)
			pipe_id =
				state->dser_ops->get_available_pipe_id(state->dser_dev, (int)vc_id);
		mutex_unlock(&serdes_lock__);
		if (pipe_id < 0) {
			/* Cache an allocated ID or the sentinel, never an errno:
			 * same-format retries must allocate and configure again. */
			sensor->pipe_id = PIPE_NOT_CONFIGURED;
			dev_err(&state->client->dev, "No free pipe in %s\n",state->dser_ops->name);
			return -ENOSR;
		}
		/* Keep the new allocation for cleanup, but do not reuse the
		 * previous VC until both ends of this pipe are configured.
		 */
		sensor->pipe_vc_id = 0xFFFF;
		sensor->pipe_id = pipe_id;
		ret = ds5_setup_pipeline(state, data_type1, data_type2,
					 sensor->pipe_id, vc_id, ser_vc_id,
					 ser_pipe_setup_attempted);
		// reset data path when switching to Y12I
		if (is_calib) {
			mutex_lock(&serdes_lock__);
			if (!ds5_reset_oneshot_link(state))
				state->dser_ops->reset_oneshot(state->dser_dev);
			mutex_unlock(&serdes_lock__);
		}
		if (ret < 0)
			return ret;
		dev_dbg(&state->client->dev,
				"pipe %d new  (dt1=0x%x dt2=0x%x vc=%u)\n",
				sensor->pipe_id, data_type1, data_type2, vc_id);
		sensor->pipe_data_type1 = data_type1;
		sensor->pipe_data_type2 = data_type2;
		sensor->pipe_vc_id = vc_id;
	} else {
		dev_dbg(&state->client->dev,
				"pipe %d already configured (dt1=0x%x dt2=0x%x vc=%u)\n",
				sensor->pipe_id, data_type1, data_type2, vc_id);
	}
	md_vc = ds5_pipe_vc_id(state, sensor->pipe_id, ser_vc_id);
#else /* Non-SERDES configuration */
	vc_id = (role == DS5_MUX_PAD_DEPTH) ? 0 : (role == DS5_MUX_PAD_RGB) ? 1 :
		(role == DS5_MUX_PAD_IR) ? 2 : 3;
	md_vc = vc_id;
#endif

	/* Write the DT only when it differs from the cached value: overwriting a
	 * correct DT with 0 caused INVALID_DT on subsequent attempts.
	 */
	dt_value = sensor->config.format->data_type;
	dev_dbg(&state->client->dev,
		"sensor %p: dt_value=0x%x, cached_dt_value=0x%x, cached_fps_value=%u, framerate=%u\n",
		sensor, dt_value, sensor->cached_dt_value, sensor->cached_fps_value, sensor->config.framerate);

	if (sensor->cached_dt_value != dt_value) {
		ret = ds5_write(state, dt_addr, dt_value);
		if (ret < 0)
			return ret;
		dev_dbg(&state->client->dev, "FW dt_addr[0x%04x] = 0x%02x\n",
			dt_addr, dt_value);
		sensor->cached_dt_value = dt_value;
	}

	md_value = (md_vc << 8) | md_fmt;
	if (sensor->cached_md_value != md_value) {
		ret = ds5_write(state, md_addr, md_value);
		if (ret < 0)
			return ret;
		sensor->cached_md_value = md_value;
	}

	if (override_addr != 0) {
		/* The override register always carries the wire DT. */
		dt_value = ds5_wire_data_type(sensor->config.format);
		if (sensor->cached_override_value != dt_value) {
			ret = ds5_write(state, override_addr, dt_value);
			if (ret < 0)
				return ret;
			dev_dbg(&state->client->dev,
				"FW override_addr[0x%04x] = 0x%02x\n",
				override_addr, dt_value);
			sensor->cached_override_value = dt_value;
		}
	}

	fps_value = sensor->config.framerate;
	if (sensor->cached_fps_value != fps_value) {
		ret = ds5_write(state, fps_addr, fps_value);
		if (ret < 0)
			return ret;
		sensor->cached_fps_value = fps_value;
	}

	width_value = sensor->config.resolution->width;
	if (sensor->cached_width_value != width_value) {
		ret = ds5_write(state, width_addr, width_value);
		if (ret < 0)
			return ret;
		sensor->cached_width_value = width_value;
	}

	height_value = sensor->config.resolution->height;
	if (sensor->cached_height_value != height_value) {
		ret = ds5_write(state, height_addr, height_value);
		if (ret < 0)
			return ret;
		sensor->cached_height_value = height_value;
	}

	return 0;
}

static int ds5_sensor_g_frame_interval(struct v4l2_subdev *sd,
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 8, 0)
		struct v4l2_subdev_state *state,
#endif
		struct v4l2_subdev_frame_interval *fi)
{
	struct ds5_sensor *sensor = container_of(sd, struct ds5_sensor, sd);

	if (NULL == sd || NULL == fi)
		return -EINVAL;

	fi->interval.numerator = 1;
	fi->interval.denominator = sensor->config.framerate;

	dev_dbg(sd->dev, "%s(): %s %u\n", __func__, sd->name,
			fi->interval.denominator);

	return 0;
}
static int ds5_sensor_s_frame_interval(struct v4l2_subdev *sd,
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 8, 0)
		struct v4l2_subdev_state *state,
#endif
		struct v4l2_subdev_frame_interval *fi)
{
	struct ds5_sensor *sensor = container_of(sd, struct ds5_sensor, sd);
	u16 framerate = 1;

	if (NULL == sd || NULL == fi || fi->interval.numerator == 0)
		return -EINVAL;

	framerate = fi->interval.denominator / fi->interval.numerator;
	framerate = __ds5_probe_framerate(sensor->config.resolution, framerate);
	sensor->config.framerate = framerate;
	fi->interval.numerator = 1;
	fi->interval.denominator = framerate;

	dev_dbg(sd->dev, "%s(): %s %u\n", __func__, sd->name, framerate);

	return 0;
}

static int ds5_sensor_s_stream(struct v4l2_subdev *sd, int on)
{
	struct ds5_sensor *sensor = container_of(sd, struct ds5_sensor, sd);

	dev_dbg(sensor->sd.dev, "%s(): sensor: name=%s state=%d\n",
		__func__, sensor->sd.name, on);

	sensor->streaming = on;

	return 0;
}

#ifdef CONFIG_VIDEO_D4XX_SERDES
static int ds5_d585f_reconnect(struct ds5 *state, bool verify);
#endif

/*
 * Admit the operation before accessing the serializer, then drop io_sem
 * before recovery takes it exclusively.
 */
static int ds5_prepare_access(struct ds5 *state, bool verify)
{
	int ret;

	ds5_dfu_read_lock(&ds5_io_sem);
	ret = ds5_check_i2c_access(state, false);
	ds5_dfu_read_unlock(&ds5_io_sem);
#ifdef CONFIG_VIDEO_D4XX_SERDES
	if (!ret)
		ret = ds5_d585f_reconnect(state, verify);
#endif
	return ret;
}

static int ds5_stream_set(struct ds5 *state, struct ds5_sensor *sensor, int on);
static int ds5_drop_active_pipe(struct ds5 *state, struct ds5_sensor *sensor);

static int ds5_stream_set_guarded(struct ds5 *state, struct ds5_sensor *sensor,
				  int on)
{
	int ret;

	ds5_dfu_read_lock(&ds5_maintenance_sem);
	ret = ds5_prepare_access(state, on);
	if (!ret) {
		ret = ds5_stream_set(state, sensor, on);
	} else if (!on) {
		/* mux_init/SerDes setup initialize sensor and ops before registration. */
		/* VI tears down capture even when s_stream(0) returns an error.
		 * Drop its host pipe and defer serializer stop until FW is idle.
		 * Retain the camera streaming flag so the link is not flushed.
		 */
#ifdef CONFIG_VIDEO_D4XX_SERDES
		if (sensor->pipe_id >= 0) {
			(void)ds5_drop_active_pipe(state, sensor);
		}
#endif
		sensor->streaming = false;
	}
	ds5_dfu_read_unlock(&ds5_maintenance_sem);
	return ret;
}

static int ds5_mux_s_stream_guarded(struct v4l2_subdev *sd, int on)
{
	struct ds5 *state = container_of(sd, struct ds5, mux.sd.subdev);

	/* A node streams its role's sensor. One serving every stream is told
	 * which through enable_streams.
	 */
	if (state->role == DS5_ROLE_ANY)
		return -EINVAL;

	return ds5_stream_set_guarded(state, state->mux.last_set, on);
}

static const struct v4l2_subdev_video_ops ds5_sensor_video_ops = {
#if LINUX_VERSION_CODE < KERNEL_VERSION(6, 8, 0)
	.g_frame_interval	= ds5_sensor_g_frame_interval,
	.s_frame_interval	= ds5_sensor_s_frame_interval,
#endif
	.s_stream		= ds5_sensor_s_stream,
};

static const struct v4l2_subdev_pad_ops ds5_pad_ops = {
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 8, 0)
	.get_frame_interval	= ds5_sensor_g_frame_interval,
	.set_frame_interval	= ds5_sensor_s_frame_interval,
#endif
	.enum_mbus_code		= ds5_sensor_enum_mbus_code,
	.enum_frame_size	= ds5_sensor_enum_frame_size,
	.enum_frame_interval	= ds5_sensor_enum_frame_interval,
	.get_fmt		= ds5_sensor_get_fmt,
	.set_fmt		= ds5_sensor_set_fmt,
};

static const struct v4l2_subdev_ops ds5_subdev_ops = {
	.pad = &ds5_pad_ops,
	.video = &ds5_sensor_video_ops,
};

/* InfraRed stream Y8/Y16 */

static int ds5_hw_set_auto_exposure(struct ds5 *state, enum ds5_mux_pad role,
				    u32 base, s32 val)
{
	if (val != V4L2_EXPOSURE_APERTURE_PRIORITY &&
		val != V4L2_EXPOSURE_MANUAL)
		return -EINVAL;

	/*
	 * In firmware color auto exposure setting follow the uvc_menu_info
	 * exposure_auto_controls numbers, in drivers/media/usb/uvc/uvc_ctrl.c.
	 */
	if (role == DS5_MUX_PAD_RGB && val == V4L2_EXPOSURE_APERTURE_PRIORITY)
		val = 8;

	/*
	 * In firmware depth auto exposure on: 1, off: 0.
	 */
	if (role != DS5_MUX_PAD_RGB) {
		if (val == V4L2_EXPOSURE_APERTURE_PRIORITY)
			val = 1;
		else if (val == V4L2_EXPOSURE_MANUAL)
			val = 0;
	}

	return ds5_write(state, base | DS5_AUTO_EXPOSURE_MODE, (u16)val);
}

/*
 * Manual exposure in us
 * Depth/Y8: between 100 and 200000 (200ms)
 * Color: between 100 and 1000000 (1s)
 */
static int ds5_hw_set_exposure(struct ds5 *state, enum ds5_mux_pad role,
			       u32 base, s32 val)
{
	int ret = -1;

	if (val < 1)
		val = 1;
	if ((role == DS5_MUX_PAD_DEPTH || role == DS5_MUX_PAD_IR) && val > MAX_DEPTH_EXP)
		val = MAX_DEPTH_EXP;
	if (role == DS5_MUX_PAD_RGB && val > MAX_RGB_EXP)
		val = MAX_RGB_EXP;

	/*
	 * Color and depth uses different unit:
	 *	Color: 1 is 100 us
	 *	Depth: 1 is 1 us
	 */

	ret = ds5_write(state, base | DS5_MANUAL_EXPOSURE_MSB, (u16)(val >> 16));
	if (!ret)
		ret = ds5_write(state, base | DS5_MANUAL_EXPOSURE_LSB,
				(u16)(val & 0xffff));

	return ret;
}

#define DS5_MAX_LOG_WAIT 200
#define DS5_MAX_LOG_SLEEP 10
#define DS5_MAX_LOG_POLL (DS5_MAX_LOG_WAIT / DS5_MAX_LOG_SLEEP)

// TODO: why to use DS5_DEPTH_Y_STREAMS_DT?

#define DS5_CAMERA_CID_LOG			(DS5_CAMERA_CID_BASE+0)
#define DS5_CAMERA_CID_LASER_POWER		(DS5_CAMERA_CID_BASE+1)
#define DS5_CAMERA_CID_MANUAL_LASER_POWER	(DS5_CAMERA_CID_BASE+2)
#define DS5_CAMERA_DEPTH_CALIBRATION_TABLE_GET	(DS5_CAMERA_CID_BASE+3)
#define DS5_CAMERA_DEPTH_CALIBRATION_TABLE_SET	(DS5_CAMERA_CID_BASE+4)
#define DS5_CAMERA_COEFF_CALIBRATION_TABLE_GET	(DS5_CAMERA_CID_BASE+5)
#define DS5_CAMERA_COEFF_CALIBRATION_TABLE_SET	(DS5_CAMERA_CID_BASE+6)
#define DS5_CAMERA_CID_FW_VERSION		(DS5_CAMERA_CID_BASE+7)
#define DS5_CAMERA_CID_GVD			(DS5_CAMERA_CID_BASE+8)
#define DS5_CAMERA_CID_AE_ROI_GET		(DS5_CAMERA_CID_BASE+9)
#define DS5_CAMERA_CID_AE_ROI_SET		(DS5_CAMERA_CID_BASE+10)
#define DS5_CAMERA_CID_AE_SETPOINT_GET		(DS5_CAMERA_CID_BASE+11)
#define DS5_CAMERA_CID_AE_SETPOINT_SET		(DS5_CAMERA_CID_BASE+12)
#define DS5_CAMERA_CID_SYNC_MODE		(DS5_CAMERA_CID_BASE+16)
/* D585 2C Dual RGB Passive Depth Mode: maps to USB XU selector 0x1B */
#define D500_CAMERA_CID_PASSIVE_DEPTH		(DS5_CAMERA_CID_BASE+17)
#define DS5_CAMERA_CID_VISUAL_PRESET		(DS5_CAMERA_CID_BASE+21)

/* Sync mode public values (RSDEV-6449). FW 5.17.3.20+ maps EXTERNAL to Slave or
 * SlaveFull per platform; older FW reads 2 Slave, 3 Full Slave, 4 Snapshot.
 */
enum ds5_sync_mode {
	DS5_SYNC_MODE_DEFAULT  = 0,
	DS5_SYNC_MODE_MASTER   = 1,
	DS5_SYNC_MODE_EXTERNAL = 2,
};

/* All four version parts: 5.17.3.19 and 5.17.3.20 differ only in the build. */
#define DS5_FW_SYNC_PUBLIC_MIN		(DS5_FW_VER(5, 17, 3) << 8 | 20)
#define DS5_SYNC_WIRE_SLAVE_FULL	3
#define DS5_SYNC_WIRE_SNAPSHOT		4

/* D41X/D43X/D45X FW before 5.17.3.20 takes External as Full Slave; D40X takes Slave.
 * Read live: the DFU release's re-read can catch the bootloader's version.
 */
static bool ds5_sync_full_slave(struct ds5 *state)
{
	u16 type = READ_ONCE(state->ds5_dev->cached_device_type), ver, build;

	return (type == DS5_DEVICE_TYPE_D41X || type == DS5_DEVICE_TYPE_D43X ||
		type == DS5_DEVICE_TYPE_D45X) &&
	       !ds5_read(state, DS5_FW_VERSION, &ver) &&
	       !ds5_read(state, DS5_FW_BUILD, &build) &&
	       ((u32)ver << 16 | build) < DS5_FW_SYNC_PUBLIC_MIN;
}

#define DS5_CAMERA_CID_PWM			(DS5_CAMERA_CID_BASE+22)
#define DS5_CAMERA_CID_SOC_PVT_TEMPERATURE	(DS5_CAMERA_CID_BASE+24)
#define DS5_CAMERA_CID_PROJECTOR_TEMPERATURE	(DS5_CAMERA_CID_BASE+25)
#define DS5_CAMERA_CID_OHM_TEMPERATURE		(DS5_CAMERA_CID_BASE+26)
#define DS5_CAMERA_CID_ERROR_CODE		(DS5_CAMERA_CID_BASE+27)

/* the HWMC will remain for legacy tools compatibility,
 * HWMC_RW used for UVC compatibility
 */

/* HW reset with recovery for GMSL connections */
#define DS5_CAMERA_CID_READOUT_SHAPING	(DS5_CAMERA_CID_BASE+34)

/* Depth AE mode: single R/W control, maps to librealsense XU selector 0x11 */
#define DS5_CAMERA_CID_AE_MODE		(DS5_CAMERA_CID_BASE+35)
#define D500_CAMERA_CID_DEVICE_MODE	(DS5_CAMERA_CID_BASE + 36)
#define D500_CAMERA_CID_DUAL_RGB_AE_POLICY (DS5_CAMERA_CID_BASE + 37)
#define D500_CAMERA_CID_GYRO_SENSITIVITY (DS5_CAMERA_CID_BASE + 38)
#define D500_CAMERA_CID_ACCEL_SENSITIVITY (DS5_CAMERA_CID_BASE + 39)
/* USB Inference XU 0x01: single R/W control. */
#define D500_CAMERA_CID_OD_DISTANCE	(DS5_CAMERA_CID_BASE + 40)
/* Reserve CID offsets +41..+43 for future allocation across camera nodes. */

enum d500_device_mode {
	D500_DEVICE_MODE_3C = 0,
	D500_DEVICE_MODE_2C = 1,
};

enum d500_2c_ae_mode {
	D500_2C_AE_POLICY_AUTO = 0,
	D500_2C_AE_POLICY_DEPTH_MASTER = 1,
	D500_2C_AE_POLICY_RGB_MASTER = 2,
	D500_2C_AE_POLICY_HYBRID = 3,
};

/* Mirrors FW PARAM_DUAL_RGB_PASSIVE_DEPTH; passed through unchanged. */
enum d500_passive_depth_mode {
	D500_PASSIVE_DEPTH_DISABLED = 0,
	D500_PASSIVE_DEPTH_ALTERNATING = 1,
	D500_PASSIVE_DEPTH_FULL = 2,
};

enum d500_gyro_sensitivity {
	D500_GYRO_SENSITIVITY_2000_DPS = 0,
	D500_GYRO_SENSITIVITY_1000_DPS,
	D500_GYRO_SENSITIVITY_500_DPS,
	D500_GYRO_SENSITIVITY_250_DPS,
	D500_GYRO_SENSITIVITY_125_DPS,
};

enum d500_accel_sensitivity {
	D500_ACCEL_SENSITIVITY_3_G = 0,
	D500_ACCEL_SENSITIVITY_6_G,
	D500_ACCEL_SENSITIVITY_12_G,
	D500_ACCEL_SENSITIVITY_24_G,
};

#define D500_DEVICE_MODE_XU_BASE		0x4528
#define D500_DUAL_RGB_AE_XU_BASE	0x4530
#define D500_GYRO_SENSITIVITY_XU_BASE	0x4538
#define D500_ACCEL_SENSITIVITY_XU_BASE	0x4539
/* FW-assigned bridge address; replaces PR #702's 0x453a placeholder. */
#define D500_PASSIVE_DEPTH_XU_BASE	0x4531
/* HKR ACKs writes to registers it lacks and reads them back as this byte. */
#define D500_GMSL_READ_FILL_BYTE	0xff
#define D500_OD_DISTANCE_XU_BASE	0x4598

/* Auto-exposure algorithm types — mirrors FW ETAeType */
enum ds5_ae_type {
	DS5_AE_TYPE_LEGACY = 0,
	DS5_AE_TYPE_V2 = 1,
};

#define D500_CAMERA_CID_MINZ			(DS5_CAMERA_CID_BASE + 44)
#define D500_CAMERA_CID_DECIMATION	(DS5_CAMERA_CID_BASE + 49)
#define D500_CAMERA_CID_TEMPORAL	(DS5_CAMERA_CID_BASE + 51)
/* USB depth XU 0x10: single R/W control. */
#define D500_CAMERA_CID_ALIGNED_DEPTH	(DS5_CAMERA_CID_BASE + 55)
#define D500_MINZ_XU_BASE		0x4500
#define D500_DECIMATION_XU_BASE		0x4540
#define D500_TEMPORAL_XU_BASE		0x4568
#define D500_ALIGNED_DEPTH_XU_BASE	0x4599
/*
 * D500 DPP controls are passed between FW and userspace as the whole
 * struct d500_dpp_xu_control. The driver is only a pipe: it neither builds
 * nor validates the params, FW does. The only checks are structural: the
 * header version on read (a FW without the window answers 0xFF) and
 * param_count within the struct on write.
 */
#define D500_DPP_XU_VERSION		1

enum d500_minz_param_index {
	D500_MINZ_ENABLE = 0,
	D500_MINZ_FILTER_TYPE,
	D500_MINZ_DOWNSCALE_RATIO,
	D500_MINZ_SHIFT_MODE,
	D500_MINZ_SHIFT_PIXELS,
	D500_MINZ_THRESHOLD_MODE,
	D500_MINZ_THRESHOLD_MM,
};

struct d500_dpp_xu_header {
	u8 version;
	u8 flags;
	__le16 control_id;
} __packed;

struct d500_dpp_xu_control {
	struct d500_dpp_xu_header header;
	u8 param_count;
	u8 param_type;
	__le32 params[8];
} __packed;

struct d500_dpp_ctrl_desc {
	u16 base;
	bool idle_only;
};

static int d500_dpp_xu_read(struct ds5 *state,
			    const struct d500_dpp_ctrl_desc *desc,
			    struct d500_dpp_xu_control *control)
{
	int ret = ds5_raw_read(state, desc->base, control, sizeof(*control));

	if (ret)
		return ret;
	return control->header.version == D500_DPP_XU_VERSION ? 0 : -EOPNOTSUPP;
}

static int d500_dpp_xu_write(struct ds5 *state,
			     const struct d500_dpp_ctrl_desc *desc,
			     const struct d500_dpp_xu_control *control)
{
	return ds5_raw_write(state, desc->base, control, sizeof(*control));
}

static const struct d500_dpp_ctrl_desc d500_minz_desc = {
	.base = D500_MINZ_XU_BASE,
};

static const struct d500_dpp_ctrl_desc d500_decimation_desc = {
	.base = D500_DECIMATION_XU_BASE,
	.idle_only = true,
};

static const struct d500_dpp_ctrl_desc d500_temporal_desc = {
	.base = D500_TEMPORAL_XU_BASE,
};

static const struct d500_dpp_ctrl_desc *d500_dpp_ctrl_desc(u32 ctrl_id)
{
	switch (ctrl_id) {
	case D500_CAMERA_CID_MINZ:
		return &d500_minz_desc;
	case D500_CAMERA_CID_DECIMATION:
		return &d500_decimation_desc;
	case D500_CAMERA_CID_TEMPORAL:
		return &d500_temporal_desc;
	default:
		return NULL;
	}
}

#define DS5_HWMC_DATA			0x4900
#define DS5_HWMC_STATUS			0x4904
#define DS5_HWMC_RESP_LEN		0x4908
#define DS5_HWMC_EXEC			0x490C

#define DS5_HWMC_STATUS_OK		0
#define DS5_HWMC_STATUS_ERR		1
#define DS5_HWMC_STATUS_WIP		2
enum DS5_HWMC_ERR {
	DS5_HWMC_ERR_SUCCESS = 0,
	DS5_HWMC_ERR_CMD     = -1,
	DS5_HWMC_ERR_PARAM   = -6,
	DS5_HWMC_ERR_NODATA  = -21,
	/* Lost on the link before it ran. D58x FW with soc-rs-soc-io-drivers#1043. */
	DS5_HWMC_ERR_NOT_RUN = -70,
	DS5_HWMC_ERR_UNKNOWN = -64,
	DS5_HWMC_ERR_LAST,
};

static int ds5_hwmc_wait(struct ds5 *state, int *fw_error)
{
	int ret = 0;
	u16 status = DS5_HWMC_STATUS_WIP;
	int errorCode;

	/*
	 * RSDEV-12089: bound the poll by wall-clock (DS5_HWMC_MAX_TIME) rather than a
	 * fixed retry count. The old ~100 ms budget was too short on MIPI: a concurrent
	 * stream re-arm at low fps hogs the shared I2C bus for up to DS5_START_MAX_TIME,
	 * starving this poll so the FW's completion was missed and the command falsely
	 * returned -ETIMEDOUT (-110 in librealsense). Matches the s_stream/hw-reset
	 * deadline idiom; the happy path still returns as soon as status leaves WIP.
	 */
	unsigned long timeout = jiffies + msecs_to_jiffies(DS5_HWMC_MAX_TIME);
	bool first = true;

	*fw_error = 0;
	do {
		if (!first)
			msleep_range(1);
		first = false;
		ret = ds5_read_poll(state, DS5_HWMC_STATUS, &status);
		if (ret) {
			dev_dbg(&state->client->dev,
				"%s(): I2C read failed (%d)\n", __func__, ret);
		}
	} while (time_before(jiffies, timeout) && (ret || status == DS5_HWMC_STATUS_WIP));
	dev_dbg(&state->client->dev,
		"%s(): ret: 0x%x, status: 0x%x\n",
		__func__, ret, status);
	if (!ret) {
		if (status == DS5_HWMC_STATUS_ERR) {
			ret = ds5_raw_read(state, DS5_HWMC_DATA, &errorCode,
					   sizeof(errorCode));
			if (!ret) {
				if (!errorCode)
					return -EBADMSG;
				dev_dbg(&state->client->dev,
					"%s(): firmware error 0x%08x\n",
					__func__, errorCode);
				*fw_error = errorCode;
			}
		} else if (status == DS5_HWMC_STATUS_WIP) {
			ret = -ETIMEDOUT;
			dev_warn(&state->client->dev,
				"%s(): HWMC command timed out\n", __func__);
		} else if (status != DS5_HWMC_STATUS_OK) {
			ret = -EBADMSG;
		}
	}
	return ret;
}

static int ds5_get_hwmc(struct ds5 *state, unsigned char *data,
		u16 cmdDataLen, u16 *dataLen, bool raw_response, bool allow_empty,
		int fw_error)
{
	int ret = 0;
	u16 tmp_len = 0;

	if (!data)
		return -ENOBUFS;

	if (dataLen)
		*dataLen = 0;
	memset(data, 0, cmdDataLen);
	if (fw_error) {
		dev_dbg(&state->client->dev,
			"%s(): HWMC status not clear, ret: %d\n",
			__func__, fw_error);
		if (!raw_response)
			return -EREMOTEIO;
		if (cmdDataLen < sizeof(fw_error))
			return -ENOBUFS;
		memcpy(data, &fw_error, sizeof(fw_error));
		if (dataLen)
			*dataLen = sizeof(fw_error);
		return 0;
	}

	ret = ds5_raw_read(state, DS5_HWMC_RESP_LEN,
			&tmp_len, sizeof(tmp_len)); /* Read response length */
	if (ret)
		return -EBADMSG;

	if (tmp_len > cmdDataLen)
		return -ENOBUFS;

	/* An empty native LOG response means there are no pending logs. */
	if (!tmp_len && allow_empty)
		return 0;
	if (tmp_len < sizeof(u32)) {
		dev_err(&state->client->dev,
			"%s(): HWMC response length %u is too short\n",
			__func__, tmp_len);
		return -ENODATA;
	}

	dev_dbg(&state->client->dev,
			"%s(): HWMC read len: %d, lrs_len: %d\n",
			__func__, tmp_len, tmp_len - 4);

	ds5_raw_read_with_check(state, DS5_HWMC_DATA, data, tmp_len); /* Read response data */
	if (dataLen)
		*dataLen = tmp_len;
	return ret;
}

static int ds5_hwmc_send(struct ds5 *state,
			u16 cmdLen,
			const struct hwm_cmd *cmd)
{
	dev_dbg(&state->client->dev,
			"%s(): HWMC header: 0x%x, magic: 0x%x, opcode: 0x%x, "
			"cmdLen: %d, param1: %d, param2: %d, param3: %d, param4: %d\n",
			__func__, cmd->header, cmd->magic_word, cmd->opcode,
			cmdLen,	cmd->param1, cmd->param2, cmd->param3, cmd->param4);

	ds5_raw_write_with_check(state, DS5_HWMC_DATA, cmd, cmdLen); /* Write command data */

	ds5_write_with_check(state, DS5_HWMC_EXEC, 0x01); /* execute cmd */

	return 0;
}

/*
 * Send a command and wait until it completes.
 *
 * RSDEV-17228: an I2C access truncated on the GMSL link can lose a command.
 * Repeating that one access cannot recover it, only a new DATA write can. D58x
 * firmware with soc-rs-soc-io-drivers#1043 answers DS5_HWMC_ERR_NOT_RUN when the
 * command did not run, so any command can be sent again. Older firmware never
 * sends it, so nothing is repeated there. Any other error may come from a
 * command that ran.
 */
static int ds5_hwmc_run(struct ds5 *state, u16 cmd_len,
			const struct hwm_cmd *cmd, int *fw_error)
{
	int attempt, ret;

	for (attempt = 1; ; attempt++) {
		ret = ds5_hwmc_send(state, cmd_len, cmd);
		if (ret)
			return ret;
		ret = ds5_hwmc_wait(state, fw_error);
		if (ret || *fw_error != DS5_HWMC_ERR_NOT_RUN ||
		    !ds5_is_d58x(state) || attempt == DS5_HWMC_MAX_TRIES)
			return ret;
		dev_warn_ratelimited(&state->client->dev,
			"%s(): HWMC 0x%x did not run, send again (%d)\n",
			__func__, cmd->opcode, attempt);
	}
}

/* DFU has no HWMC response. Use the same generation transition for
 * legacy HWMC, HWMC_RW and the DFU character-device entry point. */
static int ds5_hwmc_send_dfu_locked(struct ds5 *state, u16 cmd_len,
				    const struct hwm_cmd *cmd)
{
	atomic_inc(ds5_get_reset_gen(state));
	return ds5_hwmc_send(state, cmd_len, cmd);
}

static int ds5_hwmc_send_dfu(struct ds5 *state, u16 cmd_len,
			   const struct hwm_cmd *cmd)
{
	int ret;

	mutex_lock(&state->ds5_dev->hwmc_lock);
	ret = ds5_hwmc_send_dfu_locked(state, cmd_len, cmd);
	mutex_unlock(&state->ds5_dev->hwmc_lock);
	return ret;
}

/*
 * HKR exposes one HW-monitor engine for the whole camera, while Linux exposes
 * it through multiple V4L2 subdevices.  Serialize the complete transaction,
 * not only the DATA/EXEC writes: a second command issued before the first
 * response is consumed overwrites the shared FW status/response registers.
 */
/* Caller holds hwmc_lock. Native controls return FW errors as errno; raw
 * HWMC controls preserve the firmware response word for librealsense. The
 * native LOG caller opts into empty responses through allow_empty. */
static int ds5_hwmc_xfer_locked(struct ds5 *state, u16 cmd_len,
			      const struct hwm_cmd *cmd, unsigned char *data,
			      u16 data_size, u16 *data_len, bool raw_response,
			      bool allow_empty)
{
	int ret, fw_error;

	if (cmd_len < sizeof(*cmd) || cmd_len > DS5_HWMC_BUFFER_SIZE)
		return -EINVAL;
	ret = ds5_hwmc_run(state, cmd_len, cmd, &fw_error);
	if (ret)
		return ret;
	/* data may be the command's own payload: touch it only from here on. */
	if (data)
		return ds5_get_hwmc(state, data, data_size, data_len, raw_response,
				    allow_empty, fw_error);

	return fw_error ? -EREMOTEIO : 0;
}

static int ds5_hwmc_xfer(struct ds5 *state, u16 cmd_len,
			  const struct hwm_cmd *cmd, unsigned char *data,
			  u16 data_size, u16 *data_len, bool raw_response,
			  bool allow_empty)
{
	int ret;

	mutex_lock(&state->ds5_dev->hwmc_lock);
	ret = ds5_hwmc_xfer_locked(state, cmd_len, cmd, data, data_size,
				  data_len, raw_response, allow_empty);
	mutex_unlock(&state->ds5_dev->hwmc_lock);

	return ret;
}

/* Caller must hold state->ds5_dev->lock. */
static bool d500_camera_is_idle_locked(struct ds5 *state)
{
	return !state->ds5_dev->depth_streaming &&
	       !state->ds5_dev->rgb_streaming &&
	       !state->ds5_dev->ir_streaming &&
	       !state->ds5_dev->imu_streaming;
}

/* Caller must hold state->ds5_dev->lock. FW applies alignment while IMU, or
 * in 3C the stereo-independent Color, streams; Depth and IR always block it.
 */
static bool d500_aligned_depth_is_idle_locked(struct ds5 *state)
{
	struct ds5_dev *ds5_dev = state->ds5_dev;
	bool rgb_ok = ds5_dev->device_mode_valid &&
		      ds5_dev->active_device_mode == D500_DEVICE_MODE_3C;

	return !ds5_dev->depth_streaming && !ds5_dev->ir_streaming &&
	       (rgb_ok || !ds5_dev->rgb_streaming);
}

static int d500_get_device_mode(struct ds5 *state, u32 *mode)
{
	u8 value;
	int ret;

	if (!mode)
		return -EINVAL;

	ret = ds5_raw_read(state, D500_DEVICE_MODE_XU_BASE,
			   &value, sizeof(value));
	if (ret)
		return ret;
	if (value > D500_DEVICE_MODE_2C)
		return -EBADMSG;

	*mode = value;
	return 0;
}

static int d500_set_device_mode(struct ds5 *state, u32 mode)
{
	u8 value;
	int ret;

	if (mode > D500_DEVICE_MODE_2C)
		return -EINVAL;
	value = mode;

	mutex_lock(&state->ds5_dev->lock);
	if (!d500_camera_is_idle_locked(state)) {
		ret = -EBUSY;
	} else {
		ret = ds5_raw_write(state, D500_DEVICE_MODE_XU_BASE,
				    &value, sizeof(value));
		if (!ret)
			state->ds5_dev->configured_device_mode = mode;
	}
	mutex_unlock(&state->ds5_dev->lock);

	return ret;
}

static int d500_get_ae_policy(struct ds5 *state, u32 *policy)
{
	u8 value;
	int ret;

	if (!policy)
		return -EINVAL;

	mutex_lock(&state->ds5_dev->lock);
	ret = (!state->ds5_dev->device_mode_valid ||
	       state->ds5_dev->active_device_mode != D500_DEVICE_MODE_2C) ?
		-EOPNOTSUPP : 0;
	mutex_unlock(&state->ds5_dev->lock);
	if (ret)
		return ret;

	ret = ds5_raw_read(state, D500_DUAL_RGB_AE_XU_BASE,
			   &value, sizeof(value));
	if (ret)
		return ret;
	if (value > D500_2C_AE_POLICY_HYBRID)
		return -EBADMSG;

	*policy = value;
	return 0;
}

static int d500_set_ae_policy(struct ds5 *state, u32 policy)
{
	u8 value;
	int ret;

	if (policy > D500_2C_AE_POLICY_HYBRID)
		return -EINVAL;
	value = policy;

	mutex_lock(&state->ds5_dev->lock);
	ret = (!state->ds5_dev->device_mode_valid ||
	       state->ds5_dev->active_device_mode != D500_DEVICE_MODE_2C) ?
		-EOPNOTSUPP : 0;
	if (!ret && !d500_camera_is_idle_locked(state))
		ret = -EBUSY;
	if (!ret)
		ret = ds5_raw_write(state, D500_DUAL_RGB_AE_XU_BASE,
				    &value, sizeof(value));
	mutex_unlock(&state->ds5_dev->lock);

	return ret;
}

static int d500_get_gyro_sensitivity(struct ds5 *state, u32 *sensitivity)
{
	u8 value;
	int ret;

	if (!sensitivity)
		return -EINVAL;

	ret = ds5_raw_read(state, D500_GYRO_SENSITIVITY_XU_BASE,
			   &value, sizeof(value));
	if (ret)
		return ret;
	if (value > D500_GYRO_SENSITIVITY_125_DPS)
		return -EBADMSG;

	*sensitivity = value;
	return 0;
}

/* Write a one-byte D58x IMU XU register while the IMU is idle, then verify. */
static int d500_set_imu_xu_byte(struct ds5 *state, u16 reg, u8 value)
{
	u8 readback;
	int ret;

	mutex_lock(&state->ds5_dev->lock);
	if (state->ds5_dev->imu_streaming) {
		ret = -EBUSY;
		goto out;
	}

	ret = ds5_raw_write(state, reg, &value, sizeof(value));
	if (ret)
		goto out;

	/* HKR dispatches the write before serving this read, so it returns the
	 * value FW accepted; a mismatch is a rejected write (retryable -EIO).
	 */
	ret = ds5_raw_read(state, reg, &readback, sizeof(readback));
	if (ret)
		goto out;
	if (readback == D500_GMSL_READ_FILL_BYTE)
		ret = -EOPNOTSUPP;
	else if (readback != value)
		ret = -EIO;
out:
	mutex_unlock(&state->ds5_dev->lock);

	return ret;
}

static int d500_set_gyro_sensitivity(struct ds5 *state, u32 sensitivity)
{
	if (sensitivity > D500_GYRO_SENSITIVITY_125_DPS)
		return -EINVAL;

	return d500_set_imu_xu_byte(state, D500_GYRO_SENSITIVITY_XU_BASE,
				    sensitivity);
}

static int d500_get_accel_sensitivity(struct ds5 *state, u32 *sensitivity)
{
	u8 value;
	int ret;

	if (!sensitivity)
		return -EINVAL;

	ret = ds5_raw_read(state, D500_ACCEL_SENSITIVITY_XU_BASE,
			   &value, sizeof(value));
	if (ret)
		return ret;
	if (value > D500_ACCEL_SENSITIVITY_24_G)
		return -EBADMSG;

	*sensitivity = value;
	return 0;
}

static int d500_set_accel_sensitivity(struct ds5 *state, u32 sensitivity)
{
	if (sensitivity > D500_ACCEL_SENSITIVITY_24_G)
		return -EINVAL;

	return d500_set_imu_xu_byte(state, D500_ACCEL_SENSITIVITY_XU_BASE,
				    sensitivity);
}

/* Caller must hold state->ds5_dev->lock. One-byte read is safe on FW that
 * lacks the window; such FW reads it back as 0xFF. */
static int d500_read_aligned_depth_locked(struct ds5 *state, u8 *value)
{
	int ret;

	ret = ds5_raw_read(state, D500_ALIGNED_DEPTH_XU_BASE, value,
			   sizeof(*value));
	if (ret)
		return ret;
	if (*value == D500_GMSL_READ_FILL_BYTE)
		return -EOPNOTSUPP;
	if (*value > 1)
		return -EBADMSG;

	return 0;
}

static int d500_get_aligned_depth(struct ds5 *state, s32 *val)
{
	u8 value;
	int ret;

	mutex_lock(&state->ds5_dev->lock);
	ret = d500_read_aligned_depth_locked(state, &value);
	mutex_unlock(&state->ds5_dev->lock);
	if (!ret)
		*val = value;

	return ret;
}

/* Caller must hold state->ds5_dev->lock. One-byte read is safe on FW that
 * lacks the register; such FW reads it back as 0xFF. */
static int d500_read_passive_depth_locked(struct ds5 *state, u8 *value)
{
	int ret;

	ret = ds5_raw_read(state, D500_PASSIVE_DEPTH_XU_BASE, value,
			   sizeof(*value));
	if (ret)
		return ret;
	if (*value == D500_GMSL_READ_FILL_BYTE)
		return -EOPNOTSUPP;
	if (*value > D500_PASSIVE_DEPTH_FULL)
		return -EBADMSG;

	return 0;
}

static int d500_get_passive_depth(struct ds5 *state, u32 *mode)
{
	u8 value;
	int ret;

	if (!mode)
		return -EINVAL;

	mutex_lock(&state->ds5_dev->lock);
	ret = (!state->ds5_dev->device_mode_valid ||
	       state->ds5_dev->active_device_mode != D500_DEVICE_MODE_2C) ?
		-EOPNOTSUPP : 0;
	if (!ret)
		ret = d500_read_passive_depth_locked(state, &value);
	mutex_unlock(&state->ds5_dev->lock);
	if (ret)
		return ret;

	*mode = value;
	return 0;
}

/* The mode changes the shared sensor rate, so FW accepts it only while Depth,
 * IR, RGB and IMU are all stopped. */
static int d500_set_passive_depth(struct ds5 *state, u32 mode)
{
	u8 value, applied;
	int ret;

	if (mode > D500_PASSIVE_DEPTH_FULL)
		return -EINVAL;
	value = mode;

	mutex_lock(&state->ds5_dev->lock);
	ret = (!state->ds5_dev->device_mode_valid ||
	       state->ds5_dev->active_device_mode != D500_DEVICE_MODE_2C) ?
		-EOPNOTSUPP : 0;
	if (!ret && !d500_camera_is_idle_locked(state))
		ret = -EBUSY;
	/* HKR ACKs a write to a register it lacks; probe first so such FW is
	 * never written to. An unknown current mode must not block a valid SET. */
	if (!ret)
		ret = d500_read_passive_depth_locked(state, &applied);
	if (ret == -EBADMSG)
		ret = 0;
	if (!ret)
		ret = ds5_raw_write(state, D500_PASSIVE_DEPTH_XU_BASE,
				    &value, sizeof(value));
	/* HKR dispatches the write before serving this read, so it returns the
	 * mode FW accepted; a mismatch is a rejected write. */
	if (!ret)
		ret = d500_read_passive_depth_locked(state, &applied);
	if (!ret && applied != value)
		ret = -EIO;
	mutex_unlock(&state->ds5_dev->lock);

	return ret;
}

static int d500_set_aligned_depth(struct ds5 *state, s32 val)
{
	u8 value = val ? 1 : 0;
	u8 applied;
	int ret;

	mutex_lock(&state->ds5_dev->lock);
	if (!d500_aligned_depth_is_idle_locked(state)) {
		ret = -EBUSY;
		goto unlock;
	}
	ret = ds5_raw_write(state, D500_ALIGNED_DEPTH_XU_BASE, &value,
			    sizeof(value));
	if (ret)
		goto unlock;
	/* A refused write still ACKs on I2C; only the readback shows it. */
	ret = d500_read_aligned_depth_locked(state, &applied);
	if (!ret && applied != value)
		ret = -EIO;
unlock:
	mutex_unlock(&state->ds5_dev->lock);

	return ret;
}

/* Probe-time only, on the depth instance whose handler is exposed: the FW
 * default does not change across a HW reset.
 */
static void d500_refresh_aligned_depth_default(struct ds5 *state)
{
	struct v4l2_ctrl *ctrl = READ_ONCE(state->ctrls.aligned_depth);
	s32 val;

	if (!ds5_serves(state, DS5_MUX_PAD_DEPTH) || !ctrl ||
	    d500_get_aligned_depth(state, &val))
		return;

	WRITE_ONCE(ctrl->default_value, val);
}

/* Caller holds ds5_dev->lock; one-byte reads are safe on older FW. */
static int d500_read_od_distance_locked(struct ds5 *state, u8 *value)
{
	int ret;

	ret = ds5_raw_read(state, D500_OD_DISTANCE_XU_BASE, value,
			   sizeof(*value));
	if (ret)
		return ret;
	if (*value == D500_GMSL_READ_FILL_BYTE)
		return -EOPNOTSUPP;
	if (*value > 1)
		return -EBADMSG;

	return 0;
}

static int d500_get_od_distance(struct ds5 *state, s32 *val)
{
	u8 value;
	int ret;

	mutex_lock(&state->ds5_dev->lock);
	ret = d500_read_od_distance_locked(state, &value);
	mutex_unlock(&state->ds5_dev->lock);
	if (!ret)
		*val = value;

	return ret;
}

static int d500_set_od_distance(struct ds5 *state, s32 val)
{
	u8 value = val ? 1 : 0;
	u8 applied;
	int ret;

	mutex_lock(&state->ds5_dev->lock);
	ret = ds5_raw_write(state, D500_OD_DISTANCE_XU_BASE, &value,
			    sizeof(value));
	if (ret)
		goto unlock;
	/* A refused write still ACKs on I2C; only the readback shows it. */
	ret = d500_read_od_distance_locked(state, &applied);
	if (!ret && applied != value)
		ret = -EBUSY;
unlock:
	mutex_unlock(&state->ds5_dev->lock);

	return ret;
}

/* DISABLED has no framework toggle. Mirror v4l2_ctrl_activate()'s lock-free bit
 * twiddling: callers may already hold the handler lock via ds5_s_ctrl().
 */
static void ds5_v4l2_ctrl_set_disabled(struct v4l2_ctrl *ctrl, bool disabled)
{
	if (!ctrl)
		return;

	/* V4L2_CTRL_FLAG_DISABLED == 0x0001 */
	if (disabled)
		set_bit(0, &ctrl->flags);
	else
		clear_bit(0, &ctrl->flags);
}

/* Caller holds ds5_dev->lock across the descriptor lookup. */
static bool d500_has_device_mode_locked(const struct ds5_sensor *depth)
{
	unsigned int i;

	if (!depth->desc_ctrls)
		return true; /* Built-in D58x controls include Device Mode. */
	for (i = 0; i < depth->n_desc_ctrls; i++)
		if (depth->desc_ctrls[i].cid == D500_CAMERA_CID_DEVICE_MODE)
			return true;
	return false;
}

static int d500_refresh_device_mode(struct ds5 *state, bool boot_mode)
{
	u32 mode;
	int ret;

	/* Without a selector, firmware owns the published control set.
	 * Older switchable cameras publish both modes' controls at once.
	 */
	mutex_lock(&state->ds5_dev->lock);
	if (!d500_has_device_mode_locked(&state->depth.sensor)) {
		state->ds5_dev->device_mode_valid = false;
		mutex_unlock(&state->ds5_dev->lock);
		return 0;
	}
	mutex_unlock(&state->ds5_dev->lock);

	ret = d500_get_device_mode(state, &mode);
	mutex_lock(&state->ds5_dev->lock);
	if (!ret) {
		state->ds5_dev->configured_device_mode = mode;
		if (boot_mode)
			state->ds5_dev->active_device_mode = mode;
		state->ds5_dev->device_mode_valid = true;
	} else if (boot_mode) {
		state->ds5_dev->device_mode_valid = false;
	}
	mutex_unlock(&state->ds5_dev->lock);

	/* 2C-only controls are hidden rather than merely deactivated, so a 3C
	 * device does not enumerate them at all. */
	ds5_v4l2_ctrl_set_disabled(state->ctrls.dual_rgb_ae_policy,
				   ret || mode != D500_DEVICE_MODE_2C);
	ds5_v4l2_ctrl_set_disabled(state->ctrls.passive_depth,
				   ret || mode != D500_DEVICE_MODE_2C);

	return ret;
}

static int ds5_set_calibration_data(struct ds5 *state,
		const struct hwm_cmd *cmd, u16 length)
{
	int ret;

	ret = ds5_hwmc_xfer(state, length, cmd, NULL, 0, NULL, false, false);
	if (ret) {
		dev_err(&state->client->dev,
				"%s(): Failed to set calibration table %d, error: %d\n",
				__func__, cmd->param1, ret);
	}

	return ret;
}

/* HW reset timeout and polling parameters */
#define DS5_HW_RESET_INITIAL_DELAY_MS	500
#define DS5_HW_RESET_POLL_INTERVAL_MS	200
#define DS5_HW_RESET_TIMEOUT_MS		10000
#define DS5_HW_RESET_MAX_RETRIES	(DS5_HW_RESET_TIMEOUT_MS / DS5_HW_RESET_POLL_INTERVAL_MS)

/*
 * D585 reinitializes its serializer from HKR roughly 1.5 seconds after a
 * post-DFU reboot.  Recovering the serializer alias before that point is
 * ineffective because the later HKR PWDNB cycle resets it back to the
 * default address.
 */
#define DS5_D585_DFU_SERDES_SETTLE_MS	1500

/* The PWDNB cycle can also land after the first recovery (reset while
 * streaming), so the readiness poll re-recovers, spaced and capped: each
 * recover_link() switches off the other links of the deserializer. */
#define DS5_D585_SERDES_RETRY_MS	300
#define DS5_D585_SERDES_MAX_RETRIES	3

/* Minimum interval between consecutive HW resets (ms).
 * Rapid back-to-back resets degrade the GMSL link.
 */
#define DS5_HW_RESET_COOLDOWN_MS	2000

/* Reset readiness handshake:
 * 1) write scratch value before reset,
 * 2) wait for FW to restore control-status registers to default 0.
 */
#define DS5_HW_RESET_READY_SCRATCH_VAL	0x00AD
#define DS5_HW_RESET_READY_EXPECTED_VAL	0x0000
/* A reserved word of the depth stream record: every FW zeroes it at boot
 * and none writes it, so a late control result cannot restore it early
 */
#define DS5_HW_RESET_READY_REG		0x400E

/*
 * Register holding DFU magic (0x5020).
 * In non-DFU mode this register is not defined.
 * - 0x04030201: Device in DFU mode (DFU magic bytes, little-endian)
 */
#define DS5_DFU_MAGIC_REG	0x5020
#define DS5_DFU_MAGIC_LSW		0x0201  /* Lower 16 bits of 0x04030201 */
#define DS5_DFU_EXIT_WAIT_MS	700

static int ds5_wait_device_type(struct ds5 *state, u16 *dev_type)
{
	int ret = -ETIMEDOUT;
	int retry;
	u16 cached_type;
	u16 probed_type = DS5_DEVICE_TYPE_UNKNOWN;

	for (retry = 0; retry < DS5_HW_RESET_MAX_RETRIES;
	     retry++, msleep(DS5_HW_RESET_POLL_INTERVAL_MS)) {
		cached_type = READ_ONCE(state->ds5_dev->cached_device_type);
		if (ds5_is_valid_device_type(cached_type)) {
			*dev_type = cached_type;
			return 0;
		}

		ret = ds5_read_poll(state, DS5_DEVICE_TYPE, &probed_type);
		if (!ret && ds5_is_valid_device_type(probed_type)) {
			WRITE_ONCE(state->ds5_dev->cached_device_type, probed_type);
			*dev_type = probed_type;
			return 0;
		}
	}

	*dev_type = probed_type;
	return ret ? ret : -ETIMEDOUT;
}

static void ds5_reset_streaming_flags(struct ds5_dev *ds5_dev)
{
	mutex_lock(&ds5_dev->lock);
	ds5_dev->depth_streaming = false;
	ds5_dev->ir_streaming = false;
	ds5_dev->rgb_streaming = false;
	ds5_dev->imu_streaming = false;
	mutex_unlock(&ds5_dev->lock);
}

/* Free the pipes ds5_drop_active_pipe() held: the whole camera's once it has
 * rebooted and so stopped sending, or only this instance's (own) on its removal. */
static void ds5_free_held_pipes(struct ds5 *state, bool own)
{
#ifdef CONFIG_VIDEO_D4XX_SERDES
	enum ds5_mux_pad role;

	mutex_lock(&serdes_lock__);
	mutex_lock(&state->ds5_dev->lock);
	for (role = DS5_MUX_PAD_DEPTH; role < DS5_MUX_PAD_COUNT; role++) {
		struct ds5 *inst = state->ds5_dev->role_inst[role];
		struct ds5_sensor *sensor = inst ? ds5_role_sensor(inst, role) : NULL;

		if (!sensor || !sensor->pipe_held || (own && inst != state))
			continue;
		sensor->ser_stop_pending = inst->ser_ops->stream_stop != NULL;
		if (inst->dser_ops->release_pipe(inst->dser_dev, sensor->pipe_id) >= 0) {
			sensor->pipe_id = PIPE_NOT_CONFIGURED;
			sensor->pipe_held = false;
		}
	}
	mutex_unlock(&state->ds5_dev->lock);
	mutex_unlock(&serdes_lock__);
#else
	(void)state;
	(void)own;
#endif
}

static int ds5_set_ser_esync_tunneling(struct ds5 *state, bool enable)
{
#ifdef CONFIG_VIDEO_D4XX_SERDES
	int ret;
	u32 fps = 0;

	if (!state || !state->ser_dev)
		return -EINVAL;
	if (!ds5_dser_is_max96712(state) && !ds5_dser_is_max96724(state))
		return 0;

	dev_dbg(&state->client->dev,
		"%s(): serializer ESYNC %s requested\n",
		__func__, enable ? "enable" : "disable");

	if (state->ser_ops->set_sync_mfps) {
		u16 pid = state->ds5_dev ?
			  READ_ONCE(state->ds5_dev->d585_product_id) : 0;
		bool proto = pid == D585_2C_PROTO_PID || pid == D585_3C_PROTO_PID;

		ret = state->ser_ops->set_sync_mfps(state->ser_dev,
				proto ? D585_PROTO_SYNC_MFP : D585_SYNC_MFP_A,
				proto ? SER_SYNC_MFP_NONE : D585_SYNC_MFP_B);
		if (ret)
			return ret;
	}

	if (enable)
		ret = state->ser_ops->enable_gpio_tunneling(state->ser_dev);
	else
		ret = state->ser_ops->disable_gpio_tunneling(state->ser_dev);

	if (!ret && state->dser_ops->setup_fsync) {
		struct ds5 *depth = state;

		/* the trigger runs at the depth stream's rate, whichever node set it */
		if (state->ds5_dev) {
			mutex_lock(&state->ds5_dev->lock);
			if (state->ds5_dev->role_inst[DS5_MUX_PAD_DEPTH])
				depth = state->ds5_dev->role_inst[DS5_MUX_PAD_DEPTH];
			if (depth->role == DS5_ROLE_ANY)
				fps = depth->depth.sensor.config.framerate;
			else if (depth->mux.last_set)
				fps = depth->mux.last_set->config.framerate;
			mutex_unlock(&state->ds5_dev->lock);
		} else if (state->mux.last_set) {
			fps = state->mux.last_set->config.framerate;
		}
		ret = enable ?
			state->dser_ops->setup_fsync(state->dser_dev,
						     state->gmsl_link, fps) :
			state->dser_ops->disable_fsync(state->dser_dev,
						       state->gmsl_link);
	}

	if (ret)
		dev_warn(&state->client->dev,
			"%s(): serializer ESYNC %s failed (%d)\n",
			__func__, enable ? "enable" : "disable", ret);
	else
		dev_dbg(&state->client->dev,
			"%s(): serializer ESYNC %s OK\n",
			__func__, enable ? "enable" : "disable");

	return ret;
#else
	return 0;
#endif
}

static int ds5_sync_mode_serdes(struct ds5 *state, struct v4l2_ctrl *ctrl,
				s32 mode);

#ifdef CONFIG_VIDEO_D4XX_SERDES
/* Restore a D585 prototype's serializer alias and control tunnel.
 * Caller holds serdes_lock__. */
static int __ds5_d585_serdes_recover(struct ds5 *primary)
{
	int ret;

	/* Link recovery temporarily gates peer links to restore the alias.
	 * Keep camera I2C paused through serializer setup. */
	ds5_dfu_write_lock(&ds5_io_sem);
	ret = primary->ser_ops->reset_control(primary->ser_dev);
	if (!ret)
		ret = primary->dser_ops->recover_link(primary->dser_dev,
						      primary->ser_dev,
						      primary->gmsl_link);
	if (!ret)
		ret = primary->ser_ops->setup_control(primary->ser_dev);
	if (!ret)
		ret = primary->ser_ops->init_settings(primary->ser_dev);
	ds5_dfu_write_unlock(&ds5_io_sem);
	return ret;
}

static int ds5_d585_serdes_recover(struct ds5 *primary)
{
	int ret;

	mutex_lock(&serdes_lock__);
	ret = __ds5_d585_serdes_recover(primary);
	mutex_unlock(&serdes_lock__);
	return ret;
}

/* 1 if the translation is intact, else the recovery result. Under one lock,
 * so a sibling's recover_link() link isolation cannot fake a lost check.
 * @force skips the check: an intact translation does not undo a failed
 * init_settings(). */
static int ds5_d585_serdes_retry(struct ds5 *primary, bool force)
{
	const struct ser_interface *ops = primary->ser_ops;
	int ret;

	mutex_lock(&serdes_lock__);
	if (!force && ops->check_control &&
	    !ops->check_control(primary->ser_dev))
		ret = 1;
	else
		ret = __ds5_d585_serdes_recover(primary);
	mutex_unlock(&serdes_lock__);
	return ret;
}

#define DS5_CAMERA_CID_BOOT_PRIORITY	(DS5_CAMERA_CID_BASE + 76)
#define DS5_D585F_USB_FIRST		1
#define DS5_D585F_LINK_CHECK_MS		2000
#define DS5_D585F_CHECK_ATTEMPTS	3

static const struct ds5_desc_ctrl *
ds5_ctrl_record(struct ds5 *state, const struct ds5_sensor *sensor, u32 cid);

/*
 * The depth descriptor advertises a one-byte boot priority. Do not
 * assume the register exists on older firmware.
 */
static bool ds5_d585f_usb_first(struct ds5 *state)
{
	const struct ds5_desc_ctrl *c;
	u8 priority;

	c = ds5_ctrl_record(state, &state->depth.sensor, DS5_CAMERA_CID_BOOT_PRIORITY);
	return c && c->transport == RS_CTRL_XPORT_REG && c->reg.extent == 1 &&
	       !(c->flags & RS_CTRL_F_READ_TO_CLEAR) &&
	       !ds5_raw_read(state, c->reg.addr, &priority, sizeof(priority)) &&
	       priority == DS5_D585F_USB_FIRST;
}

static bool ds5_d585f_supported(struct ds5 *state)
{
	return READ_ONCE(state->ds5_dev->d585_product_id) == D585F_PID &&
	       state->d58x_pixel_mode && state->ser_ops == &max96717_interface &&
	       state->dser_ops == &max96712_interface &&
	       state->gmsl_link == 0 && state->g_ctx.ser_reg == 0x40;
}

/*
 * Only handle a directly addressable MAX96717 on link A. Never isolate
 * other links or talk to an unverified default address to recover an alias.
 * Called under hwmc_lock.
 */
static int ds5_d585f_control(struct ds5 *state, bool restore)
{
	struct ds5_dev *dev = state->ds5_dev;
	struct ds5 *p;
	int ret = -ENODEV;

	mutex_lock(&serdes_lock__);
	p = dev->ds5_primary;
	if (!p || !dev->serdes_setup_complete)
		goto out;
	/* Multiple serializers can share the power-on address. */
	if (dev->dser_control->users != 1 || !ds5_d585f_supported(p)) {
		ret = restore ? -EBUSY : 0;
		goto out;
	}

	ds5_dfu_write_lock(&ds5_io_sem);
	ret = p->ser_ops->check_control(p->ser_dev);
	if (restore && ret == -ENOLINK) {
		/*
		 * A power cycle clears both pixel mode and translation.
		 * Restore translation last so a failed init remains detectable.
		 */
		ret = p->ser_ops->init_settings(p->ser_dev);
		if (!ret)
			ret = p->ser_ops->setup_control(p->ser_dev);
		if (!ret)
			ret = p->ser_ops->check_control(p->ser_dev);
	}
	ds5_dfu_write_unlock(&ds5_io_sem);
out:
	mutex_unlock(&serdes_lock__);
	return ret;
}
#endif

static int ds5_finish_reset(struct ds5 *state, u16 dev_type,
			    bool d585_proto_reset, bool post_dfu_reset);

/*
 * ds5_hw_reset_with_recovery - Perform hardware reset with readiness polling
 * @state: Driver state structure
 *
 * Sends a hardware reset command to the D4XX device and waits for it to
 * come back online.  Before resetting, stops active streams and invalidates
 * all driver-side sensor state (streaming flags, SERDES pipes, config cache).
 * After the device responds, waits for DEVICE_TYPE to become valid (GMSL
 * link recovery).  Per-pipe SERDES reconfiguration is deferred to
 * ds5_configure() at the next stream start.
 *
 * Returns 0 on success, negative error code on failure.
 */
static int ds5_hw_reset_with_recovery_locked(struct ds5 *state)
{
	int ret;
	int retry;
	u16 dev_type = DS5_DEVICE_TYPE_UNKNOWN;
	u16 ready_status = 0;
	const u16 ready_reg = DS5_HW_RESET_READY_REG;
	struct hwm_cmd reset_cmd;
	bool depth_streaming;
	bool rgb_streaming;
	bool ir_streaming;
	bool imu_streaming;
	u16 d585_product_id = READ_ONCE(state->ds5_dev->d585_product_id);
	bool d585_proto_reset = d585_product_id == D585_2C_PROTO_PID ||
				 d585_product_id == D585_3C_PROTO_PID;
	bool post_dfu_reset = d585_proto_reset &&
		READ_ONCE(state->dfu_dev.manifest_complete);
	unsigned long ds5_last_reset_jiffies = READ_ONCE(state->ds5_dev->last_reset_jiffies);
	unsigned long ts, timeout;
#ifdef CONFIG_VIDEO_D4XX_SERDES
	struct ds5 *serdes_primary = NULL;
	unsigned long serdes_ts = 0;
	int serdes_ret = 0;
	int serdes_retries = 0;
	bool d585f = ds5_d585f_supported(state);
	bool usb_first = false;
	bool link_missing = false;
#endif

	dev_info(&state->client->dev, "%s(): Initiating HW reset with recovery\n",
		__func__);

	/* 0. Reset cooldown — prevent rapid consecutive resets.
	 *    Repeated HW resets without sufficient recovery time
	 *    progressively degrade the GMSL link.  Enforce a minimum
	 *    interval between resets.
	 *    Skip check on the very first reset (ds5_last_reset_jiffies == 0).
	 */
	if (ds5_last_reset_jiffies) {
		unsigned long elapsed = jiffies - ds5_last_reset_jiffies;
		unsigned long cooldown = msecs_to_jiffies(DS5_HW_RESET_COOLDOWN_MS);

		if (time_before(jiffies, ds5_last_reset_jiffies + cooldown)) {
			unsigned long remaining = cooldown - elapsed;

			dev_info(&state->client->dev,
				"%s(): Reset cooldown — last reset %u ms ago, waiting %u ms\n",
				__func__, jiffies_to_msecs(elapsed),
				jiffies_to_msecs(remaining));
			msleep(jiffies_to_msecs(remaining));
		}
	}

#ifdef CONFIG_VIDEO_D4XX_SERDES
	/*
	 * D585 prototype-only workaround for the serializer/control-path recovery
	 * issue post-DFU manifestation. Restore the serializer alias and control
	 * tunnel before the first camera I2C access after the SDK-triggered HW reset.
	 */
	if (post_dfu_reset) {
		struct ds5 *primary = state->ds5_dev->ds5_primary;

		if (!primary || !primary->dser_ops->recover_link)
			return -ENODEV;

		ret = ds5_d585_serdes_recover(primary);
		if (ret) {
			dev_err(&state->client->dev,
				"%s(): pre-HW-reset D585 SerDes recovery failed (%d)\n",
				__func__, ret);
			return ret;
		}

		dev_info(&state->client->dev,
			 "%s(): pre-HW-reset D585 GMSL control path recovered\n",
			 __func__);
	}
#endif

	/* 1. Stop active streams on the device before reset.
	 *    This ensures FW and SERDES are in a clean state.
	 *
	 *    In the D4XX architecture each physical camera has 4 driver
	 *    instances (Depth, RGB, IR, IMU) sharing the same ser_dev.
	 *    HW reset kills all streams on the camera ASIC, so we must
	 *    stop and invalidate all peer instances of the same camera.
	 */
	dev_info(&state->client->dev, "%s(): stopping streams before reset\n", __func__);
	mutex_lock(&state->ds5_dev->lock);
	depth_streaming = state->ds5_dev->depth_streaming;
	rgb_streaming = state->ds5_dev->rgb_streaming;
	ir_streaming = state->ds5_dev->ir_streaming;
	imu_streaming = state->ds5_dev->imu_streaming;
	mutex_unlock(&state->ds5_dev->lock);

	if (depth_streaming)
		ds5_write(state, DS5_START_STOP_STREAM,	DS5_STREAM_STOP | DS5_STREAM_DEPTH);
	if (rgb_streaming)
		ds5_write(state, DS5_START_STOP_STREAM,	DS5_STREAM_STOP | DS5_STREAM_RGB);
	if (ir_streaming)
		ds5_write(state, DS5_START_STOP_STREAM,	DS5_STREAM_STOP | DS5_STREAM_IR);
	if (imu_streaming)
		ds5_write(state, DS5_START_STOP_STREAM,	DS5_STREAM_STOP | DS5_STREAM_IMU);

	/* 2. Increment reset generation under hwmc_lock, after cooldown and
	 *    stream stop, preserving the original reset invalidation point.
	 *    After HW reset the device loses all configuration, so driver
	 *    state must be brought in sync, like clearing streaming flags so that
	 *    ds5_stream_set() won't silently skip the next stream-start.
	 *    Also clear cached device type so post-reset readiness polling
	 *    cannot be satisfied by stale pre-reset values.
	 *    Covers this instance AND all peer instances of the same camera.
	 *
	 *    Do NOT release SERDES pipes here — the D4XX FW may still
	 *    reconfigure MAX9295 while reset completion propagates.
	 *    Releasing + re-allocating pipes now would race with FW init.
	 *    Instead, clear pipe_data_type to force ds5_configure() to
	 *    release-then-reallocate at stream-start time, when the FW
	 *    has long finished its init (matching v1.0.1.33 behavior).
	 */
	atomic_inc(ds5_get_reset_gen(state));
	if (!d585_proto_reset)
		WRITE_ONCE(state->ds5_dev->cached_device_type,
			   DS5_DEVICE_TYPE_UNKNOWN);
	ds5_reset_streaming_flags(state->ds5_dev);

	/* 3. Scratch the readiness word before reset; FW restores its 0x0000
	 *    only once the reboot completes.
	 */
	mutex_lock(&state->ds5_dev->lock);
	ret = ds5_write(state, ready_reg, DS5_HW_RESET_READY_SCRATCH_VAL);
	mutex_unlock(&state->ds5_dev->lock);
	if (ret) {
		dev_err(&state->client->dev,
			"%s(): scratch write failed reg 0x%04x (%d)\n",
			__func__, ready_reg, ret);
		return ret;
	}

#ifdef CONFIG_VIDEO_D4XX_SERDES
	if (d585f)
		usb_first = ds5_d585f_usb_first(state);
#endif

	/* 4. Send HW reset command */
	memcpy(&reset_cmd, &cmd_hw_reset, sizeof(reset_cmd));
	ret = ds5_hwmc_send(state, sizeof(reset_cmd), &reset_cmd);
	if (ret < 0) {
		dev_err(&state->client->dev,
			"%s(): Failed to send HW reset command: %d\n",
			__func__, ret);
		return ret;
	}

	dev_info(&state->client->dev, "%s(): HW reset command sent, waiting for device...\n",
		__func__);

	/* 5. Delay to allow reset to complete */
	ts = jiffies;
	msleep(DS5_HW_RESET_INITIAL_DELAY_MS);

#ifdef CONFIG_VIDEO_D4XX_SERDES
	if (d585_proto_reset) {
		struct ds5 *primary = state->ds5_dev->ds5_primary;

		if (!primary || !primary->dser_ops->recover_link)
			return -ENODEV;

		/*
		 * The D585 manifestation reset is followed by HKR's own GMSL PWDNB
		 * cycle.  Let that finish before restoring the serializer alias;
		 * otherwise the alias is lost again just after this function returns.
		 */
		if (post_dfu_reset) {
			dev_info(&state->client->dev,
				 "%s(): waiting for D585 post-DFU GMSL initialization\n",
				 __func__);
			msleep(DS5_D585_DFU_SERDES_SETTLE_MS);
		}

		serdes_primary = primary;
		serdes_ret = ds5_d585_serdes_recover(primary);
		serdes_ts = jiffies;
		if (serdes_ret)
			dev_warn(&state->client->dev,
				 "%s(): D585 prototype SerDes recovery failed (%d), retrying until ready\n",
				 __func__, serdes_ret);
	}
#endif

	/* 6. Poll for control-status defaults to confirm reset completion. */
	for (retry = 0, timeout = ts + msecs_to_jiffies(DS5_HW_RESET_TIMEOUT_MS);
			; retry++, msleep_range(DS5_HW_RESET_POLL_INTERVAL_MS)) {
		if (!time_before(jiffies, timeout)) {
#ifdef CONFIG_VIDEO_D4XX_SERDES
			if (d585f && ds5_nack(ret)) {
				int check = ds5_d585f_control(state, false);

				if (ds5_nack(check) || check == -ENOLINK)
					WRITE_ONCE(state->ds5_dev->d585f_reconnect, true);
			}
			if (serdes_primary && serdes_ret)
				dev_err(&state->client->dev,
					"%s(): D585 prototype SerDes recovery failed (%d)\n",
					__func__, serdes_ret);
#endif
			dev_err(&state->client->dev,
				"%s(): Device isn't ready after %d ms (last control-status: 0x%04x, i2c ret: %d)\n",
				__func__, jiffies_to_msecs(jiffies - ts), ready_status, ret);

			return -ETIMEDOUT;
		}

		ret = ds5_read_poll(state, ready_reg, &ready_status);
#ifdef CONFIG_VIDEO_D4XX_SERDES
		/*
		 * USB First alone cannot tell us whether VBUS was present.
		 * Require both endpoints to NACK on consecutive polls. A lost
		 * link says nothing about successful USB enumeration.
		 */
		if (d585f && usb_first && ds5_nack(ret) &&
		    time_after_eq(jiffies, ts + msecs_to_jiffies(DS5_D585F_LINK_CHECK_MS)) &&
		    ds5_nack(ds5_d585f_control(state, false))) {
			if (link_missing) {
				WRITE_ONCE(state->ds5_dev->d585f_reconnect, true);
				dev_info(&state->client->dev,
					 "GMSL unavailable after USB First reset (%u ms)\n",
					 jiffies_to_msecs(jiffies - ts));
				return -ENOLINK;
			}
			link_missing = true;
		} else {
			link_missing = false;
		}
#endif
		if (ret < 0) {
			dev_dbg(&state->client->dev,
				"%s(): Device not responding (resetting), retry %d\n",
				__func__, retry);
#ifdef CONFIG_VIDEO_D4XX_SERDES
			/* -EBUSY/-EIO come from admission or a latched clock
			 * fault, not the wire: nothing to recover. */
			if (serdes_primary && ret != -EBUSY && ret != -EIO &&
			    serdes_retries < DS5_D585_SERDES_MAX_RETRIES &&
			    time_after_eq(jiffies, serdes_ts +
					  msecs_to_jiffies(DS5_D585_SERDES_RETRY_MS))) {
				int r = ds5_d585_serdes_retry(serdes_primary,
							      serdes_ret != 0);

				serdes_ts = jiffies;
				if (r <= 0)
					serdes_retries++;
				if (!r)
					dev_info(&state->client->dev,
						 "%s(): D585 prototype SerDes re-recovered after %d ms\n",
						 __func__, jiffies_to_msecs(jiffies - ts));
				serdes_ret = r > 0 ? 0 : r;
			}
#endif
			continue;
		}
		if (ready_status == DS5_HW_RESET_READY_EXPECTED_VAL) {
			dev_info(&state->client->dev,
				"%s(): Device ready after %d ms (control-status default restored)\n",
				__func__, jiffies_to_msecs(jiffies - ts));
			break;
		}

		ret = ds5_read_poll(state, DS5_DFU_MAGIC_REG, &ready_status);
		if (!ret && ready_status == DS5_DFU_MAGIC_LSW) {
			if (post_dfu_reset) {
				dev_dbg(&state->client->dev,
					"%s(): transient DFU state during manifestation reset\n",
					__func__);
				continue;
			}
			dev_warn(&state->client->dev,
				"%s(): Device in DFU/recovery mode after reset\n", __func__);
			ds5_free_held_pipes(state, false);
			state->dfu_dev.dfu_state_flag = DS5_DFU_RECOVERY;
			return 0;
		}
	}

	ds5_free_held_pipes(state, false);

#ifdef CONFIG_VIDEO_D4XX_SERDES
	/* The camera answers, but the serializer setup never completed. */
	if (serdes_primary && serdes_ret) {
		dev_err(&state->client->dev,
			"%s(): D585 prototype SerDes recovery failed (%d)\n",
			__func__, serdes_ret);
		return serdes_ret;
	}
#endif

	/* 7. Wait for DEVICE_TYPE to confirm GMSL link recovery.
	 *    Step 6 confirmed reset completion via control-status defaults.
	 *    Wait for DEVICE_TYPE: if the register becomes valid,
	 *    the GMSL link recovered naturally and the firmware progressed
	 *    far enough for format-dependent paths (the common case).
	 *
	 *    Do NOT call max9295_init_settings() here.  That function writes
	 *    global serializer registers (0x02, 0x308, 0x311, 0x331) that
	 *    disrupt the active GMSL link.  Per-pipe reconfiguration is
	 *    handled by ds5_configure()->ds5_setup_pipeline()
	 *    at the next STREAMON for each stream.
	 */
	ret = ds5_wait_device_type(state, &dev_type);
	if (ret < 0) {
		dev_err(&state->client->dev,
			"%s(): device type not ready after reset (ret=%d, val=0x%x)\n",
			__func__, ret, dev_type);
		return ret;
	}
	dev_info(&state->client->dev,
		"%s(): GMSL link recovered (device type 0x%04x)\n",
		__func__, dev_type);

	return ds5_finish_reset(state, dev_type, d585_proto_reset, post_dfu_reset);
}

/* Complete a host reset, a USB return or a detected camera restart. */
static int ds5_finish_reset(struct ds5 *state, u16 dev_type,
			    bool d585_proto_reset, bool post_dfu_reset)
{
	struct v4l2_ctrl *sync_mode;
	int ret;

	if (dev_type == DS5_DEVICE_TYPE_D58X) {
		ret = d500_refresh_product_id_locked(state);
		if (ret)
			dev_warn(&state->client->dev,
				 "%s(): cannot refresh D585 PID after reset (%d)\n",
				 __func__, ret);
	}

	/* 8. Verify device is operational by reading firmware version */
	ret = ds5_read(state, DS5_FW_VERSION, &state->fw_version);
	if (ret < 0) {
		dev_err(&state->client->dev,
			"%s(): Failed to read firmware version: %d\n", __func__, ret);
		return ret;
	}

	ret = ds5_read(state, DS5_FW_BUILD, &state->fw_build);
	if (ret < 0) {
		dev_err(&state->client->dev,
			"%s(): Failed to read firmware build: %d\n", __func__, ret);
		return ret;
	}

	/* HKR reboot drops its MIPI TX runtime configuration. */
	if (d585_proto_reset) {
		ret = ds5_hw_init(state->client, state);
		if (ret)
			return ret;
	} else if (dev_type != DS5_DEVICE_TYPE_D58X) {
		/* D4xx FW boots at 1000 Mbps. A failed re-apply must not skip the
		 * flush and ESYNC below, so it is logged, not returned. */
		ret = ds5_hw_init(state->client, state);
		if (ret)
			dev_err(&state->client->dev,
				"%s(): MIPI TX re-apply after HW reset failed (%d)\n",
				__func__, ret);
	} else if (state->d58x_pixel_mode) {
		ret = ds5_write(state, DS5_MIPI_SERDES_PIXEL_MODE, 1);
		if (ret && READ_ONCE(state->ds5_dev->d585f_reconnect))
			return ret;
		/* Production D585 skips ds5_hw_init(), so the reboot would
		 * otherwise leave the FW in tunnel mode against a pixel-mode link.
		 */
		if (ret)
			dev_warn(&state->client->dev,
				 "FW has no serdes_pixel_mode support (reg 0x0404)\n");
	}

	ds5_desc_reload_after_reset(state, dev_type);

	dev_info(&state->client->dev,
		"%s(): HW reset complete. Device type 0x%04x, firmware: %d.%d.%d.%d\n",
		__func__,
		dev_type,
		(state->fw_version >> 8) & 0xff, state->fw_version & 0xff,
		(state->fw_build >> 8) & 0xff, state->fw_build & 0xff);

	ds5_fast_i2c_check(state);

	/* RSDEV-12608: drop the stale partial frame a mid-stream camera reset leaves
	 * in this link's line buffer (NULL-safe; max9296 leaves none). */
	ds5_reset_oneshot_link(state);

	/* Re-apply ESYNC tunneling to match cached sync_mode control; a
	 * re-sync on a sibling node may swap the pointer meanwhile.
	 */
	sync_mode = READ_ONCE(state->ctrls.sync_mode);
	if (sync_mode) {
		ret = ds5_sync_mode_serdes(state, sync_mode, sync_mode->cur.val);
		if (ret)
			dev_warn(&state->client->dev,
				"%s(): serializer ESYNC after HW reset failed (%d)\n",
				__func__, ret);
	}

	if (dev_type == DS5_DEVICE_TYPE_D58X) {
		struct ds5 *owner = state->ds5_dev->ds5_primary ?
			state->ds5_dev->ds5_primary : state;
		int mode_ret;

		mode_ret = d500_refresh_device_mode(owner, true);
		if (mode_ret)
			dev_warn(&state->client->dev,
				 "%s(): D58x device-mode refresh after HW reset failed (%d)\n",
				 __func__, mode_ret);
	}

	WRITE_ONCE(state->ds5_dev->last_reset_jiffies, jiffies);
	if (post_dfu_reset)
		WRITE_ONCE(state->dfu_dev.manifest_complete, false);

	return 0;
}

#ifdef CONFIG_VIDEO_D4XX_SERDES
/*
 * The caller holds maintenance_sem. A probe while USB owns the camera
 * must not start another reset or wait for the full reset timeout.
 */
static int ds5_d585f_reconnect(struct ds5 *state, bool verify)
{
	struct ds5_dev *dev = state->ds5_dev;
	u16 status, type;
	int attempt, ret = 0;

	/* STREAMON and GVD can be the first operation after a silent restart. */
	if (!READ_ONCE(dev->d585f_reconnect) &&
	    !READ_ONCE(dev->d585f_check) &&
	    !(verify && READ_ONCE(dev->d585_product_id) == D585F_PID))
		return 0;

	mutex_lock(&dev->hwmc_lock);
	if (!READ_ONCE(dev->d585f_reconnect)) {
		if (!verify && !READ_ONCE(dev->d585f_check))
			goto out;
		/* Consume before checking so a concurrent NACK is not lost. */
		WRITE_ONCE(dev->d585f_check, false);
		/* Recheck only the read-only mapping. Drop the SerDes and
		 * I/O locks between attempts while keeping HWMC serialized.
		 */
		for (attempt = 1; ; attempt++) {
			ret = ds5_d585f_control(state, false);
			if ((ret != -ETIMEDOUT && ret != -EREMOTEIO) ||
			    attempt == DS5_D585F_CHECK_ATTEMPTS)
				break;
			dev_warn_ratelimited(&state->client->dev,
					     "D585F mapping read failed (%d), retry %d\n",
					     ret, attempt);
			usleep_range(DS5_I2C_RETRY_DELAY_US,
				     DS5_I2C_RETRY_DELAY_US + 500);
		}
		if (ret != -ENOLINK) {
			if (ret)
				WRITE_ONCE(dev->d585f_check, true);
			goto out;
		}

		/* No host reset ran. Invalidate all roles once, even if restoring
		 * the serializer succeeds before HKR is ready.
		 */
		WRITE_ONCE(dev->d585f_reconnect, true);
		atomic_inc(ds5_get_reset_gen(state));
		WRITE_ONCE(dev->cached_device_type, DS5_DEVICE_TYPE_UNKNOWN);
		ds5_reset_streaming_flags(dev);
		dev_info(&state->client->dev, "D585F lost GMSL translation, restoring camera\n");
	}
	ret = ds5_d585f_control(state, true);
	if (ret)
		goto out;
	ret = ds5_read_poll(state, DS5_HW_RESET_READY_REG, &status);
	if (ret)
		goto out;
	if (status != DS5_HW_RESET_READY_EXPECTED_VAL) {
		ret = -EAGAIN;
		goto out;
	}
	ret = ds5_read_poll(state, DS5_DEVICE_TYPE, &type);
	if (ret)
		goto out;
	if (type != DS5_DEVICE_TYPE_D58X) {
		ret = -ENODEV;
		goto out;
	}
	WRITE_ONCE(dev->cached_device_type, type);
	ret = ds5_finish_reset(state, type, false, false);
	if (ret)
		WRITE_ONCE(dev->cached_device_type, DS5_DEVICE_TYPE_UNKNOWN);
	else
		WRITE_ONCE(dev->d585f_reconnect, false);
out:
	mutex_unlock(&dev->hwmc_lock);
	return ret;
}
#endif

/* Keep all peer HWMC commands out of the entire reset,
 * including failure exits. Lock order is hwmc_lock, then ds5_dev->lock. */
static int ds5_hw_reset_with_recovery(struct ds5 *state)
{
	struct ds5_dev *dev = state->ds5_dev;
	int ret;

	mutex_lock(&dev->hwmc_lock);
	ret = ds5_hw_reset_with_recovery_locked(state);
	mutex_unlock(&dev->hwmc_lock);

	return ret;
}


/* --- Descriptor-published controls: generic executors ---------------------
 * docs/camera-control-descriptor.md §12.3. A control the camera published is
 * operated from its record alone; the three that keep driver code are the
 * switch arms in ds5_s_ctrl()/ds5_g_volatile_ctrl(), reached by ds5_ctrl_hooked().
 */

/* The instance owning @ctrl's handler. Each sensor has a handler of its own,
 * so the handler identifies the node; the MUX's is the last form.
 */
static struct ds5 *ds5_ctrl_state(struct v4l2_ctrl *ctrl)
{
	struct ds5_sensor *sensor = ctrl->priv;

	if (sensor) {
		switch (sensor->mux_pad) {
		case DS5_MUX_PAD_DEPTH:
			return container_of(ctrl->handler, struct ds5,
					    ctrls.handler_depth);
		case DS5_MUX_PAD_RGB:
			return container_of(ctrl->handler, struct ds5,
					    ctrls.handler_rgb);
		case DS5_MUX_PAD_IR:
			return container_of(ctrl->handler, struct ds5,
					    ctrls.handler_y8);
		case DS5_MUX_PAD_IMU:
			return container_of(ctrl->handler, struct ds5,
					    ctrls.handler_imu);
		default:
			break;
		}
	}
	return container_of(ctrl->handler, struct ds5, ctrls.handler);
}

/* The record for @cid on @sensor, or NULL for a built-in control. */
static const struct ds5_desc_ctrl *
ds5_ctrl_record(struct ds5 *state, const struct ds5_sensor *sensor, u32 cid)
{
	const struct ds5_desc_ctrl *ctrls;
	unsigned int i, n;

	if (!sensor)
		return NULL;
	/* The pair is republished by a post-reset reload; snapshot it as the
	 * format readers do. Records themselves are module-lifetime.
	 */
	mutex_lock(&state->ds5_dev->lock);
	ctrls = sensor->desc_ctrls;
	n = sensor->n_desc_ctrls;
	mutex_unlock(&state->ds5_dev->lock);
	for (i = 0; i < n; i++)
		if (ctrls[i].cid == cid)
			return &ctrls[i];
	return NULL;
}

/* A reload can swap in a record of another shape under the same CID; the
 * registered storage is what the executors copy into.
 */
/* One control object serves both the records and the built-in arms, so what
 * must agree is the storage both read: value or pointer, element count and
 * size. The built-in exposure is an INTEGER relabelled U32, same storage.
 */
static bool ds5_ctrl_shape_eq(const struct v4l2_ctrl *ctrl, u32 type,
			      bool is_ptr, u32 elems, u32 elem_size)
{
	if (ctrl->is_ptr != is_ptr || ctrl->elems != elems ||
	    ctrl->elem_size != elem_size)
		return false;
	if (ctrl->type == type)
		return true;
	return !is_ptr &&
	       (ctrl->type == V4L2_CTRL_TYPE_INTEGER ||
		ctrl->type == V4L2_CTRL_TYPE_U32) &&
	       (type == V4L2_CTRL_TYPE_INTEGER || type == V4L2_CTRL_TYPE_U32);
}

static bool ds5_ctrl_record_fits(const struct ds5_desc_ctrl *c,
				 const struct v4l2_ctrl *ctrl)
{
	return ds5_ctrl_shape_eq(ctrl, c->type,
				 c->type >= V4L2_CTRL_COMPOUND_TYPES || c->elems > 1,
				 c->elems, c->elem_size);
}

/* External sync also carries the trigger through the serializer: enabled for
 * External, disabled for any other mode. @mode is the menu index, whose
 * meaning is shared across cameras; the wire value behind it is the camera's.
 */
static int ds5_sync_mode_serdes(struct ds5 *state, struct v4l2_ctrl *ctrl,
				s32 mode)
{
	bool need_esync = mode == DS5_SYNC_MODE_EXTERNAL;

	if (ctrl->is_ptr) {
		dev_warn_once(&state->client->dev,
			      "%s(): sync mode holds no single value; SerDes left as is\n",
			      __func__);
		return 0;
	}
	dev_dbg(&state->client->dev, "%s(): sync_mode=%d -> serializer ESYNC %s\n",
		__func__, mode, need_esync ? "enable" : "disable");
	return ds5_set_ser_esync_tunneling(state, need_esync);
}

/* The raw passthroughs carry their opcode in the caller's payload, so no
 * record can describe them: the driver registers and serves them itself.
 */
static bool ds5_ctrl_driver_owned(u32 cid)
{
	return cid == DS5_CAMERA_CID_HWMC || cid == DS5_CAMERA_CID_HWMC_RW;
}

/* Controls that keep driver code (§10.1). Their records register from the
 * blob, but every read and write takes the existing switch arm, which is the
 * hook: hw_reset sequences the SerDes link and the driver's own lifecycle,
 * erb/ewb carry a librealsense payload convention.
 */
static bool ds5_ctrl_hooked(u32 cid)
{
	switch (cid) {
	case DS5_CAMERA_CID_HW_RESET:
	case DS5_CAMERA_CID_ERB:
	case DS5_CAMERA_CID_EWB:
		return true;
	default:
		return false;
	}
}

/* The errno uvcvideo returns for a UVC Request Error Code (§8.1), so a
 * refusal reads the same over GMSL as over USB.
 */
static int ds5_ctrl_uvc_errno(u16 code)
{
	switch (code) {
	case 1:		/* not ready */
		return -EBUSY;
	case 2:		/* wrong state */
		return -EILSEQ;
	case 3:		/* power */
		return -EREMOTE;
	case 4:		/* out of range */
		return -ERANGE;
	case 5:		/* invalid unit */
	case 6:		/* invalid control */
	case 7:		/* invalid request */
		return -EIO;
	case 8:		/* invalid value within range */
		return -EINVAL;
	default:
		return -EPIPE;
	}
}

/* An asynchronous result (§8.1, §13 B1a/B2): the sequence word advancing past
 * seq0 makes the status this write's; a refusal carries its UVC code beside
 * it. An advance that still reads WIP was another write completing first.
 */
static int ds5_ctrl_seq_status(struct ds5 *state, u16 status_addr, u16 seq0)
{
	unsigned long timeout = jiffies + msecs_to_jiffies(DS5_HWMC_MAX_TIME);
	u16 seq, status = RS_CTRL_STATUS_WIP, code;
	int ret;

	do {
		ret = ds5_read_poll(state, status_addr - RS_CTRL_SEQ_BELOW, &seq);
		if (!ret && seq != seq0) {
			ret = ds5_read_poll(state, status_addr, &status);
			if (!ret && status != RS_CTRL_STATUS_WIP)
				break;
			if (!ret)
				seq0 = seq;
		}
		msleep_range(1);
	} while (time_before(jiffies, timeout));
	if (ret)
		return ret;
	if (status == RS_CTRL_STATUS_WIP)
		return -ETIMEDOUT;
	if (status == RS_CTRL_STATUS_OK)
		return 0;
	ret = ds5_read(state, status_addr - RS_CTRL_CODE_BELOW, &code);
	if (ret)
		return ret;
	dev_dbg(&state->client->dev, "%s(): 0x%04x reports %u, code %u\n",
		__func__, status_addr, status, code);
	if (code)
		return ds5_ctrl_uvc_errno(code);
	return status == RS_CTRL_STATUS_BUSY ? -EBUSY : -EIO;
}

/* Menu runs map absolute indices to wire values; no run means identity.
 * Reverse lookup uses only unmasked indices in [min,max]. Slots below min
 * retain absolute wire-map positions but are not supported choices.
 */
static u16 ds5_ctrl_menu_to_wire(const struct ds5_desc_ctrl *c, s32 index)
{
	return c->wire_map ? c->wire_map[index] : (u16)index;
}

static int ds5_ctrl_wire_to_menu(const struct ds5_desc_ctrl *c, u16 wire,
				 s32 *index)
{
	s32 i;

	if (!c->wire_map) {
		if (wire < c->min || wire > c->max || (c->menu_mask & BIT(wire)))
			return -EBADMSG;
		*index = wire;
		return 0;
	}
	for (i = c->min; i <= c->max; i++) {
		if (c->menu_mask & BIT(i))
			continue;
		if (c->wire_map[i] == wire) {
			*index = i;
			return 0;
		}
	}
	return -EBADMSG;
}

/* Check that the I2C adapter can carry a REG window in one transaction.
 * regmap may split a raw transfer to accommodate adapter quirks, but a
 * descriptor REG window is atomic: refuse rather than publish a prefix.
 * The callers have already matched the control to its record
 * (ds5_ctrl_record_fits()) and the parser bounded the extent.
 */
static int ds5_ctrl_reg_size(struct ds5 *state, const struct ds5_desc_ctrl *c,
			     bool set)
{
	struct i2c_adapter *adapter = state->client->adapter;
	const struct i2c_adapter_quirks *q = adapter->quirks;
	u32 extent = c->reg.extent;

	if (c->flags & (RS_CTRL_F_LSW_LATCH | RS_CTRL_F_MSW_FIRST))
		extent = sizeof(u16);
	if (extent > I2C_SMBUS_BLOCK_MAX &&
	    !i2c_check_functionality(adapter, I2C_FUNC_I2C))
		return -EOPNOTSUPP;
	if (!q)
		return 0;
	if (set) {
		if (q->max_write_len && extent + sizeof(u16) > q->max_write_len)
			return -EMSGSIZE;
	} else if ((q->max_read_len && extent > q->max_read_len) ||
		   (q->max_write_len && sizeof(u16) > q->max_write_len) ||
		   (q->max_num_msgs && q->max_num_msgs < 2) ||
		   (q->max_comb_1st_msg_len &&
		    sizeof(u16) > q->max_comb_1st_msg_len) ||
		   (q->max_comb_2nd_msg_len && extent > q->max_comb_2nd_msg_len)) {
		return -EMSGSIZE;
	}
	return 0;
}

/* REG transport (§5): extent bytes at the resolved address. A scalar is
 * little-endian in a 1/2/4-byte register, an array is the payload verbatim.
 * F_LSW_LATCH is two 16-bit writes, high half first, because firmware acts
 * on the write to the low one. The write and the status poll sit under
 * ds5_dev->lock: three nodes share one result register.
 */
static int ds5_ctrl_reg_set(struct ds5 *state, const struct ds5_desc_ctrl *c,
			    struct v4l2_ctrl *ctrl)
{
	u8 scalar[sizeof(u32)] = { 0 };
	u8 *buf = scalar;
	u16 seq0 = 0;
	int ret;

	ret = ds5_ctrl_reg_size(state, c, true);
	if (ret)
		return ret;
	/* A U8/U16/U32 control keeps even a single value behind p_new; the
	 * write only reads it, so the window goes out straight from there
	 */
	if (ctrl->is_ptr) {
		buf = ctrl->p_new.p_u8;
	} else {
		u32 val = c->type == V4L2_CTRL_TYPE_MENU ?
			  ds5_ctrl_menu_to_wire(c, ctrl->val) : (u32)ctrl->val;

		buf[0] = val;
		buf[1] = val >> 8;
		buf[2] = val >> 16;
		buf[3] = val >> 24;
	}

	mutex_lock(&state->ds5_dev->lock);
	if (c->status_addr)
		ret = ds5_read(state, c->status_addr - RS_CTRL_SEQ_BELOW, &seq0);
	if (!ret) {
		if (c->flags & RS_CTRL_F_LSW_LATCH) {
			ret = ds5_raw_write(state, c->reg.addr + 2, buf + 2, 2);
			if (!ret)
				ret = ds5_raw_write(state, c->reg.addr, buf, 2);
		} else {
			ret = ds5_raw_write(state, c->reg.addr, buf, c->reg.extent);
		}
	}
	if (!ret && c->status_addr)
		ret = ds5_ctrl_seq_status(state, c->status_addr, seq0);
	mutex_unlock(&state->ds5_dev->lock);
	return ret;
}

static int ds5_ctrl_reg_get(struct ds5 *state, const struct ds5_desc_ctrl *c,
			    struct v4l2_ctrl *ctrl)
{
	u8 scalar[sizeof(u32)] = { 0 };
	u8 *buf = scalar;
	u32 val;
	int ret;

	ret = ds5_ctrl_reg_size(state, c, false);
	if (ret)
		return ret;
	if (ctrl->is_ptr) {
		buf = kzalloc(c->reg.extent, GFP_KERNEL);
		if (!buf)
			return -ENOMEM;
	}
	/* The register file loads one 16-bit word per read; clocking past it
	 * returns that word again and risks wedging the I2C slave.
	 */
	if (c->flags & (RS_CTRL_F_LSW_LATCH | RS_CTRL_F_MSW_FIRST)) {
		u16 hi = (c->flags & RS_CTRL_F_MSW_FIRST) ? 0 : 2;

		/* a sibling node's two-word write runs under the same lock */
		mutex_lock(&state->ds5_dev->lock);
		ret = ds5_raw_read(state, c->reg.addr + hi, buf + 2, 2);
		if (!ret)
			ret = ds5_raw_read(state, c->reg.addr + (2 - hi), buf, 2);
		mutex_unlock(&state->ds5_dev->lock);
	} else {
		ret = ds5_raw_read(state, c->reg.addr, buf, c->reg.extent);
	}
	if (!ret && ctrl->is_ptr) {
		memcpy(ctrl->p_new.p_u8, buf, c->reg.extent);
	} else if (!ret) {
		val = (u32)buf[0] | (u32)buf[1] << 8 |
		      (u32)buf[2] << 16 | (u32)buf[3] << 24;
		if (c->type == V4L2_CTRL_TYPE_MENU) {
			ret = val > U16_MAX ? -EBADMSG :
			       ds5_ctrl_wire_to_menu(c, val, &ctrl->val);
		} else {
			/* a negative range means a narrow register holds a signed value */
			if (c->min < 0 && c->reg.extent < 4)
				val = sign_extend32(val, c->reg.extent * 8 - 1);
			ctrl->val = val;
		}
	}
	if (buf != scalar)
		kfree(buf);
	return ret;
}

/* HWMC transport (§5): a hwm_cmd built from the record. The value rides in
 * param1..4 from value_param, or in Data; every other param is zero.
 * A read lands in the command's own Data. An array gets the reply as-is,
 * opcode echo first, as hwmc_rw and the USB hw monitor return it; a scalar
 * takes its value from after the echo. FW may answer more than the control
 * holds (D4xx GETAEROI: 14 B); a published resp_bytes is the least it may send.
 */
static int ds5_ctrl_hwmc_xfer(struct ds5 *state, const struct ds5_desc_ctrl *c,
			      struct v4l2_ctrl *ctrl, bool set)
{
	u32 payload = c->elems * c->elem_size;
	bool raw = ctrl->is_ptr;
	u32 skip = raw ? 0 : 4;
	u32 in_data = (set && !c->hwmc.value_param) ? payload : 0;
	u32 resp_cap = set ? 0 : DS5_HWMC_BUFFER_SIZE;
	u8 opcode = set ? c->hwmc.opcode_set : c->hwmc.opcode_get;
	struct hwm_cmd *cmd;
	bool fw_error;
	u32 *params;
	u16 got = 0;
	int ret;

	if (opcode == 0xFF)
		return -EACCES;
	cmd = kzalloc(sizeof(*cmd) + max(in_data, resp_cap), GFP_KERNEL);
	if (!cmd)
		return -ENOMEM;
	cmd->header = 0x14 + in_data;
	cmd->magic_word = 0xCDAB;
	cmd->opcode = opcode;
	params = &cmd->param1;
	if (set) {
		if (c->hwmc.value_param) {
			unsigned int i;

			for (i = 0; i < c->elems; i++) {
				u32 v;

				if (ctrl->is_ptr)
					v = c->elem_size == 1 ? ctrl->p_new.p_u8[i] :
					    c->elem_size == 2 ? ctrl->p_new.p_u16[i] :
								ctrl->p_new.p_u32[i];
				else if (c->type == V4L2_CTRL_TYPE_MENU)
					v = ds5_ctrl_menu_to_wire(c, ctrl->val);
				else
					v = ctrl->val;
				params[c->hwmc.value_param - 1 + i] = v;
			}
		} else if (ctrl->is_ptr) {
			memcpy(cmd->Data, ctrl->p_new.p_u8, payload);
		} else {
			u32 v = c->type == V4L2_CTRL_TYPE_MENU ?
				ds5_ctrl_menu_to_wire(c, ctrl->val) : ctrl->val;

			memcpy(cmd->Data, &v, min_t(u32, payload, sizeof(v)));
		}
	}
	/* raw_response: an array's reply carries a firmware failure as its
	 * first 4 bytes; a scalar's comes back as -EREMOTEIO.
	 */
	ret = ds5_hwmc_xfer(state, sizeof(*cmd) + in_data, cmd,
			    set ? NULL : cmd->Data, resp_cap, &got, raw, false);
	if (ret || set)
		goto out;
	fw_error = raw && got == sizeof(s32) &&
		   memcmp(cmd->Data, &cmd->opcode, sizeof(cmd->opcode));
	if (!fw_error &&
	    (memcmp(cmd->Data, &cmd->opcode, sizeof(cmd->opcode)) ||
	     got < c->hwmc.resp_bytes ||
	     (!raw && got < skip + payload))) {
		ret = -EBADMSG;
		goto out;
	}
	if (raw) {
		memset(ctrl->p_new.p_u8, 0, payload);
		memcpy(ctrl->p_new.p_u8, cmd->Data, min_t(u32, got, payload));
	} else {
		u32 val = 0;

		memcpy(&val, cmd->Data + skip, min_t(u32, payload, sizeof(val)));
		if (c->type == V4L2_CTRL_TYPE_MENU)
			ret = val > U16_MAX ? -EBADMSG :
			      ds5_ctrl_wire_to_menu(c, val, &ctrl->val);
		else
			ctrl->val = val;
	}
out:
	kfree(cmd);
	return ret;
}

/* Both directions return -EBUSY mid HW reset, when the device type - and so
 * the D4xx/D58x register map - is not yet known.
 */
static int ds5_ctrl_desc_set(struct ds5 *state, const struct ds5_desc_ctrl *c,
			     struct v4l2_ctrl *ctrl)
{
	if (READ_ONCE(state->ds5_dev->cached_device_type) == DS5_DEVICE_TYPE_UNKNOWN)
		return -EBUSY;
	if (!ds5_ctrl_record_fits(c, ctrl))
		return -EIO;
	/* The core validated against the registered range; the record's
	 * may be newer, and the wire map is only as long as its max.
	 */
	if (c->type == V4L2_CTRL_TYPE_MENU &&
	    (ctrl->val < c->min || ctrl->val > c->max ||
	     (c->menu_mask & BIT(ctrl->val))))
		return -ERANGE;
	if (c->transport == RS_CTRL_XPORT_REG)
		return ds5_ctrl_reg_set(state, c, ctrl);
	return ds5_ctrl_hwmc_xfer(state, c, ctrl, true);
}

static int ds5_ctrl_desc_get(struct ds5 *state, const struct ds5_desc_ctrl *c,
			     struct v4l2_ctrl *ctrl);

/* A sync-mode write and the SerDes step after it. If that step fails, the
 * camera goes back to the mode it had, read first: the control is volatile,
 * so the core never updates cur.val.
 */
static int ds5_sync_mode_set(struct ds5 *state, const struct ds5_desc_ctrl *c,
			     struct v4l2_ctrl *ctrl)
{
	s32 mode = ctrl->val, prev = ctrl->default_value;
	int ret;

	if (!ctrl->is_ptr && !ds5_ctrl_desc_get(state, c, ctrl))
		prev = ctrl->val;
	ctrl->val = mode;
	ret = ds5_ctrl_desc_set(state, c, ctrl);
	if (ret)
		return ret;
	ret = ds5_sync_mode_serdes(state, ctrl, mode);
	if (!ret || ctrl->is_ptr)
		return ret;
	dev_warn(&state->client->dev,
		 "%s(): sync mode %d: SerDes step failed (%d), restoring mode %d\n",
		 __func__, mode, ret, prev);
	ctrl->val = prev;
	if (ds5_ctrl_desc_set(state, c, ctrl))
		dev_err(&state->client->dev,
			"%s(): camera left in sync mode %d\n", __func__, mode);
	else
		ds5_sync_mode_serdes(state, ctrl, prev);
	ctrl->val = mode;
	return ret;
}

static int ds5_ctrl_desc_get(struct ds5 *state, const struct ds5_desc_ctrl *c,
			     struct v4l2_ctrl *ctrl)
{
	if (READ_ONCE(state->ds5_dev->cached_device_type) == DS5_DEVICE_TYPE_UNKNOWN)
		return -EBUSY;
	if (!ds5_ctrl_record_fits(c, ctrl))
		return -EIO;
	if (c->transport == RS_CTRL_XPORT_REG)
		return ds5_ctrl_reg_get(state, c, ctrl);
	return ds5_ctrl_hwmc_xfer(state, c, ctrl, false);
}

static bool ds5_ctrl_arm_fits(const struct v4l2_ctrl *ctrl);

static int ds5_s_ctrl(struct v4l2_ctrl *ctrl)
{
	struct ds5 *state = ds5_ctrl_state(ctrl);
	struct v4l2_subdev *sd = &state->mux.sd.subdev;
	struct ds5_sensor *sensor = (struct ds5_sensor *)ctrl->priv;
	enum ds5_mux_pad role = ds5_role(state, sensor);
	bool is_depth = role == DS5_MUX_PAD_DEPTH;
	bool is_rgb = role == DS5_MUX_PAD_RGB;
	bool is_imu = role == DS5_MUX_PAD_IMU;
	const struct ds5_desc_ctrl *desc_ctrl;
	const struct d500_dpp_ctrl_desc *dpp_desc;
	int ret = -EINVAL;
	u16 base;

	v4l2_dbg(3, 1, sd, "ctrl: %s, value: %d\n", ctrl->name, ctrl->val);
	dev_dbg(&state->client->dev, "%s(): %s - ctrl: %s, value: %d\n",
		__func__, ds5_get_sensor_name(state), ctrl->name, ctrl->val);

	mutex_lock(&state->lock);
	ds5_dfu_read_lock(&ds5_maintenance_sem);
	ret = ds5_prepare_access(state, false);
	if (ret) {
		ds5_dfu_read_unlock(&ds5_maintenance_sem);
		mutex_unlock(&state->lock);
		return ret;
	}
	/* A control the camera published is operated from its record; the
	 * three hooked ones are served by their switch arms below.
	 */
	desc_ctrl = ds5_ctrl_record(state, sensor, ctrl->id);
	if (desc_ctrl && !ds5_ctrl_hooked(ctrl->id)) {
		if (ctrl->id == DS5_CAMERA_CID_SYNC_MODE)
			ret = ds5_sync_mode_set(state, desc_ctrl, ctrl);
		else
			ret = ds5_ctrl_desc_set(state, desc_ctrl, ctrl);
		goto unlock;
	}
	if (!ds5_ctrl_arm_fits(ctrl)) {
		ret = -EIO;
		goto unlock;
	}
	/* Block base of the built-in arms (legacy layout); no hooked arm uses it */
	base = is_rgb ? DS5_RGB_CONTROL_BASE : DS5_DEPTH_CONTROL_BASE;
	dpp_desc = d500_dpp_ctrl_desc(ctrl->id);
	if (dpp_desc) {
		const struct d500_dpp_xu_control *control =
			(const struct d500_dpp_xu_control *)ctrl->p_new.p_u8;
		bool minz_locked = false;

		if (control->param_count > ARRAY_SIZE(control->params)) {
			ret = -EINVAL;
			goto unlock;
		}
		if (dpp_desc->idle_only && sensor && sensor->streaming) {
			ret = -EBUSY;
			goto unlock;
		}
		if (ctrl->id == D500_CAMERA_CID_MINZ) {
			struct d500_dpp_xu_control current_control;
			bool geometry_changed;

			/*
			 * Serialize MinZ XU I/O against sibling stream changes.
			 */
			mutex_lock(&state->ds5_dev->lock);
			minz_locked = true;
			if (state->ds5_dev->depth_streaming ||
			    state->ds5_dev->ir_streaming) {
				ret = d500_dpp_xu_read(state, dpp_desc,
							&current_control);
				if (ret)
					goto unlock_dpp;
				geometry_changed =
					memcmp(control, &current_control,
					       offsetof(struct d500_dpp_xu_control, params)) ||
					control->params[D500_MINZ_FILTER_TYPE] !=
						current_control.params[D500_MINZ_FILTER_TYPE] ||
					control->params[D500_MINZ_DOWNSCALE_RATIO] !=
						current_control.params[D500_MINZ_DOWNSCALE_RATIO];
				if (geometry_changed) {
					ret = -EBUSY;
					goto unlock_dpp;
				}
			}
		}
		ret = d500_dpp_xu_write(state, dpp_desc, control);
unlock_dpp:
		if (minz_locked)
			mutex_unlock(&state->ds5_dev->lock);
		goto unlock;
	}

	switch (ctrl->id) {
	case V4L2_CID_ANALOGUE_GAIN:
		ret = ds5_write(state, base | DS5_MANUAL_GAIN, ctrl->val);
		break;

	case V4L2_CID_EXPOSURE_AUTO:
		ret = ds5_hw_set_auto_exposure(state, role, base, ctrl->val);
		break;

	case V4L2_CID_EXPOSURE_ABSOLUTE:
		ret = ds5_hw_set_exposure(state, role, base, ctrl->val);
		break;
	case V4L2_CID_BRIGHTNESS:
		if (is_rgb)
			ret = ds5_write(state, base | DS5_RGB_BRIGHTNESS,
					(u16)(s16)ctrl->val);
		break;
	case V4L2_CID_CONTRAST:
		if (is_rgb)
			ret = ds5_write(state, base | DS5_RGB_CONTRAST,
					ctrl->val);
		break;
	case V4L2_CID_GAMMA:
		if (is_rgb)
			ret = ds5_write(state, base | DS5_RGB_GAMMA,
					ctrl->val);
		break;
	case V4L2_CID_SATURATION:
		if (is_rgb)
			ret = ds5_write(state, base |
				ds5_rgb_ctrl_offset(state,
						    DS5_RGB_SATURATION,
						    D58X_RGB_SATURATION),
					ctrl->val);
		break;
	case V4L2_CID_SHARPNESS:
		if (is_rgb)
			ret = ds5_write(state, base |
				ds5_rgb_ctrl_offset(state,
						    DS5_RGB_SHARPNESS,
						    D58X_RGB_SHARPNESS),
					ctrl->val);
		break;
	case V4L2_CID_WHITE_BALANCE_TEMPERATURE:
		if (is_rgb)
			ret = ds5_write(state, base |
				ds5_rgb_ctrl_offset(state,
						    DS5_RGB_WHITE_BALANCE_TEMP,
						    D58X_RGB_WHITE_BALANCE_TEMP),
					ctrl->val);
		break;
	case V4L2_CID_HUE:
		if (is_rgb && ds5_is_d58x(state))
			ret = ds5_write(state, base | D58X_RGB_HUE,
					(u16)(s16)ctrl->val);
		break;
	case V4L2_CID_AUTO_WHITE_BALANCE:
		if (is_rgb)
			ret = ds5_write(state, base |
				ds5_rgb_ctrl_offset(state,
						    DS5_RGB_AUTO_WHITE_BALANCE,
						    D58X_RGB_AUTO_WHITE_BALANCE),
					ctrl->val);
		break;
	case V4L2_CID_POWER_LINE_FREQUENCY:
		if (is_rgb)
			ret = ds5_write(state, base |
				ds5_rgb_ctrl_offset(state,
						    DS5_RGB_POWER_LINE_FREQ,
						    D58X_RGB_POWER_LINE_FREQ),
					ctrl->val);
		break;
	case V4L2_CID_EXPOSURE_AUTO_PRIORITY:
		if (is_rgb)
			ret = ds5_write(state, base |
				ds5_rgb_ctrl_offset(state,
						    DS5_RGB_AE_PRIORITY,
						    D58X_RGB_AE_PRIORITY),
					ctrl->val);
		break;
	case DS5_CAMERA_CID_LASER_POWER:
		if (!is_rgb)
			ret = ds5_write(state, base | DS5_LASER_POWER,
					ctrl->val);
		break;
	case DS5_CAMERA_CID_MANUAL_LASER_POWER:
		if (!is_rgb)
			ret = ds5_write(state, base | DS5_MANUAL_LASER_POWER,
					ctrl->val);
		break;
	case DS5_CAMERA_DEPTH_CALIBRATION_TABLE_SET:
		dev_dbg(&state->client->dev,
			"%s(): DS5_CAMERA_DEPTH_CALIBRATION_TABLE_SET \n",	__func__);
		if (ctrl->p_new.p) {
			struct hwm_cmd *calib_cmd;
			dev_dbg(&state->client->dev,
				"%s(): table id: 0x%x\n",
				__func__, *((u8 *)ctrl->p_new.p + 2));
			if (DEPTH_CALIBRATION_ID == *((u8 *)ctrl->p_new.p + 2)) {
				calib_cmd = devm_kzalloc(&state->client->dev,
					sizeof(struct hwm_cmd) + 256, GFP_KERNEL);
				if (!calib_cmd) {
					dev_err(&state->client->dev,
						"%s(): Can't allocate memory for 0x%x\n",
						__func__, ctrl->id);
					ret = -ENOMEM;
					break;
				}
				memcpy(calib_cmd, &set_calib_data, sizeof(set_calib_data));
				calib_cmd->header = 276;
				calib_cmd->param1 = DEPTH_CALIBRATION_ID;
				memcpy(calib_cmd->Data, (u8 *)ctrl->p_new.p, 256);
				ret = ds5_set_calibration_data(state, calib_cmd,
					sizeof(struct hwm_cmd) + 256);
				devm_kfree(&state->client->dev, calib_cmd);
			}
		}
		break;
	case DS5_CAMERA_COEFF_CALIBRATION_TABLE_SET:
			dev_dbg(&state->client->dev,
				"%s(): DS5_CAMERA_COEFF_CALIBRATION_TABLE_SET \n",
				__func__);
			if (ctrl->p_new.p) {
				struct hwm_cmd *calib_cmd;
				dev_dbg(&state->client->dev,
					"%s(): table id %d\n",
					__func__, *((u8 *)ctrl->p_new.p + 2));
				if (COEF_CALIBRATION_ID == *((u8 *)ctrl->p_new.p + 2)) {
					calib_cmd = devm_kzalloc(&state->client->dev,
						sizeof(struct hwm_cmd) + 512, GFP_KERNEL);
					if (!calib_cmd) {
						dev_err(&state->client->dev,
							"%s(): Can't allocate memory for 0x%x\n",
							__func__, ctrl->id);
						ret = -ENOMEM;
						break;
					}
				memcpy(calib_cmd, &set_calib_data, sizeof (set_calib_data));
				calib_cmd->header = 532;
				calib_cmd->param1 = COEF_CALIBRATION_ID;
				memcpy(calib_cmd->Data, (u8 *)ctrl->p_new.p, 512);
				ret = ds5_set_calibration_data(state, calib_cmd,
						sizeof(struct hwm_cmd) + 512);
				devm_kfree(&state->client->dev, calib_cmd);
			}
		}
		break;
	case DS5_CAMERA_CID_AE_ROI_SET:
		if (ctrl->p_new.p_u16) {
			struct hwm_cmd ae_roi_cmd;
			memcpy(&ae_roi_cmd, &set_ae_roi, sizeof(ae_roi_cmd));
			ae_roi_cmd.param1 = *((u16 *)ctrl->p_new.p_u16);
			ae_roi_cmd.param2 = *((u16 *)ctrl->p_new.p_u16 + 1);
			ae_roi_cmd.param3 = *((u16 *)ctrl->p_new.p_u16 + 2);
			ae_roi_cmd.param4 = *((u16 *)ctrl->p_new.p_u16 + 3);
			ret = ds5_hwmc_xfer(state, sizeof(struct hwm_cmd),
				&ae_roi_cmd, NULL, 0, NULL, false, false);
		}
		break;
	case DS5_CAMERA_CID_AE_SETPOINT_SET:
		if (ctrl->p_new.p_s32) {
			struct hwm_cmd *ae_setpoint_cmd;
			dev_dbg(&state->client->dev, "%s():0x%x \n",
				__func__, *(ctrl->p_new.p_s32));
			ae_setpoint_cmd = devm_kzalloc(&state->client->dev,
					sizeof(struct hwm_cmd) + 4, GFP_KERNEL);
			if (!ae_setpoint_cmd) {
				dev_err(&state->client->dev,
					"%s(): Can't allocate memory for 0x%x\n",
					__func__, ctrl->id);
				ret = -ENOMEM;
				break;
			}
			memcpy(ae_setpoint_cmd, &set_ae_setpoint, sizeof (set_ae_setpoint));
			memcpy(ae_setpoint_cmd->Data, (u8 *)ctrl->p_new.p_s32, 4);
			ret = ds5_hwmc_xfer(state, sizeof(struct hwm_cmd) + 4,
					ae_setpoint_cmd, NULL, 0, NULL, false, false);
			devm_kfree(&state->client->dev, ae_setpoint_cmd);
		}
		break;
	case DS5_CAMERA_CID_AE_MODE: {
		/* selector in param1; FW rejects while streaming (ERR_HWNotReady) */
		struct hwm_cmd ae_type_cmd;

		memcpy(&ae_type_cmd, &set_ae_type, sizeof(ae_type_cmd));
		ae_type_cmd.param1 = ctrl->val;
		dev_dbg(&state->client->dev, "%s(): AE_MODE set %d\n",
			__func__, ctrl->val);
		ret = ds5_hwmc_xfer(state, sizeof(struct hwm_cmd), &ae_type_cmd,
				     NULL, 0, NULL, false, false);
		}
		break;
	case DS5_CAMERA_CID_ERB:
		if (ctrl->p_new.p_u8) {
			u16 offset = 0;
			u16 size = 0;
			u16 len = 0;
			struct hwm_cmd *erb_cmd;

			offset = *(ctrl->p_new.p_u8) << 8;
			offset |= *(ctrl->p_new.p_u8 + 1);
			size = *(ctrl->p_new.p_u8 + 2) << 8;
			size |= *(ctrl->p_new.p_u8 + 3);

			dev_dbg(&state->client->dev, "%s(): offset %x, size: %x\n",
							__func__, offset, size);
			if (size > ctrl->dims[0] - 4) {
				ret = -EINVAL;
				break;
			}
			/* FW returns the opcode followed by the requested EEPROM bytes. */
			len = sizeof(struct hwm_cmd) + size + sizeof(u32);
			erb_cmd = devm_kzalloc(&state->client->dev,	len, GFP_KERNEL);
			if (!erb_cmd) {
				dev_err(&state->client->dev,
					"%s(): Can't allocate memory for 0x%x\n",
					__func__, ctrl->id);
				ret = -ENOMEM;
				break;
			}
			memcpy(erb_cmd, &erb, sizeof(struct hwm_cmd));
			erb_cmd->param1 = offset;
			erb_cmd->param2 = size;
			ret = ds5_hwmc_xfer(state, sizeof(struct hwm_cmd), erb_cmd,
					erb_cmd->Data, len - sizeof(*erb_cmd),
					&size, false, false);
			if (ret || size < sizeof(u32)) {
				dev_err(&state->client->dev,
					"%s(): ERB cmd failed, ret: %d,"
					"requested size: %d, actual size: %d\n",
					__func__, ret, erb_cmd->param2, size);
				devm_kfree(&state->client->dev, erb_cmd);
				ret = -EAGAIN;
				break;
			}

			// Actual size returned from FW
			*(ctrl->p_new.p_u8 + 2) = (size & 0xFF00) >> 8;
			*(ctrl->p_new.p_u8 + 3) = (size & 0x00FF);

			memcpy(ctrl->p_new.p_u8 + 4, erb_cmd->Data + 4, size - 4);
			dev_dbg(&state->client->dev, "%s(): 0x%x 0x%x 0x%x 0x%x \n",
				__func__,
				*(ctrl->p_new.p_u8),
				*(ctrl->p_new.p_u8+1),
				*(ctrl->p_new.p_u8+2),
				*(ctrl->p_new.p_u8+3));
			devm_kfree(&state->client->dev, erb_cmd);
		}
		break;
	case DS5_CAMERA_CID_EWB:
		if (ctrl->p_new.p_u8) {
			u16 offset = 0;
			u16 size = 0;
			struct hwm_cmd *ewb_cmd;

			offset = *((u8 *)ctrl->p_new.p_u8) << 8;
			offset |= *((u8 *)ctrl->p_new.p_u8 + 1);
			size = *((u8 *)ctrl->p_new.p_u8 + 2) << 8;
			size |= *((u8 *)ctrl->p_new.p_u8 + 3);

			if (size > ctrl->dims[0] - 4 ||
			    sizeof(*ewb_cmd) + size > DS5_HWMC_BUFFER_SIZE) {
				ret = -EINVAL;
				break;
			}

			dev_dbg(&state->client->dev, "%s():0x%x 0x%x 0x%x 0x%x\n",
					__func__,
					*((u8 *)ctrl->p_new.p_u8),
					*((u8 *)ctrl->p_new.p_u8 + 1),
					*((u8 *)ctrl->p_new.p_u8 + 2),
					*((u8 *)ctrl->p_new.p_u8 + 3));

			ewb_cmd = devm_kzalloc(&state->client->dev,
					sizeof(struct hwm_cmd) + size,
					GFP_KERNEL);
			if (!ewb_cmd) {
				dev_err(&state->client->dev,
					"%s(): Can't allocate memory for 0x%x\n",
					__func__, ctrl->id);
				ret = -ENOMEM;
				break;
			}
			memcpy(ewb_cmd, &ewb, sizeof(ewb));
			ewb_cmd->header = 0x14 + size;
			ewb_cmd->param1 = offset; // start index
			ewb_cmd->param2 = size; // size
			memcpy(ewb_cmd->Data, (u8 *)ctrl->p_new.p_u8 + 4, size);
			ret = ds5_hwmc_xfer(state, sizeof(struct hwm_cmd) + size,
					ewb_cmd, NULL, 0, NULL, false, false);
			if (ret) {
				dev_err(&state->client->dev,
					"%s(): EWB cmd failed, ret: %d,"
					"requested size: %d, actual size: %d\n",
					__func__, ret, ewb_cmd->param2, size);
				devm_kfree(&state->client->dev, ewb_cmd);
				ret = -EAGAIN;
				break;
			}

			devm_kfree(&state->client->dev, ewb_cmd);
		}
		break;
	case DS5_CAMERA_CID_HWMC:
		if (ctrl->p_new.p_u8) {
			u16 size = 0;
			struct hwm_cmd *cmd = (struct hwm_cmd *)ctrl->p_new.p_u8;
			u32 cmd_len = (u32)cmd->header + 4;

			u16 pid = READ_ONCE(state->ds5_dev->d585_product_id);

			if (cmd_len < sizeof(*cmd) || cmd_len > DS5_HWMC_BUFFER_SIZE) {
				ret = -EINVAL;
				break;
			}
			if (cmd->opcode == 0x20 &&
			    (ds5_is_d58x(state) || pid == D585_2C_PROTO_PID ||
			     pid == D585_3C_PROTO_PID)) {
				ret = ds5_hw_reset_with_recovery(state);
				break;
			}
			if (ds5_is_d58x(state) &&
			    cmd->opcode == cmd_switch_to_dfu.opcode) {
				ret = ds5_hwmc_send_dfu(state, cmd_len, cmd);
				break;
			}

			ret = ds5_hwmc_xfer(state, cmd_len, cmd, cmd->Data,
					     ctrl->dims[0] - sizeof(*cmd) - 4, &size, true, false);
			if (ret)
				break;
			if (ctrl->dims[0] < DS5_HWMC_BUFFER_SIZE) {
				ret = -ENODATA;
				break;
			}
			/*This is needed for legacy hwmc */
			size += 4; // SIZE_OF_HW_MONITOR_HEADER
			cmd->Data[1000] = (unsigned char)((size) & 0x00FF);
			cmd->Data[1001] = (unsigned char)(((size) & 0xFF00) >> 8);
		}
		break;
	case DS5_CAMERA_CID_HWMC_RW:
		if (ctrl->p_new.p_u8) {
			struct hwm_cmd *cmd = (struct hwm_cmd *)ctrl->p_new.p_u8;
			u32 cmd_len = (u32)cmd->header + 4;

			if (!sensor) {
				ret = -EINVAL;
				break;
			}

			if (cmd_len < sizeof(*cmd) || cmd_len > DS5_HWMC_BUFFER_SIZE) {
				ret = -EINVAL;
				break;
			}

			if (cmd->opcode == 0x20) {
				ret = ds5_hw_reset_with_recovery(state);
				break;
			}

			mutex_lock(&state->ds5_dev->hwmc_lock);
			sensor->hwmc_rw_response_valid = false;
			sensor->hwmc_rw_response_len = 0;
			if (cmd->opcode == cmd_switch_to_dfu.opcode) {
				ret = ds5_hwmc_send_dfu_locked(state, cmd_len, cmd);
			} else if (cmd->opcode == DS5_HWMC_PFD_OPCODE) {
				/* SDK unsigned updates already issue PFD with
				 * require_response=false. Preserve that SET-only path
				 * when executing HWMC_RW during SET. */
				ret = ds5_hwmc_xfer_locked(state, cmd_len, cmd, NULL,
							 0, NULL, false, false);
			} else {
				ret = ds5_hwmc_xfer_locked(state, cmd_len, cmd,
						 sensor->hwmc_rw_response,
						 sizeof(sensor->hwmc_rw_response),
						 &sensor->hwmc_rw_response_len, true, false);
			}
			sensor->hwmc_rw_response_gen = atomic_read(ds5_get_reset_gen(state));
			sensor->hwmc_rw_response_valid = !ret && sensor->hwmc_rw_response_len;
			mutex_unlock(&state->ds5_dev->hwmc_lock);
		}
		break;
	case DS5_CAMERA_CID_HW_RESET:
		dev_info(&state->client->dev, "%s(): HW reset requested via V4L2 control\n",
			__func__);
		ret = ds5_hw_reset_with_recovery(state);
		break;
	case DS5_CAMERA_CID_VISUAL_PRESET:
		if (is_depth)
			ret = ds5_write(state, base | DS5_VISUAL_PRESET,
					ctrl->val);
		break;
	case DS5_CAMERA_CID_SYNC_MODE:
		dev_info(&state->client->dev, "%s(): XU SYNC_MODE control received, value: %d\n",
			__func__, ctrl->val);
		if (is_depth) {
			u16 wire = ctrl->val == DS5_SYNC_MODE_EXTERNAL &&
				   ds5_sync_full_slave(state) ?
				   DS5_SYNC_WIRE_SLAVE_FULL : ctrl->val;

			ret = ds5_write(state, base | DS5_CAMERA_SYNC_MODE, wire);
			dev_info(&state->client->dev, "%s(): SYNC_MODE command passed to FW, addr: 0x%x, value: %d, ret: %d\n",
				__func__, base | DS5_CAMERA_SYNC_MODE, wire, ret);
			if (!ret)
				ret = ds5_sync_mode_serdes(state, ctrl, ctrl->val);
		}
		break;
	case D500_CAMERA_CID_DEVICE_MODE:
		if (is_depth &&
		    READ_ONCE(state->ds5_dev->cached_device_type) ==
			    DS5_DEVICE_TYPE_D58X)
			ret = d500_set_device_mode(state, ctrl->val);
		break;
	case D500_CAMERA_CID_DUAL_RGB_AE_POLICY:
		if (is_depth &&
		    READ_ONCE(state->ds5_dev->cached_device_type) ==
			    DS5_DEVICE_TYPE_D58X)
			ret = d500_set_ae_policy(state, ctrl->val);
		break;
	case D500_CAMERA_CID_GYRO_SENSITIVITY:
		if (is_imu &&
		    READ_ONCE(state->ds5_dev->cached_device_type) ==
			    DS5_DEVICE_TYPE_D58X)
			ret = d500_set_gyro_sensitivity(state, ctrl->val);
		break;
	case D500_CAMERA_CID_ACCEL_SENSITIVITY:
		if (is_imu &&
		    READ_ONCE(state->ds5_dev->cached_device_type) ==
			    DS5_DEVICE_TYPE_D58X)
			ret = d500_set_accel_sensitivity(state, ctrl->val);
		break;
	case D500_CAMERA_CID_ALIGNED_DEPTH:
		if (is_depth &&
		    READ_ONCE(state->ds5_dev->cached_device_type) ==
			    DS5_DEVICE_TYPE_D58X)
			ret = d500_set_aligned_depth(state, ctrl->val);
		break;
	case D500_CAMERA_CID_PASSIVE_DEPTH:
		if (is_depth &&
		    READ_ONCE(state->ds5_dev->cached_device_type) ==
			    DS5_DEVICE_TYPE_D58X)
			ret = d500_set_passive_depth(state, ctrl->val);
		break;
	case D500_CAMERA_CID_OD_DISTANCE:
		if (is_depth &&
		    READ_ONCE(state->ds5_dev->cached_device_type) ==
			    DS5_DEVICE_TYPE_D58X)
			ret = d500_set_od_distance(state, ctrl->val);
		break;
	case DS5_CAMERA_CID_PWM:
		if (is_depth)
			ret = ds5_write(state, base | DS5_PWM_FREQUENCY, ctrl->val);
		break;
	case DS5_CAMERA_CID_READOUT_SHAPING:
		if (is_depth) {
			ret = ds5_write(state, base | DS5_READOUT_SHAPING, ctrl->val);
			dev_dbg(&state->client->dev, "%s(): readout_shaping addr: 0x%x, value: %d, ret: %d\n",
				__func__, base | DS5_READOUT_SHAPING, ctrl->val, ret);
		}
		break;
	}

unlock:
	ds5_dfu_read_unlock(&ds5_maintenance_sem);
	mutex_unlock(&state->lock);

	return ret;
}

static int ds5_get_calibration_data(struct ds5 *state, enum table_id id,
		unsigned char *table, unsigned int length)
{
	struct hwm_cmd *cmd;
	int ret;
	u16 table_length = 0;

	cmd = devm_kzalloc(&state->client->dev,
			sizeof(struct hwm_cmd) + length + 4, GFP_KERNEL);
	if (!cmd) {
		dev_err(&state->client->dev, "%s(): Can't allocate memory\n", __func__);
		return -ENOMEM;
	}

	memcpy(cmd, &get_calib_data, sizeof(get_calib_data));
	cmd->param1 = id;
	ret = ds5_hwmc_xfer(state, sizeof(struct hwm_cmd), cmd, cmd->Data,
			     length + 4, &table_length, false, false);
	if (ret) {
		dev_err(&state->client->dev,
				"%s(): Failed to get calibration table %d, error: %d\n",
				__func__, id, ret);
		devm_kfree(&state->client->dev, cmd);
		return ret;
	}

	if (table_length != length + 4 ||
	    memcmp(cmd->Data, &get_calib_data.opcode, sizeof(u32))) {
		dev_err(&state->client->dev,
			"%s(): invalid calibration table %d response (length %u, expected %u)\n",
			__func__, id, table_length, length + 4);
		devm_kfree(&state->client->dev, cmd);
		return -EBADMSG;
	}

	// first 4 bytes are opcode HWM, not part of calibration table
	memcpy(table, cmd->Data + 4, length);
	devm_kfree(&state->client->dev, cmd);
	return 0;
}

/* Caller holds hwmc_lock, including the reset recovery path. */
static int ds5_gvd_locked(struct ds5 *state, unsigned char *data, u32 buf_len)
{
	u16 length = 0;
	int ret;

	ret = ds5_hwmc_xfer_locked(state, sizeof(gvd), &gvd, data, buf_len,
				   &length, false, false);
	if (ret)
		return ret;
	/* Native GVD controls have a fixed product-specific size. Do not expose
	 * a zero-filled tail as firmware metadata when the response is truncated.
	 */
	if (length != buf_len)
		return -ENODATA;
	if (memcmp(data, &gvd.opcode, sizeof(gvd.opcode)))
		return -EBADMSG;
	return 0;
}

static int ds5_gvd(struct ds5 *state, unsigned char *data, u32 buf_len)
{
	int ret;

	mutex_lock(&state->ds5_dev->hwmc_lock);
	ret = ds5_gvd_locked(state, data, buf_len);
	mutex_unlock(&state->ds5_dev->hwmc_lock);
	return ret;
}

static int d500_refresh_product_id_locked(struct ds5 *state)
{
	unsigned char *data;
	u16 pid;
	int ret = -ENOMEM;

	data = kzalloc(DS5_GVD_LEN_D5XX, GFP_KERNEL);
	if (!data)
		goto out;
	ret = ds5_gvd_locked(state, data, DS5_GVD_LEN_D5XX);
	if (ret)
		goto out;

	pid = data[D585_GVD_PID_OFFSET] |
	      (data[D585_GVD_PID_OFFSET + 1] << 8);
	if (!pid || pid == 0xffff) {
		ret = -ENODATA;
		goto out;
	}

	/* Keep the last valid hardware PID for reset recovery and ESYNC. */
	WRITE_ONCE(state->ds5_dev->d585_product_id, pid);
	dev_info(&state->client->dev, "%s(): D585 PID 0x%04x\n",
		 __func__, pid);
out:
	kfree(data);
	return ret;
}

static int ds5_g_volatile_ctrl_impl(struct ds5 *state, struct v4l2_ctrl *ctrl,
				  struct ds5_sensor *sensor)
{
	enum ds5_mux_pad role = ds5_role(state, sensor);
	bool is_depth = role == DS5_MUX_PAD_DEPTH;
	bool is_rgb = role == DS5_MUX_PAD_RGB;
	bool is_imu = role == DS5_MUX_PAD_IMU;
	u32 data;
	const struct ds5_desc_ctrl *desc_ctrl;
	const struct d500_dpp_ctrl_desc *dpp_desc;
	int ret = 0;
	u16 base;
	u16 reg;

	desc_ctrl = ds5_ctrl_record(state, sensor, ctrl->id);
	if (desc_ctrl && !ds5_ctrl_hooked(ctrl->id))
		return ds5_ctrl_desc_get(state, desc_ctrl, ctrl);
	if (!ds5_ctrl_arm_fits(ctrl))
		return -EIO;
	/* Block base of the built-in arms (legacy layout); no hooked arm uses it */
	base = is_rgb ? DS5_RGB_CONTROL_BASE : DS5_DEPTH_CONTROL_BASE;

	dev_dbg(&state->client->dev, "%s(): %s - ctrl: %s \n",
		__func__, ds5_get_sensor_name(state), ctrl->name);

	dpp_desc = d500_dpp_ctrl_desc(ctrl->id);
	if (dpp_desc) {
		return d500_dpp_xu_read(state, dpp_desc,
					(struct d500_dpp_xu_control *)ctrl->p_new.p_u8);
	}

	switch (ctrl->id) {

	case V4L2_CID_ANALOGUE_GAIN:
		if (is_imu)
			return -EINVAL;
		ret = ds5_read(state, base | DS5_MANUAL_GAIN, ctrl->p_new.p_u16);
		break;

	case V4L2_CID_EXPOSURE_AUTO:
		if (is_imu)
			return -EINVAL;
		ds5_read(state, base | DS5_AUTO_EXPOSURE_MODE, &reg);
		*ctrl->p_new.p_u16 = reg;
		/* see ds5_hw_set_auto_exposure */
		if (!is_rgb) {
			if (reg == 1)
				*ctrl->p_new.p_u16 = V4L2_EXPOSURE_APERTURE_PRIORITY;
			else if (reg == 0)
				*ctrl->p_new.p_u16 = V4L2_EXPOSURE_MANUAL;
		}

		if (is_rgb && reg == 8)
			*ctrl->p_new.p_u16 = V4L2_EXPOSURE_APERTURE_PRIORITY;

		break;

	case V4L2_CID_EXPOSURE_ABSOLUTE:
		if (is_imu)
			return -EINVAL;
		/* see ds5_hw_set_exposure */
		ds5_read(state, base | DS5_MANUAL_EXPOSURE_MSB, &reg);
		data = ((u32)reg << 16) & 0xffff0000;
		ds5_read(state, base | DS5_MANUAL_EXPOSURE_LSB, &reg);
		data |= reg;
		*ctrl->p_new.p_u32 = data;
		break;

	case V4L2_CID_BRIGHTNESS:
		if (!is_rgb)
			return -EINVAL;
		ret = ds5_read(state, base | DS5_RGB_BRIGHTNESS, &reg);
		if (!ret)
			*ctrl->p_new.p_s32 = (s16)reg;
		break;
	case V4L2_CID_CONTRAST:
		if (!is_rgb)
			return -EINVAL;
		ret = ds5_read(state, base | DS5_RGB_CONTRAST, &reg);
		if (!ret)
			*ctrl->p_new.p_s32 = reg;
		break;
	case V4L2_CID_GAMMA:
		if (!is_rgb)
			return -EINVAL;
		ret = ds5_read(state, base | DS5_RGB_GAMMA, &reg);
		if (!ret)
			*ctrl->p_new.p_s32 = reg;
		break;
	case V4L2_CID_SATURATION:
		if (is_rgb)
			ret = ds5_read(state, base |
				ds5_rgb_ctrl_offset(state,
						    DS5_RGB_SATURATION,
						    D58X_RGB_SATURATION),
					ctrl->p_new.p_u16);
		break;
	case V4L2_CID_SHARPNESS:
		if (is_rgb)
			ret = ds5_read(state, base |
				ds5_rgb_ctrl_offset(state,
						    DS5_RGB_SHARPNESS,
						    D58X_RGB_SHARPNESS),
					ctrl->p_new.p_u16);
		break;
	case V4L2_CID_WHITE_BALANCE_TEMPERATURE:
		if (is_rgb)
			ret = ds5_read(state, base |
				ds5_rgb_ctrl_offset(state,
						    DS5_RGB_WHITE_BALANCE_TEMP,
						    D58X_RGB_WHITE_BALANCE_TEMP),
					ctrl->p_new.p_u16);
		break;
	case V4L2_CID_HUE:
		if (is_rgb && ds5_is_d58x(state)) {
			ret = ds5_read(state, base | D58X_RGB_HUE, &reg);
			if (!ret)
				*ctrl->p_new.p_s32 = (s16)reg;
		}
		break;
	case V4L2_CID_AUTO_WHITE_BALANCE:
		if (is_rgb)
			ret = ds5_read(state, base |
				ds5_rgb_ctrl_offset(state,
						    DS5_RGB_AUTO_WHITE_BALANCE,
						    D58X_RGB_AUTO_WHITE_BALANCE),
					ctrl->p_new.p_u16);
		break;
	case V4L2_CID_POWER_LINE_FREQUENCY:
		if (is_rgb)
			ret = ds5_read(state, base |
				ds5_rgb_ctrl_offset(state,
						    DS5_RGB_POWER_LINE_FREQ,
						    D58X_RGB_POWER_LINE_FREQ),
					ctrl->p_new.p_u16);
		break;
	case V4L2_CID_EXPOSURE_AUTO_PRIORITY:
		if (is_rgb)
			ret = ds5_read(state, base |
				ds5_rgb_ctrl_offset(state,
						    DS5_RGB_AE_PRIORITY,
						    D58X_RGB_AE_PRIORITY),
					ctrl->p_new.p_u16);
		break;

	case DS5_CAMERA_CID_LASER_POWER:
		if (!is_rgb)
			ds5_read(state, base | DS5_LASER_POWER, ctrl->p_new.p_u16);
		break;

	case DS5_CAMERA_CID_MANUAL_LASER_POWER:
		if (!is_rgb)
			ds5_read(state, base | DS5_MANUAL_LASER_POWER, ctrl->p_new.p_u16);
		break;

	case DS5_CAMERA_CID_LOG:
		{
			u16 log_size = 0;

			ret = ds5_hwmc_xfer(state, sizeof(log_prepare), &log_prepare,
					     ctrl->p_new.p_u8, ctrl->dims[0],
					     &log_size, false, true);
			data = log_size;
		}
		dev_dbg(&state->client->dev, "%s(): log size 0x%x\n", __func__, data);
		if (ret < 0)
			return ret;
		if (!data)
			return 0;
		break;
	case DS5_CAMERA_DEPTH_CALIBRATION_TABLE_GET:
		ret = ds5_get_calibration_data(state, DEPTH_CALIBRATION_ID,
				ctrl->p_new.p_u8, 256);
		break;
	case DS5_CAMERA_COEFF_CALIBRATION_TABLE_GET:
		ret = ds5_get_calibration_data(state, COEF_CALIBRATION_ID,
				ctrl->p_new.p_u8, 512);
		break;
	case DS5_CAMERA_CID_FW_VERSION:
		ret = ds5_read(state, DS5_FW_VERSION, &state->fw_version);
		ret = ds5_read(state, DS5_FW_BUILD, &state->fw_build);
		*ctrl->p_new.p_u32 = state->fw_version << 16;
		*ctrl->p_new.p_u32 |= state->fw_build;
		break;
	case DS5_CAMERA_CID_GVD:
		ret = ds5_gvd(state, ctrl->p_new.p_u8,
				ctrl->elems * ctrl->elem_size);
		break;
	case DS5_CAMERA_CID_AE_ROI_GET:
		if (ctrl->p_new.p_u16) {
			/* D4xx FW answers 14 B, D58x 12: echo, the four corners, maybe more */
			u16 len = sizeof(struct hwm_cmd) + DS5_HWMC_BUFFER_SIZE;
			u16 dataLen = 0;
			struct hwm_cmd *ae_roi_cmd;
			ae_roi_cmd = devm_kzalloc(&state->client->dev, len, GFP_KERNEL);
			if (!ae_roi_cmd) {
				dev_err(&state->client->dev,
					"%s(): Can't allocate memory for 0x%x\n",
					__func__, ctrl->id);
				ret = -ENOMEM;
				break;
			}
			memcpy(ae_roi_cmd, &get_ae_roi, sizeof(struct hwm_cmd));
			ret = ds5_hwmc_xfer(state, sizeof(struct hwm_cmd), ae_roi_cmd,
						ae_roi_cmd->Data, len - sizeof(*ae_roi_cmd),
					&dataLen, false, false);
			if (!ret && dataLen < 4 + 8)
				ret = -EBADMSG;
			if (!ret)
				memcpy(ctrl->p_new.p_u16, ae_roi_cmd->Data + 4, 8);
			devm_kfree(&state->client->dev, ae_roi_cmd);
		}
		break;
	case DS5_CAMERA_CID_AE_SETPOINT_GET:
	if (ctrl->p_new.p_s32) {
		u16 len = sizeof(struct hwm_cmd) + 8;
		u16 dataLen = 0;
		struct hwm_cmd *ae_setpoint_cmd;
		ae_setpoint_cmd = devm_kzalloc(&state->client->dev,	len, GFP_KERNEL);
		if (!ae_setpoint_cmd) {
			dev_err(&state->client->dev,
					"%s(): Can't allocate memory for 0x%x\n",
					__func__, ctrl->id);
			ret = -ENOMEM;
			break;
		}
		memcpy(ae_setpoint_cmd, &get_ae_setpoint, sizeof(struct hwm_cmd));
		ret = ds5_hwmc_xfer(state, sizeof(struct hwm_cmd), ae_setpoint_cmd,
				    ae_setpoint_cmd->Data, len - sizeof(*ae_setpoint_cmd),
				    &dataLen, false, false);
		memcpy(ctrl->p_new.p_s32, ae_setpoint_cmd->Data + 4, 4);
		dev_dbg(&state->client->dev, "%s(): len: %d, 0x%x \n",
			__func__, dataLen, *(ctrl->p_new.p_s32));
		devm_kfree(&state->client->dev, ae_setpoint_cmd);
		}
		break;
	case DS5_CAMERA_CID_AE_MODE:
	if (ctrl->p_new.p_s32) {
		/* ETAeType (4 bytes) follows the 4-byte HWMC status header */
		u16 len = sizeof(struct hwm_cmd) + 8;
		u16 dataLen = 0;
		u32 ae_type = 0;
		struct hwm_cmd *ae_type_cmd;

		ae_type_cmd = devm_kzalloc(&state->client->dev, len, GFP_KERNEL);
		if (!ae_type_cmd) {
			dev_err(&state->client->dev,
				"%s(): Can't allocate memory for 0x%x\n",
				__func__, ctrl->id);
			ret = -ENOMEM;
			break;
		}
		memcpy(ae_type_cmd, &get_ae_type, sizeof(struct hwm_cmd));
		ret = ds5_hwmc_xfer(state, sizeof(struct hwm_cmd), ae_type_cmd,
				    ae_type_cmd->Data, len - sizeof(*ae_type_cmd),
				    &dataLen, false, false);
		if (!ret)
			memcpy(&ae_type, ae_type_cmd->Data + 4, sizeof(ae_type));
		*(ctrl->p_new.p_s32) = ae_type;
		dev_dbg(&state->client->dev, "%s(): AE_MODE get %d, len %d\n",
			__func__, *(ctrl->p_new.p_s32), dataLen);
		devm_kfree(&state->client->dev, ae_type_cmd);
		}
		break;
	case DS5_CAMERA_CID_HWMC_RW:
		if (ctrl->p_new.p_u8) {
			unsigned char *data = (unsigned char *)ctrl->p_new.p_u8;
			u16 dataLen;
			u16 bufLen = ctrl->dims[0];

			if (!sensor) {
				ret = -EINVAL;
				break;
			}

			mutex_lock(&state->ds5_dev->hwmc_lock);
			dataLen = sensor->hwmc_rw_response_len;
			if (!sensor->hwmc_rw_response_valid ||
			    sensor->hwmc_rw_response_gen != atomic_read(ds5_get_reset_gen(state))) {
				ret = -ENODATA;
				mutex_unlock(&state->ds5_dev->hwmc_lock);
				break;
			}
			if ((dataLen < 4) || (dataLen > bufLen - 4)) {
				ret = -EBADMSG;
				sensor->hwmc_rw_response_valid = false;
				mutex_unlock(&state->ds5_dev->hwmc_lock);
				break;
			}
			memset(data, 0, bufLen);
			memcpy(data, sensor->hwmc_rw_response, dataLen);
			/* This is needed for librealsense, to align there code with UVC,
			 * last word is length - 4 bytes header length */
			dataLen -= 4;
			data[bufLen - 4] = (unsigned char)(dataLen & 0x00FF);
			data[bufLen - 3] = (unsigned char)((dataLen & 0xFF00) >> 8);
			data[bufLen - 2] = 0;
			data[bufLen - 1] = 0;
			mutex_unlock(&state->ds5_dev->hwmc_lock);
		}
		break;
	case DS5_CAMERA_CID_VISUAL_PRESET:
		if (is_depth && ctrl->p_new.p_s32) {
			ret = ds5_read(state, base | DS5_VISUAL_PRESET, &reg);
			if (!ret)
				*ctrl->p_new.p_s32 = reg;
		}
		break;
	case DS5_CAMERA_CID_SOC_PVT_TEMPERATURE:
		if (!is_depth)
			return -EINVAL;
		ret = ds5_read(state, base | DS5_SOC_PVT_TEMPERATURE, &reg);
		if (!ret)
			*ctrl->p_new.p_s32 = (s16)reg;
		break;
	case DS5_CAMERA_CID_OHM_TEMPERATURE:
		if (!is_depth)
			return -EINVAL;
		ret = ds5_read(state, base | DS5_OHM_TEMPERATURE, &reg);
		if (!ret)
			*ctrl->p_new.p_s32 = (s16)reg;
		break;
	case DS5_CAMERA_CID_PROJECTOR_TEMPERATURE:
		if (!is_depth)
			return -EINVAL;
		ret = ds5_read(state, base | DS5_PROJECTOR_TEMPERATURE, &reg);
		if (!ret)
			*ctrl->p_new.p_s32 = (s16)reg;
		break;
	case DS5_CAMERA_CID_ERROR_CODE:
		if (!is_depth)
			return -EINVAL;
		{
			u16 dev_type = state->ds5_dev ?
				READ_ONCE(state->ds5_dev->cached_device_type) :
				DS5_DEVICE_TYPE_UNKNOWN;

			/* UNKNOWN (mid-reset): a read could hit the D4xx exposure alias. */
			if (dev_type == DS5_DEVICE_TYPE_UNKNOWN)
				return -EBUSY;
			if (dev_type != DS5_DEVICE_TYPE_D58X &&
			    !ds5_fw_at_least(state, DS5_FW_ERROR_CODE_MIN))
				return -EOPNOTSUPP;
			ret = ds5_read(state, base | DS5_ERROR_CODE, &reg);
			if (!ret)
				*ctrl->p_new.p_s32 = reg & 0xff;
			break;
		}
	case DS5_CAMERA_CID_SYNC_MODE:
		/* Only old FW reports 3 or 4; FW 5.17.3.20+ reads back 0-2. */
		if (is_depth &&
		    !ds5_read(state, base | DS5_CAMERA_SYNC_MODE, &reg))
			*ctrl->p_new.p_s32 = reg > DS5_SYNC_MODE_EXTERNAL &&
					     reg <= DS5_SYNC_WIRE_SNAPSHOT &&
					     ds5_sync_full_slave(state) ?
					     DS5_SYNC_MODE_EXTERNAL : reg;
		break;
	case D500_CAMERA_CID_DEVICE_MODE:
		if (is_depth && ctrl->p_new.p_s32 &&
		    READ_ONCE(state->ds5_dev->cached_device_type) ==
			    DS5_DEVICE_TYPE_D58X) {
			u32 mode;

			ret = d500_get_device_mode(state, &mode);
			if (!ret) {
				*ctrl->p_new.p_s32 = mode;
				mutex_lock(&state->ds5_dev->lock);
				state->ds5_dev->configured_device_mode = mode;
				mutex_unlock(&state->ds5_dev->lock);
			}
		}
		break;
	case D500_CAMERA_CID_DUAL_RGB_AE_POLICY:
		if (is_depth && ctrl->p_new.p_s32 &&
		    READ_ONCE(state->ds5_dev->cached_device_type) ==
			    DS5_DEVICE_TYPE_D58X) {
			u32 policy;

			ret = d500_get_ae_policy(state, &policy);
			if (!ret)
				*ctrl->p_new.p_s32 = policy;
		}
		break;
	case D500_CAMERA_CID_GYRO_SENSITIVITY:
		if (is_imu && ctrl->p_new.p_s32 &&
		    READ_ONCE(state->ds5_dev->cached_device_type) ==
			    DS5_DEVICE_TYPE_D58X) {
			u32 sensitivity;

			ret = d500_get_gyro_sensitivity(state, &sensitivity);
			if (!ret)
				*ctrl->p_new.p_s32 = sensitivity;
		}
		break;
	case D500_CAMERA_CID_ACCEL_SENSITIVITY:
		if (is_imu && ctrl->p_new.p_s32 &&
		    READ_ONCE(state->ds5_dev->cached_device_type) ==
			    DS5_DEVICE_TYPE_D58X) {
			u32 sensitivity;

			ret = d500_get_accel_sensitivity(state, &sensitivity);
			if (!ret)
				*ctrl->p_new.p_s32 = sensitivity;
		}
		break;
	case D500_CAMERA_CID_ALIGNED_DEPTH:
		if (is_depth &&
		    READ_ONCE(state->ds5_dev->cached_device_type) ==
			    DS5_DEVICE_TYPE_D58X)
			ret = d500_get_aligned_depth(state, &ctrl->val);
		break;
	case D500_CAMERA_CID_PASSIVE_DEPTH:
		if (is_depth && ctrl->p_new.p_s32 &&
		    READ_ONCE(state->ds5_dev->cached_device_type) ==
			    DS5_DEVICE_TYPE_D58X) {
			u32 mode;

			ret = d500_get_passive_depth(state, &mode);
			if (!ret)
				*ctrl->p_new.p_s32 = mode;
		}
		break;
	case D500_CAMERA_CID_OD_DISTANCE:
		if (is_depth &&
		    READ_ONCE(state->ds5_dev->cached_device_type) ==
			    DS5_DEVICE_TYPE_D58X)
			ret = d500_get_od_distance(state, &ctrl->val);
		break;
	case DS5_CAMERA_CID_PWM:
		if (is_depth)
			ds5_read(state, base | DS5_PWM_FREQUENCY, ctrl->p_new.p_u16);
		break;
	case DS5_CAMERA_CID_READOUT_SHAPING:
		if (is_depth)
			ds5_read(state, base | DS5_READOUT_SHAPING, ctrl->p_new.p_u16);  /* FW may return 0xFFFF if register uninitialised; surfaced as-is to userspace */
		break;
	}
	return ret;
}

static int ds5_g_volatile_ctrl(struct v4l2_ctrl *ctrl)
{
	struct ds5 *state = ds5_ctrl_state(ctrl);
	struct ds5_sensor *sensor = (struct ds5_sensor *)ctrl->priv;
	int ret;

	ds5_dfu_read_lock(&ds5_maintenance_sem);
	ret = ds5_prepare_access(state, ctrl->id == DS5_CAMERA_CID_GVD);
	if (!ret)
		ret = ds5_g_volatile_ctrl_impl(state, ctrl, sensor);
	ds5_dfu_read_unlock(&ds5_maintenance_sem);
	return ret;
}

static const struct v4l2_ctrl_ops ds5_ctrl_ops = {
	.s_ctrl	= ds5_s_ctrl,
	.g_volatile_ctrl = ds5_g_volatile_ctrl,
};

static const struct v4l2_ctrl_config ds5_ctrl_log = {
	.ops = &ds5_ctrl_ops,
	.id = DS5_CAMERA_CID_LOG,
	.name = "Logger",
	.type = V4L2_CTRL_TYPE_U8,
	.dims = {1024},
	.elem_size = sizeof(u8),
	.flags = V4L2_CTRL_FLAG_VOLATILE | V4L2_CTRL_FLAG_READ_ONLY,
	.step = 1,
};

static const struct v4l2_ctrl_config ds5_ctrl_laser_power = {
	.ops = &ds5_ctrl_ops,
	.id = DS5_CAMERA_CID_LASER_POWER,
	.name = "Laser power on/off",
	.type = V4L2_CTRL_TYPE_BOOLEAN,
	.min = 0,
	.max = 1,
	.step = 1,
	.def = 1,
	.flags = V4L2_CTRL_FLAG_VOLATILE | V4L2_CTRL_FLAG_EXECUTE_ON_WRITE,
};

static const struct v4l2_ctrl_config ds5_ctrl_manual_laser_power = {
	.ops = &ds5_ctrl_ops,
	.id = DS5_CAMERA_CID_MANUAL_LASER_POWER,
	.name = "Manual laser power",
	.type = V4L2_CTRL_TYPE_INTEGER,
	.min = 0,
	.max = 360,
	.step = 30,
	.def = 150,
	.flags = V4L2_CTRL_FLAG_VOLATILE | V4L2_CTRL_FLAG_EXECUTE_ON_WRITE,
};

static const struct v4l2_ctrl_config ds5_ctrl_manual_laser_power_d58x = {
	.ops = &ds5_ctrl_ops,
	.id = DS5_CAMERA_CID_MANUAL_LASER_POWER,
	.name = "Manual laser power",
	.type = V4L2_CTRL_TYPE_INTEGER,
	.min = 0,
	.max = 540,
	.step = 45,
	.def = 225,
	.flags = V4L2_CTRL_FLAG_VOLATILE | V4L2_CTRL_FLAG_EXECUTE_ON_WRITE,
};

static const struct v4l2_ctrl_config ds5_ctrl_fw_version = {
	.ops = &ds5_ctrl_ops,
	.id = DS5_CAMERA_CID_FW_VERSION,
	.name = "fw version",
	.type = V4L2_CTRL_TYPE_U32,
	.dims = {1},
	.elem_size = sizeof(u32),
	.flags = V4L2_CTRL_FLAG_VOLATILE | V4L2_CTRL_FLAG_READ_ONLY,
	.step = 1,
};

static const struct v4l2_ctrl_config ds5_ctrl_gvd = {
	.ops = &ds5_ctrl_ops,
	.id = DS5_CAMERA_CID_GVD,
	.name = "GVD",
	.type = V4L2_CTRL_TYPE_U8,
	.dims = {DS5_GVD_LEN_D4XX},
	.elem_size = sizeof(u8),
	.flags = V4L2_CTRL_FLAG_VOLATILE | V4L2_CTRL_FLAG_READ_ONLY,
	.step = 1,
};

static const struct v4l2_ctrl_config ds5_ctrl_get_depth_calib = {
	.ops = &ds5_ctrl_ops,
	.id = DS5_CAMERA_DEPTH_CALIBRATION_TABLE_GET,
	.name = "get depth calib",
	.type = V4L2_CTRL_TYPE_U8,
	.dims = {256},
	.elem_size = sizeof(u8),
	.flags = V4L2_CTRL_FLAG_VOLATILE | V4L2_CTRL_FLAG_READ_ONLY,
	.step = 1,
};

static const struct v4l2_ctrl_config ds5_ctrl_set_depth_calib = {
	.ops = &ds5_ctrl_ops,
	.id = DS5_CAMERA_DEPTH_CALIBRATION_TABLE_SET,
	.name = "set depth calib",
	.type = V4L2_CTRL_TYPE_U8,
	.dims = {256},
	.elem_size = sizeof(u8),
	.min = 0,
	.max = 0xFFFFFFFF,
	.def = 240,
	.step = 1,
};

static const struct v4l2_ctrl_config ds5_ctrl_get_coeff_calib = {
	.ops = &ds5_ctrl_ops,
	.id = DS5_CAMERA_COEFF_CALIBRATION_TABLE_GET,
	.name = "get coeff calib",
	.type = V4L2_CTRL_TYPE_U8,
	.dims = {512},
	.elem_size = sizeof(u8),
	.flags = V4L2_CTRL_FLAG_VOLATILE | V4L2_CTRL_FLAG_READ_ONLY,
	.step = 1,
};

static const struct v4l2_ctrl_config ds5_ctrl_set_coeff_calib = {
	.ops = &ds5_ctrl_ops,
	.id = DS5_CAMERA_COEFF_CALIBRATION_TABLE_SET,
	.name = "set coeff calib",
	.type = V4L2_CTRL_TYPE_U8,
	.dims = {512},
	.elem_size = sizeof(u8),
	.min = 0,
	.max = 0xFFFFFFFF,
	.def = 240,
	.step = 1,
};

static const struct v4l2_ctrl_config ds5_ctrl_ae_roi_get = {
	.ops = &ds5_ctrl_ops,
	.id = DS5_CAMERA_CID_AE_ROI_GET,
	.name = "ae roi get",
	.type = V4L2_CTRL_TYPE_U8,
	.dims = {8},
	.elem_size = sizeof(u16),
	.flags = V4L2_CTRL_FLAG_VOLATILE | V4L2_CTRL_FLAG_READ_ONLY,
	.step = 1,
};

static const struct v4l2_ctrl_config ds5_ctrl_ae_roi_set = {
	.ops = &ds5_ctrl_ops,
	.id = DS5_CAMERA_CID_AE_ROI_SET,
	.name = "ae roi set",
	.type = V4L2_CTRL_TYPE_U16,
	.dims = {4},
	.min = 0,
	.max = U16_MAX,
	.def = 240,
	.step = 1,
};

static const struct v4l2_ctrl_config ds5_ctrl_ae_setpoint_get = {
	.ops = &ds5_ctrl_ops,
	.id = DS5_CAMERA_CID_AE_SETPOINT_GET,
	.name = "ae setpoint get",
	.type = V4L2_CTRL_TYPE_INTEGER,
	.flags = V4L2_CTRL_FLAG_VOLATILE | V4L2_CTRL_FLAG_READ_ONLY,
	.min = 0,
	.max = 4095,
	.step = 1,
};

static const struct v4l2_ctrl_config ds5_ctrl_ae_setpoint_set = {
	.ops = &ds5_ctrl_ops,
	.id = DS5_CAMERA_CID_AE_SETPOINT_SET,
	.name = "ae setpoint set",
	.type = V4L2_CTRL_TYPE_INTEGER,
	.min = 0,
	.max = 4095,
	.step = 1,
	.def = 0,
};

/* Single R/W control: VOLATILE read (GETAETYPE), EXECUTE_ON_WRITE (SETAETYPE); not read-only */
static const struct v4l2_ctrl_config ds5_ctrl_ae_mode = {
	.ops = &ds5_ctrl_ops,
	.id = DS5_CAMERA_CID_AE_MODE,
	.name = "depth ae mode",
	.type = V4L2_CTRL_TYPE_INTEGER,
	.flags = V4L2_CTRL_FLAG_VOLATILE | V4L2_CTRL_FLAG_EXECUTE_ON_WRITE,
	.min = DS5_AE_TYPE_LEGACY,
	.max = DS5_AE_TYPE_V2,
	.step = 1,
	.def = DS5_AE_TYPE_LEGACY,
};

static const struct v4l2_ctrl_config ds5_ctrl_erb = {
	.ops = &ds5_ctrl_ops,
	.id = DS5_CAMERA_CID_ERB,
	.name = "ERB eeprom read",
	.type = V4L2_CTRL_TYPE_U8,
	.dims = {1020},
	.elem_size = sizeof(u8),
	.min = 0,
	.max = 0xFFFFFFFF,
	.def = 240,
	.step = 1,
	.step = 1,
};

static const struct v4l2_ctrl_config ds5_ctrl_ewb = {
	.ops = &ds5_ctrl_ops,
	.id = DS5_CAMERA_CID_EWB,
	.name = "EWB eeprom write",
	.type = V4L2_CTRL_TYPE_U8,
	.dims = {1020},
	.elem_size = sizeof(u8),
	.min = 0,
	.max = 0xFFFFFFFF,
	.def = 240,
	.step = 1,
	.step = 1,
};

/* The switch arms copy their built-in config's size. A control still shaped
 * like a record that has vanished (until its node re-syncs, or on a subdev
 * node, which never does) must not reach an arm larger than its storage.
 */
static bool ds5_ctrl_arm_fits(const struct v4l2_ctrl *ctrl)
{
	u32 need;

	switch (ctrl->id) {
	case DS5_CAMERA_CID_LOG:
		need = ds5_ctrl_log.dims[0];
		break;
	case DS5_CAMERA_DEPTH_CALIBRATION_TABLE_GET:
	case DS5_CAMERA_DEPTH_CALIBRATION_TABLE_SET:
		need = ds5_ctrl_get_depth_calib.dims[0];
		break;
	case DS5_CAMERA_COEFF_CALIBRATION_TABLE_GET:
	case DS5_CAMERA_COEFF_CALIBRATION_TABLE_SET:
		need = ds5_ctrl_get_coeff_calib.dims[0];
		break;
	case D500_CAMERA_CID_MINZ:
	case D500_CAMERA_CID_DECIMATION:
	case D500_CAMERA_CID_TEMPORAL:
		need = sizeof(struct d500_dpp_xu_control);
		break;
	case DS5_CAMERA_CID_ERB:
	case DS5_CAMERA_CID_EWB:
		need = ds5_ctrl_erb.dims[0];
		break;
	case DS5_CAMERA_CID_AE_ROI_GET:
	case DS5_CAMERA_CID_AE_ROI_SET:
		need = 4 * sizeof(u16);
		break;
	default:
		/* the remaining arms move one scalar through p_u16/p_s32/p_u32 */
		need = sizeof(u32);
		if (!ctrl->is_ptr)
			return true;
		break;
	}
	return ctrl->is_ptr && ctrl->elems * ctrl->elem_size >= need;
}

static const struct v4l2_ctrl_config ds5_ctrl_hwmc = {
	.ops = &ds5_ctrl_ops,
	.id = DS5_CAMERA_CID_HWMC,
	.name = "HWMC",
	.type = V4L2_CTRL_TYPE_U8,
	.dims = {DS5_HWMC_BUFFER_SIZE + 4},
	.elem_size = sizeof(u8),
	.min = 0,
	.max = 0xFFFFFFFF,
	.def = 240,
	.step = 1,
	.step = 1,
};

static const struct v4l2_ctrl_config ds5_ctrl_hwmc_rw = {
	.ops = &ds5_ctrl_ops,
	.id = DS5_CAMERA_CID_HWMC_RW,
	.name = "HWMC_RW",
	.type = V4L2_CTRL_TYPE_U8,
	.dims = {DS5_HWMC_BUFFER_SIZE},
	.elem_size = sizeof(u8),
	.min = 0,
	.max = 0xFFFFFFFF,
	.def = 240,
	.step = 1,
	.flags = V4L2_CTRL_FLAG_VOLATILE | V4L2_CTRL_FLAG_EXECUTE_ON_WRITE,
};

static const struct v4l2_ctrl_config ds5_ctrl_hw_reset = {
	.ops = &ds5_ctrl_ops,
	.id = DS5_CAMERA_CID_HW_RESET,
	.name = "HW Reset",
	.type = V4L2_CTRL_TYPE_BUTTON,
	.min = 0,
	.max = 1,
	.step = 1,
	.def = 0,
	.flags = V4L2_CTRL_FLAG_EXECUTE_ON_WRITE,
};

/* Unified 3-value sync mode menu (RSDEV-6449). */
static const char * const sync_mode_menu[] = {
	[DS5_SYNC_MODE_DEFAULT]  = "Default",
	[DS5_SYNC_MODE_MASTER]   = "Master",
	[DS5_SYNC_MODE_EXTERNAL] = "External Sync",
};

static struct v4l2_ctrl_config ds5_ctrl_sync_mode = {
	.ops = &ds5_ctrl_ops,
	.id = DS5_CAMERA_CID_SYNC_MODE,
	.name = "Camera Sync Mode",
	.type = V4L2_CTRL_TYPE_MENU,
	.min = 0,
	.max = DS5_SYNC_MODE_EXTERNAL,
	.def = 0,
	.qmenu = sync_mode_menu,
	.flags = V4L2_CTRL_FLAG_VOLATILE | V4L2_CTRL_FLAG_EXECUTE_ON_WRITE,
};

static const char * const visual_preset_menu[] = {
	[0] = "Custom",
	[1] = "Default",
	[2] = "Hand",
	[3] = "High Accuracy",
	[4] = "High Density",
	[5] = "Medium Density",
};

static const struct v4l2_ctrl_config ds5_ctrl_visual_preset = {
	.ops = &ds5_ctrl_ops,
	.id = DS5_CAMERA_CID_VISUAL_PRESET,
	.name = "Visual Preset",
	.type = V4L2_CTRL_TYPE_MENU,
	.min = 0,
	.max = 5,
	.def = 1,
	.qmenu = visual_preset_menu,
	.flags = V4L2_CTRL_FLAG_VOLATILE | V4L2_CTRL_FLAG_EXECUTE_ON_WRITE,
};

#define DS5_READ_ONLY_TELEMETRY_FLAGS \
	(V4L2_CTRL_FLAG_VOLATILE | V4L2_CTRL_FLAG_READ_ONLY)

static const struct v4l2_ctrl_config ds5_ctrl_soc_pvt_temperature = {
	.ops = &ds5_ctrl_ops,
	.id = DS5_CAMERA_CID_SOC_PVT_TEMPERATURE,
	.name = "SoC PVT Temperature",
	.type = V4L2_CTRL_TYPE_INTEGER,
	.min = -1289,
	.max = 1289,
	.step = 1,
	.def = 0,
	.flags = DS5_READ_ONLY_TELEMETRY_FLAGS,
};

static const struct v4l2_ctrl_config ds5_ctrl_ohm_temperature = {
	.ops = &ds5_ctrl_ops,
	.id = DS5_CAMERA_CID_OHM_TEMPERATURE,
	.name = "OHM Temperature",
	.type = V4L2_CTRL_TYPE_INTEGER,
	.min = -1289,
	.max = 1289,
	.step = 1,
	.def = 0,
	.flags = DS5_READ_ONLY_TELEMETRY_FLAGS,
};

static const struct v4l2_ctrl_config ds5_ctrl_projector_temperature = {
	.ops = &ds5_ctrl_ops,
	.id = DS5_CAMERA_CID_PROJECTOR_TEMPERATURE,
	.name = "Projector Temperature",
	.type = V4L2_CTRL_TYPE_INTEGER,
	.min = -1289,
	.max = 1289,
	.step = 1,
	.def = 0,
	.flags = DS5_READ_ONLY_TELEMETRY_FLAGS,
};

static const struct v4l2_ctrl_config ds5_ctrl_error_code = {
	.ops = &ds5_ctrl_ops,
	.id = DS5_CAMERA_CID_ERROR_CODE,
	.name = "Error Code",
	.type = V4L2_CTRL_TYPE_INTEGER,
	.min = 0,
	.max = 255,
	.step = 1,
	.def = 0,
	.flags = DS5_READ_ONLY_TELEMETRY_FLAGS,
};

static const char * const d58x_device_mode_menu[] = {
	[D500_DEVICE_MODE_3C] = "3C",
	[D500_DEVICE_MODE_2C] = "2C",
};

static const struct v4l2_ctrl_config ds5_ctrl_device_mode_d58x = {
	.ops = &ds5_ctrl_ops,
	.id = D500_CAMERA_CID_DEVICE_MODE,
	.name = "Device Mode",
	.type = V4L2_CTRL_TYPE_MENU,
	.min = D500_DEVICE_MODE_3C,
	.max = D500_DEVICE_MODE_2C,
	.def = D500_DEVICE_MODE_3C,
	.qmenu = d58x_device_mode_menu,
	.flags = V4L2_CTRL_FLAG_VOLATILE | V4L2_CTRL_FLAG_EXECUTE_ON_WRITE,
};

static const char * const d58x_ae_policy_menu[] = {
	[D500_2C_AE_POLICY_AUTO] = "Auto",
	[D500_2C_AE_POLICY_DEPTH_MASTER] = "Depth Master",
	[D500_2C_AE_POLICY_RGB_MASTER] = "RGB Master",
	[D500_2C_AE_POLICY_HYBRID] = "Hybrid",
};

static const struct v4l2_ctrl_config ds5_ctrl_dual_rgb_ae_policy_d58x = {
	.ops = &ds5_ctrl_ops,
	.id = D500_CAMERA_CID_DUAL_RGB_AE_POLICY,
	.name = "2C AE Policy",
	.type = V4L2_CTRL_TYPE_MENU,
	.min = D500_2C_AE_POLICY_AUTO,
	.max = D500_2C_AE_POLICY_HYBRID,
	.def = D500_2C_AE_POLICY_DEPTH_MASTER,
	.qmenu = d58x_ae_policy_menu,
	.flags = V4L2_CTRL_FLAG_VOLATILE | V4L2_CTRL_FLAG_EXECUTE_ON_WRITE,
};

static const char * const d500_gyro_sensitivity_menu[] = {
	[D500_GYRO_SENSITIVITY_2000_DPS] = "61.0 mDeg/Sec",
	[D500_GYRO_SENSITIVITY_1000_DPS] = "30.5 mDeg/Sec",
	[D500_GYRO_SENSITIVITY_500_DPS] = "15.3 mDeg/Sec",
	[D500_GYRO_SENSITIVITY_250_DPS] = "7.6 mDeg/Sec",
	[D500_GYRO_SENSITIVITY_125_DPS] = "3.8 mDeg/Sec",
};

static const struct v4l2_ctrl_config ds5_ctrl_gyro_sensitivity_d58x = {
	.ops = &ds5_ctrl_ops,
	.id = D500_CAMERA_CID_GYRO_SENSITIVITY,
	.name = "Gyro Sensitivity",
	.type = V4L2_CTRL_TYPE_MENU,
	.min = D500_GYRO_SENSITIVITY_2000_DPS,
	.max = D500_GYRO_SENSITIVITY_125_DPS,
	.def = D500_GYRO_SENSITIVITY_125_DPS,
	.qmenu = d500_gyro_sensitivity_menu,
	.flags = V4L2_CTRL_FLAG_VOLATILE | V4L2_CTRL_FLAG_EXECUTE_ON_WRITE,
};

static const char * const d500_accel_sensitivity_menu[] = {
	[D500_ACCEL_SENSITIVITY_3_G] = "3 g",
	[D500_ACCEL_SENSITIVITY_6_G] = "6 g",
	[D500_ACCEL_SENSITIVITY_12_G] = "12 g",
	[D500_ACCEL_SENSITIVITY_24_G] = "24 g",
};

static const struct v4l2_ctrl_config ds5_ctrl_accel_sensitivity_d58x = {
	.ops = &ds5_ctrl_ops,
	.id = D500_CAMERA_CID_ACCEL_SENSITIVITY,
	.name = "Accel Sensitivity",
	.type = V4L2_CTRL_TYPE_MENU,
	.min = D500_ACCEL_SENSITIVITY_3_G,
	.max = D500_ACCEL_SENSITIVITY_24_G,
	.def = D500_ACCEL_SENSITIVITY_3_G,
	.qmenu = d500_accel_sensitivity_menu,
	.flags = V4L2_CTRL_FLAG_VOLATILE | V4L2_CTRL_FLAG_EXECUTE_ON_WRITE,
};

/* FW emits aligned depth at the configured depth WxH and Z16 on the same VC,
 * so the existing depth formats and frame sizes serve both settings. */
static const struct v4l2_ctrl_config d500_ctrl_aligned_depth = {
	.ops = &ds5_ctrl_ops,
	.id = D500_CAMERA_CID_ALIGNED_DEPTH,
	.name = "Enable Aligned Depth",
	.type = V4L2_CTRL_TYPE_BOOLEAN,
	.min = 0,
	.max = 1,
	.step = 1,
	.def = 0,
	.flags = V4L2_CTRL_FLAG_VOLATILE | V4L2_CTRL_FLAG_EXECUTE_ON_WRITE,
};

static const char * const d58x_passive_depth_menu[] = {
	[D500_PASSIVE_DEPTH_DISABLED] = "Disabled",
	[D500_PASSIVE_DEPTH_ALTERNATING] = "Alternating Passive",
	[D500_PASSIVE_DEPTH_FULL] = "Full Passive",
};

static const struct v4l2_ctrl_config ds5_ctrl_passive_depth_d58x = {
	.ops = &ds5_ctrl_ops,
	.id = D500_CAMERA_CID_PASSIVE_DEPTH,
	.name = "2C Passive Depth Mode",
	.type = V4L2_CTRL_TYPE_MENU,
	.min = D500_PASSIVE_DEPTH_DISABLED,
	.max = D500_PASSIVE_DEPTH_FULL,
	.def = D500_PASSIVE_DEPTH_DISABLED,
	.qmenu = d58x_passive_depth_menu,
	.flags = V4L2_CTRL_FLAG_VOLATILE | V4L2_CTRL_FLAG_EXECUTE_ON_WRITE,
};

static const struct v4l2_ctrl_config d500_ctrl_od_distance = {
	.ops = &ds5_ctrl_ops,
	.id = D500_CAMERA_CID_OD_DISTANCE,
	.name = "Detection Distance",
	.type = V4L2_CTRL_TYPE_BOOLEAN,
	.min = 0,
	.max = 1,
	.step = 1,
	.def = 1,
	.flags = V4L2_CTRL_FLAG_VOLATILE | V4L2_CTRL_FLAG_EXECUTE_ON_WRITE,
};

static const struct v4l2_ctrl_config ds5_ctrl_pwm = {
	.ops = &ds5_ctrl_ops,
	.id = DS5_CAMERA_CID_PWM,
	.name = "PWM Frequency Selector",
	.type = V4L2_CTRL_TYPE_INTEGER,
	.min = 0,
	.max = 1,
	.step = 1,
	.def = 1,
	.flags = V4L2_CTRL_FLAG_VOLATILE | V4L2_CTRL_FLAG_EXECUTE_ON_WRITE,
};

static const struct v4l2_ctrl_config ds5_ctrl_readout_shaping = {
	.ops = &ds5_ctrl_ops,
	.id = DS5_CAMERA_CID_READOUT_SHAPING,
	.name = "readout shaping",
	.type = V4L2_CTRL_TYPE_INTEGER,
	.flags = V4L2_CTRL_FLAG_VOLATILE | V4L2_CTRL_FLAG_EXECUTE_ON_WRITE,
	.min = 0,
	.max = 100,
	.step = 1,
	.def = 0,
};

static int ds5_mux_open(struct v4l2_subdev *sd, struct v4l2_subdev_fh *fh)
{
	struct ds5 *state = v4l2_get_subdevdata(sd);

	dev_dbg(sd->dev, "%s(): %s (%p)\n", __func__, sd->name, fh);

	mutex_lock(&state->lock);
	if (state->dfu_dev.dfu_state_flag)
	{
		mutex_unlock(&state->lock);
		return -EBUSY;
	}

	WRITE_ONCE(state->dfu_dev.device_open_count,
		   state->dfu_dev.device_open_count + 1);
	mutex_unlock(&state->lock);

	return 0;
};

static int ds5_mux_close(struct v4l2_subdev *sd, struct v4l2_subdev_fh *fh)
{
	struct ds5 *state = v4l2_get_subdevdata(sd);

	dev_dbg(sd->dev, "%s(): %s (%p)\n", __func__, sd->name, fh);
	mutex_lock(&state->lock);
	WRITE_ONCE(state->dfu_dev.device_open_count,
		   state->dfu_dev.device_open_count - 1);
	mutex_unlock(&state->lock);
	return 0;
};

static const struct v4l2_subdev_internal_ops ds5_sensor_internal_ops = {
	.open = ds5_mux_open,
	.close = ds5_mux_close,
};

static void ds5_init_ds5_dev(struct ds5 *state, struct ds5_dev *ds5_dev)
{
	state->ds5_dev = ds5_dev;
	mutex_lock(&ds5_dev->lock);
	ds5_dev->ds5_primary = state;
	ds5_dev->serdes_setup_complete = false;
	ds5_dev->cached_device_type = DS5_DEVICE_TYPE_UNKNOWN;
	ds5_dev->d585_product_id = 0;
	ds5_dev->d585f_check = false;
	ds5_dev->d585f_reconnect = false;
	ds5_dev->configured_device_mode = D500_DEVICE_MODE_3C;
	ds5_dev->active_device_mode = D500_DEVICE_MODE_3C;
	ds5_dev->device_mode_valid = false;
	ds5_dev->desc = NULL;
	ds5_dev->desc_state = DS5_DESC_UNKNOWN;
	mutex_unlock(&ds5_dev->lock);
	ds5_reset_streaming_flags(ds5_dev);
}

#ifdef CONFIG_VIDEO_D4XX_SERDES
/* Caller holds serdes_lock__ to retire the slot and claim last-user power-off. */
static bool ds5_release_slot_locked(struct ds5 *state)
{
	struct dser_control *dser_control;
	bool released = false;

	if (!state->ds5_dev)
		return false;

	mutex_lock(&state->ds5_dev->lock);
	if (state->ds5_dev->ds5_primary == state) {
		dser_control = state->ds5_dev->dser_control;
		state->ds5_dev->ds5_primary = NULL;
		state->ds5_dev->serdes_setup_complete = false;
		state->ds5_dev->dser_control = NULL;
		released = true;
	} else {
		dser_control = NULL;
	}
	mutex_unlock(&state->ds5_dev->lock);

	if (!released || !dser_control)
		return false;

	/* Power belongs to the shared DES until its last camera leaves. */
	if (--dser_control->users == 0 && dser_control->powered) {
		dser_control->powered = false;
		return true;
	}
	return false;
}

static void ds5_serdes_cleanup(struct ds5 *state)
{
	struct device *dev = &state->client->dev;
	struct dser_control *dser_control;
	bool power_off;
	int ret;

	if (!state->ser_primary)
		return;

	mutex_lock(&serdes_lock__);
	if (!state->ds5_dev || state->ds5_dev->ds5_primary != state) {
		mutex_unlock(&serdes_lock__);
		return;
	}
	mutex_lock(&state->ds5_dev->lock);
	state->ds5_dev->serdes_setup_complete = false;
	mutex_unlock(&state->ds5_dev->lock);
	dser_control = state->ds5_dev->dser_control;
	if (dser_control)
		dser_control->teardown_users++;
	mutex_unlock(&serdes_lock__);

	/* Keep the slot reserved while I2C teardown runs outside the global lock. */
	if (state->ser_control_setup) {
		state->ser_ops->reset_control(state->ser_dev);
		state->ser_control_setup = false;
	}
	if (state->ser_paired) {
		ret = state->ser_ops->sdev_unpair(state->ser_dev, state->g_ctx.s_dev);
		if (ret)
			dev_warn(dev, "serializer unpair failed: %d\n", ret);
		state->ser_paired = false;
	}
	if (state->dser_control_setup) {
		state->dser_ops->reset_control(state->dser_dev, state->g_ctx.s_dev);
		state->dser_control_setup = false;
	}
	if (state->dser_registered) {
		ret = state->dser_ops->sdev_unregister(state->dser_dev, state->g_ctx.s_dev);
		if (ret)
			dev_warn(dev, "deserializer unregister failed: %d\n", ret);
		state->dser_registered = false;
	}
	mutex_lock(&serdes_lock__);
	power_off = ds5_release_slot_locked(state);
	mutex_unlock(&serdes_lock__);
	if (power_off)
		state->dser_ops->power_off(state->dser_dev);
	mutex_lock(&serdes_lock__);
	if (dser_control && --dser_control->teardown_users == 0 &&
	    dser_control->users == 0)
		dser_control->dser_dev = NULL;
	mutex_unlock(&serdes_lock__);
}

/*
 * i2c_add_driver probes the existing role clients synchronously. Only that
 * task shares terminal link failures. Deferred probes, hotplug and explicit
 * binds get a fresh attempt. Keep DT identities, never failed probe pointers.
 */
static struct task_struct *ds5_registering;

static int ds5_probe_link_error(struct ds5 *state, int error)
{
#ifdef CONFIG_OF
	static struct {
		phandle ser, dser;
		u32 link;
		int error;
	} failed[MAX_DS5_NUM];
	phandle ser, dser;
	int i;

	if (READ_ONCE(ds5_registering) != current ||
	    !ds5_ser_is_max96717(state) || !ds5_dser_is_max96712(state))
		return 0;

	/* Both devices were resolved through phandles in ds5_board_setup. */
	ser = state->ser_dev->of_node->phandle;
	dser = state->dser_dev->of_node->phandle;
	for (i = 0; i < ARRAY_SIZE(failed); i++) {
		if (!failed[i].error) {
			if (error == -EREMOTEIO || error == -ETIMEDOUT) {
				failed[i].ser = ser;
				failed[i].dser = dser;
				failed[i].link = state->gmsl_link;
				failed[i].error = error;
			}
			break;
		}
		if (failed[i].ser == ser && failed[i].dser == dser &&
		    failed[i].link == state->gmsl_link)
			return failed[i].error;
	}
#endif
	return 0;
}

static int ds5_setup_and_link(struct ds5 *state)
{
	int i;
	int err = 0;
	struct device *dev = &state->client->dev;

	err = ds5_probe_link_error(state, 0);
	if (err) {
		dev_err(dev, "link %u already failed during registration: %d\n",
			state->gmsl_link, err);
		return err;
	}

	mutex_lock(&serdes_lock__);
	ds5_init_global_slots_once();
	state->ds5_dev = NULL;
	state->ser_primary = false;
	state->dser_primary = false;
	/* A retiring DES stays reserved until its final hardware operation ends. */
	for (i = 0; i < MAX_DSER_NUM; i++) {
		if (dser_inited[i].dser_dev == state->dser_dev &&
		    dser_inited[i].teardown_users) {
			err = -EPROBE_DEFER;
			goto out_unlock;
		}
	}
	/* Look for existing DS5 instances */
	for (i = 0; i < MAX_DS5_NUM; i++) {
		bool match;
		bool ready;

		mutex_lock(&ds5_inited[i].lock);
		match = ds5_inited[i].ds5_primary &&
			ds5_inited[i].ds5_primary->ser_dev == state->ser_dev;
		ready = ds5_inited[i].serdes_setup_complete;
		mutex_unlock(&ds5_inited[i].lock);
		if (match) { /* Same camera, different stream instance. */
			if (!ready) {
				err = -EPROBE_DEFER;
				goto out_unlock;
			}
			state->ser_primary = false;
			state->ds5_dev = &ds5_inited[i];
			break;
		}
	}
	if (NULL == state->ds5_dev) {
	/* First stream instance for this camera, setup and link new DS5. */
		for (i = 0; i < MAX_DS5_NUM; i++) {
			bool free_slot;

			mutex_lock(&ds5_inited[i].lock);
			free_slot = (NULL == ds5_inited[i].ds5_primary);
			mutex_unlock(&ds5_inited[i].lock);
			if (free_slot) {
				int j;
				ds5_init_ds5_dev(state, &ds5_inited[i]);
				state->ser_primary = true;
				/* Look for matching deserializer */
				state->ds5_dev->dser_control = NULL;
				for (j = 0; j < MAX_DSER_NUM; j++) {
					if (dser_inited[j].dser_dev == state->dser_dev)
						state->ds5_dev->dser_control = &dser_inited[j];
					if (state->ds5_dev->dser_control)
						break;
				}
				if (NULL == state->ds5_dev->dser_control) {
				/* Setup and link new deserializer */
					for (j = 0; j < MAX_DSER_NUM; j++) {
						if (NULL == dser_inited[j].dser_dev) {
							dser_inited[j].dser_dev = state->dser_dev;
							state->ds5_dev->dser_control = &dser_inited[j];
							state->dser_primary = true;
						}
						if (state->ds5_dev->dser_control)
							break;
					}
				}
				if (NULL == state->ds5_dev->dser_control) {
					dev_err(dev, "cannot handle more than %d deserializers\n", MAX_DSER_NUM);
					err = -ENOSPC;
					goto out_unlock;
				} else {
					state->ds5_dev->dser_control->users++;
					dev_info(dev, "Deserializer %s linked\n", dev_name(state->dser_dev));
				}
				break;
			}
		}
	}
	if (NULL == state->ds5_dev) {
		err = -ENOSPC;
		dev_err(dev, "cannot handle more than %d DS5 cameras\n", MAX_DS5_NUM);
	}

out_unlock:
	mutex_unlock(&serdes_lock__);
	return err;
}

/*
 * FIXME
 * temporary solution before changing GMSL data structure or merging all 4 D457
 * sensors into one i2c device. Only first sensor node per max9295 sets up the
 * link.
 */
#ifdef CONFIG_OF
static int ds5_board_setup(struct ds5 *state)
{
	struct device *dev = &state->client->dev;
	struct device_node *node = dev->of_node;
	struct device_node *ser_node;
	struct i2c_client *ser_i2c = NULL;
	struct device_node *dser_node;
	struct i2c_client *dser_i2c = NULL;
	struct device_node *gmsl;
	int value = 0xFFFF;
	const char *str_value;
	int err = -ENODEV;

	state->g_ctx.sdev_reg = state->client->addr;

	err = of_property_read_u32(node, "def-addr",
					&state->g_ctx.sdev_def);
	if (err < 0) {
		dev_err(dev, "def-addr not found\n");
		goto error;
	}

	ser_node = of_parse_phandle(node, "maxim,gmsl-ser-device", 0);
	if (ser_node == NULL) {
		/* check compatibility with jetpack */
		ser_node = of_parse_phandle(node, "nvidia,gmsl-ser-device", 0);
		if (ser_node == NULL) {
			dev_err(dev, "missing %s handle\n", "[maxim|nvidia],gmsl-ser-device");
			err = -EINVAL;
			goto error;
		}
	}
	err = of_property_read_u32(ser_node, "reg", &state->g_ctx.ser_reg);
	dev_dbg(dev,  "serializer reg: 0x%x\n", state->g_ctx.ser_reg);
	if (err < 0) {
		dev_err(dev, "serializer reg not found\n");
		goto error;
	}

	/* The GMSL link is a static board fact stated on the serializer node. */
	if (of_property_read_u32(ser_node, "maxim,gmsl-link-id", &state->gmsl_link))
		state->gmsl_link = DS5_GMSL_LINK_UNSET;
	else if (state->gmsl_link >= DS5_MAX_GMSL_LINKS) {
		dev_err(dev, "illegal maxim,gmsl-link-id %u\n", state->gmsl_link);
		err = -EINVAL;
		goto error;
	}

	ser_i2c = of_find_i2c_device_by_node(ser_node);
	of_node_put(ser_node);

	if (ser_i2c == NULL) {
		err = -EPROBE_DEFER;
		goto error;
	}
	if (ser_i2c->dev.driver == NULL) {
		dev_err(dev, "missing serializer driver\n");
		err = -EPROBE_DEFER;
		goto error;
	}

	state->ser_dev = &ser_i2c->dev;
	/* Initialize serializer interface. Match by name prefix so device-tree
	 * nodes with link suffixes (e.g. max9295_a, max9295_b) are recognized. */
	if (!strncmp(ser_node->name, "max9295", strlen("max9295"))) {
		state->ser_ops = &max9295_interface;
#ifdef D4XX_HAVE_MAX96717
	} else if (!strncmp(ser_node->name, "max96717", strlen("max96717"))) {
		state->ser_ops = &max96717_interface;
#endif
	} else {
		dev_err(dev, "%s: Unsupported serializer = %s\n", __func__, ser_node->name);
		err = -ENODEV;
		goto error;
	}
	dev_info(dev, "Using serializer %s\n", state->ser_ops->name);

	dser_node = of_parse_phandle(node, "maxim,gmsl-dser-device", 0);
	if (dser_node == NULL) {
		dser_node = of_parse_phandle(node, "nvidia,gmsl-dser-device", 0);
		if (dser_node == NULL) {
			dev_err(dev, "missing %s handle\n", "[maxim|nvidia],gmsl-dser-device");
			err = -EINVAL;
			goto error;
		}
	}

	dser_i2c = of_find_i2c_device_by_node(dser_node);

	if (dser_i2c == NULL) {
		err = -EPROBE_DEFER;
		goto error;
	}
	if (dser_i2c->dev.driver == NULL) {
		dev_err(dev, "missing deserializer driver\n");
		err = -EPROBE_DEFER;
		goto error;
	}

	state->dser_dev = &dser_i2c->dev;
	/* Initialize deserializer interface. Match by name prefix so device-tree
	 * nodes with suffixes (e.g. max96712_a) are recognized. */
	if (!strncmp(dser_node->name, "max9296", strlen("max9296"))) {
		state->dser_ops = &max9296_interface;
#ifdef D4XX_HAVE_MAX96712
	} else if (!strncmp(dser_node->name, "max96712", strlen("max96712"))) {
		state->dser_ops = &max96712_interface;
#endif
#ifdef D4XX_HAVE_MAX96724
	} else if (!strncmp(dser_node->name, "max96724",
			    strlen("max96724"))) {
		state->dser_ops = &max96724_interface;
#endif
	} else {
		dev_err(dev, "%s: Unsupported deserializer = %s\n", __func__, dser_node->name);
		/* Should not be used, this is just to make sure we don't have NULL pointers */
		state->dser_ops = &max9296_interface;
		err = -ENODEV;
		goto error;
	}
	dev_info(dev, "Using deserializer %s\n", state->dser_ops->name);
	of_node_put(dser_node);

	/* populate g_ctx from DT */
	gmsl = of_get_child_by_name(node, "gmsl-link");
	if (gmsl == NULL) {
		dev_err(dev, "missing gmsl-link device node\n");
		err = -EINVAL;
		goto error;
	}

	err = of_property_read_string(gmsl, "dst-csi-port", &str_value);
	if (err < 0) {
		dev_err(dev, "No dst-csi-port found\n");
		goto error;
	}
	state->g_ctx.dst_csi_port =
		(!strcmp(str_value, "a")) ? GMSL_CSI_PORT_A : GMSL_CSI_PORT_B;

	err = of_property_read_string(gmsl, "src-csi-port", &str_value);
	if (err < 0) {
		dev_err(dev, "No src-csi-port found\n");
		goto error;
	}
	state->g_ctx.src_csi_port =
		(!strcmp(str_value, "a")) ? GMSL_CSI_PORT_A : GMSL_CSI_PORT_B;

	err = of_property_read_string(gmsl, "csi-mode", &str_value);
	if (err < 0) {
		dev_err(dev, "No csi-mode found\n");
		goto error;
	}

	if (!strcmp(str_value, "1x4")) {
		state->g_ctx.csi_mode = GMSL_CSI_1X4_MODE;
	} else if (!strcmp(str_value, "2x4")) {
		state->g_ctx.csi_mode = GMSL_CSI_2X4_MODE;
	} else if (!strcmp(str_value, "4x2")) {
		state->g_ctx.csi_mode = GMSL_CSI_4X2_MODE;
	} else if (!strcmp(str_value, "2x2")) {
		state->g_ctx.csi_mode = GMSL_CSI_2X2_MODE;
	} else {
		dev_err(dev, "invalid csi mode\n");
		err = -EINVAL;
		goto error;
	}

	err = of_property_read_string(gmsl, "serdes-csi-link", &str_value);
	if (err < 0) {
		dev_err(dev, "No serdes-csi-link found\n");
		goto error;
	}
	state->g_ctx.serdes_csi_link =
		(!strcmp(str_value, "a")) ?
			GMSL_SERDES_CSI_LINK_A : GMSL_SERDES_CSI_LINK_B;

	err = of_property_read_u32(gmsl, "st-vc", &value);
	if (err < 0) {
		dev_err(dev, "No st-vc info\n");
		goto error;
	}
	state->g_ctx.st_vc = value;

	err = of_property_read_u32(gmsl, "vc-id", &value);
	if (err < 0) {
		dev_err(dev, "No vc-id info\n");
		goto error;
	}
	state->g_ctx.dst_vc = value;

	/* Overlays predating maxim,gmsl-link-id encode the link in vc-id. */
	if (state->gmsl_link == DS5_GMSL_LINK_UNSET) {
		state->gmsl_link = state->g_ctx.dst_vc / DS5_MAX_STREAMS;
		dev_warn(dev, "no maxim,gmsl-link-id, using link %u from vc-id %u\n",
			 state->gmsl_link, state->g_ctx.dst_vc);
	}

	err = of_property_read_u32(gmsl, "num-lanes", &value);
	if (err < 0) {
		dev_err(dev, "No num-lanes info\n");
		goto error;
	}
	state->g_ctx.num_csi_lanes = value;
	state->g_ctx.s_dev = dev;

	err = ds5_setup_and_link(state);
error:
	return err;
}
#else /* CONFIG_OF */
// ds5mux i2c ser des
// mux a - 2 0x42 0x48
// mux b - 2 0x44 0x4a
// mux c - 4 0x42 0x48
// mux d - 4 0x44 0x4a
// axiomtek
// mux a - 2 0x42 0x48
// mux b - 2 0x44 0x4a
// mux c - 4 0x62 0x68
// mux d - 4 0x64 0x6a

static int ds5_board_setup(struct ds5 *state)
{
	struct device *dev = &state->client->dev;
	struct d4xx_pdata *pdata = dev->platform_data;
	struct i2c_adapter *adapter = state->client->adapter;
	int bus = adapter->nr;
	int err = 0;
	int i;
	char suffix = pdata->suffix;
	static struct max9295_pdata max9295_pdata = {
		.is_prim_ser = 1, // todo: configurable
		.def_addr = 0x40, // todo: configurable
	};

	static struct max9296_pdata max9296_pdata = {
		.max_src = 2,
		.csi_mode = GMSL_CSI_2X4_MODE,
	};
	static struct i2c_board_info i2c_info_des = {
		I2C_BOARD_INFO("max9296", 0x48),
		.platform_data = &max9296_pdata,
	};
	static struct i2c_board_info i2c_info_ser = {
		I2C_BOARD_INFO("max9295", 0x42),
		.platform_data = &max9295_pdata,
	};

	i2c_info_ser.addr = pdata->subdev_info[0].ser_alias; //0x42, 0x44, 0x62, 0x64
	state->ser_i2c = i2c_new_client_device(adapter, &i2c_info_ser);

	i2c_info_des.addr = pdata->subdev_info[0].board_info.addr; //0x48, 0x4a, 0x68, 0x6a

	/* look for already registered max9296, use same context if found */
	mutex_lock(&serdes_lock__);
	ds5_init_global_slots_once();
	for (i = 0; i < MAX_DS5_NUM; i++) {
		struct ds5 *primary;

		mutex_lock(&ds5_inited[i].lock);
		primary = ds5_inited[i].ds5_primary;
		if (primary && primary->dser_i2c) {
			dev_info(dev, "MAX9296 found device on %d@0x%x\n",
				primary->dser_i2c->adapter->nr, primary->dser_i2c->addr);
			if (bus == primary->dser_i2c->adapter->nr
				&& primary->dser_i2c->addr == i2c_info_des.addr) {
				dev_info(dev, "MAX9296 AGGREGATION found device on 0x%x\n", i2c_info_des.addr);
				state->dser_i2c = primary->dser_i2c;
				state->aggregated = 1;
			}
		}
		mutex_unlock(&ds5_inited[i].lock);
	}
	mutex_unlock(&serdes_lock__);
	if (state->aggregated)
		suffix += 4;
	dev_info(dev, "Init SerDes %c on %d@0x%x<->%d@0x%x\n",
		suffix,
		bus, pdata->subdev_info[0].board_info.addr, //48
		bus, pdata->subdev_info[0].ser_alias); //42

	if (!state->dser_i2c)
		state->dser_i2c = i2c_new_client_device(adapter, &i2c_info_des);

	if (state->ser_i2c == NULL) {
		err = -EPROBE_DEFER;
		dev_err(dev, "missing serializer client\n");
		goto error;
	}
	if (state->ser_i2c->dev.driver == NULL) {
		err = -EPROBE_DEFER;
		dev_err(dev, "missing serializer driver\n");
		goto error;
	}
	if (state->dser_i2c == NULL) {
		err = -EPROBE_DEFER;
		dev_err(dev, "missing deserializer client\n");
		goto error;
	}
	if (state->dser_i2c->dev.driver == NULL) {
		err = -EPROBE_DEFER;
		dev_err(dev, "missing deserializer driver\n");
		goto error;
	}

	// reg

	state->g_ctx.sdev_reg = state->client->addr;
	state->g_ctx.sdev_def = 0x10;// def-addr TODO: configurable
	// Address reassignment for d4xx-a 0x10->0x12
	dev_info(dev, "Address reassignment for %s-%c 0x%x->0x%x\n",
		pdata->subdev_info[0].board_info.type, suffix,
		state->g_ctx.sdev_def, state->g_ctx.sdev_reg);
	//0x42, 0x44, 0x62, 0x64
	state->g_ctx.ser_reg = pdata->subdev_info[0].ser_alias;
	dev_info(dev,  "serializer: i2c-%d@0x%x\n",
		state->ser_i2c->adapter->nr, state->g_ctx.ser_reg);

	if (err < 0) {
		dev_err(dev, "serializer reg not found\n");
		goto error;
	}

	state->ser_dev = &state->ser_i2c->dev;
	/* Initialize serializer interface (max9295 is the only supported ser) */
	state->ser_ops = &max9295_interface;

	dev_info(dev,  "deserializer: i2c-%d@0x%x\n",
		state->dser_i2c->adapter->nr, state->dser_i2c->addr);


	state->dser_dev = &state->dser_i2c->dev;
	/* Initialize deserializer interface */
	state->dser_ops = &max9296_interface;

	/* populate g_ctx from pdata */
	state->g_ctx.dst_csi_port = GMSL_CSI_PORT_A;
	state->g_ctx.src_csi_port = GMSL_CSI_PORT_B;
	state->g_ctx.csi_mode = GMSL_CSI_1X4_MODE;
	if (state->aggregated) { // aggregation
		dev_info(dev,  "configure GMSL port B\n");
		state->g_ctx.serdes_csi_link = GMSL_SERDES_CSI_LINK_B;
	} else {
		dev_info(dev,  "configure GMSL port A\n");
		state->g_ctx.serdes_csi_link = GMSL_SERDES_CSI_LINK_A;
	}
	state->g_ctx.st_vc = 0;
	state->g_ctx.dst_vc = 0;
	state->gmsl_link = 0;

	state->g_ctx.num_csi_lanes = 2;
	state->g_ctx.s_dev = dev;

	err = ds5_setup_and_link(state);
error:
	return err;
}
#endif /* CONFIG_OF */

static int ds5_gmsl_serdes_setup(struct ds5 *state)
{
	int err = 0;
	int des_err = 0;
	int attempts;
	int retry;
	struct device *dev;

	if (!state || !state->ser_dev || !state->dser_dev || !state->client)
		return -EINVAL;

	dev = &state->client->dev;

	mutex_lock(&serdes_lock__);

	if (state->dser_primary) {
		state->dser_ops->power_off(state->dser_dev);
		/* For now no separate power on required for serializer device */
		err = state->dser_ops->power_on(state->dser_dev);
		if (err)
			goto error;
		state->ds5_dev->dser_control->powered = true;
		/* Allow deserializer to stabilize after power cycle before I2C access.
		 * With REGCACHE_NONE the first register write goes straight to I2C;
		 * if the chip is still booting after XCLR deassert the write fails.
		 */
		msleep(600);
		if (ds5_ser_is_max96717(state)) {
			/* Longer boot time for max96717 based products */
			msleep(600);
		}

		dev_dbg(dev, "Setup SERDES addressing and control pipeline\n");
		/* setup serdes addressing and control pipeline */
		err = state->dser_ops->setup_link(state->dser_dev, &state->client->dev);
		if (err) {
			ds5_probe_link_error(state, err);
			dev_err(dev, "gmsl deserializer link config failed: %d\n", err);
			goto error;
		}
		msleep(100);
	}

	attempts = (DS5_SERDES_STARTUP_TIMEOUT_MS +
		DS5_SERDES_STARTUP_RETRY_DELAY_MS - 1) /
		DS5_SERDES_STARTUP_RETRY_DELAY_MS;
	for (retry = 0; retry < attempts; retry++) {
		err = state->ser_ops->setup_control(state->ser_dev);
		if (!err)
			break;
		if (retry < attempts - 1)
			msleep(DS5_SERDES_STARTUP_RETRY_DELAY_MS);
	}
	if (err) {
		dev_err(dev,
			"%s(): serializer setup failed (err=%d) after %d ms, deferring probe\n",
			__func__, err, DS5_SERDES_STARTUP_TIMEOUT_MS);
		err = -EPROBE_DEFER;
		goto error;
	}
	state->ser_control_setup = true;

	/* Reference-counted backends acquire control once per physical camera. */
	if (state->dser_primary || !ds5_dser_is_max96712(state)) {
		des_err = state->dser_ops->setup_control(state->dser_dev, &state->client->dev);
		if (des_err) {
			dev_err(dev, "gmsl deserializer setup failed\n");
			err = des_err;
		} else {
			state->dser_control_setup = true;
		}
	}

error:
	mutex_unlock(&serdes_lock__);
	return err;
}

static int ds5_serdes_setup(struct ds5 *state)
{
	int ret = 0;
	struct i2c_client *c = state->client;

	ret = ds5_board_setup(state);
	if (ret) {
		dev_err(&c->dev, "board setup failed\n");
		return ret;
	}

	/* Peer instance of an already-initialized camera.
	 * ds5_setup_and_link() found that another instance already set up
	 * this serializer and marked us non-primary.  Skip SERDES setup
	 * (pair, register, gmsl init) — the primary already did it.
	 */
	if (!state->ser_primary) {
		dev_info(&c->dev, "peer instance, skipping SERDES setup\n");
		return 0;
	}

	/* Pair sensor to serializer dev */
	ret = state->ser_ops->sdev_pair(state->ser_dev, &state->g_ctx);
	if (ret) {
		dev_err(&c->dev, "gmsl ser pairing failed\n");
		goto serdes_setup_end;
	}
	state->ser_paired = true;

	/* Register sensor to deserializer dev */
	ret = state->dser_ops->sdev_register(state->dser_dev, &state->g_ctx);
	if (ret) {
		dev_err(&c->dev, "gmsl deserializer register failed\n");
		goto serdes_setup_end;
	}
	state->dser_registered = true;

	ret = ds5_gmsl_serdes_setup(state);
	if (ret) {
		dev_err(&c->dev, "%s gmsl serdes setup failed\n", __func__);
		goto serdes_setup_end;
	}

	ret = state->ser_ops->init_settings(state->ser_dev);
	if (ret) {
		ds5_probe_link_error(state, ret);
		dev_warn(&c->dev, "%s, failed to init %s settings: %d\n",
			__func__, state->ser_ops->name, ret);
		goto serdes_setup_end;
	}

	if (state->dser_primary) {
		ret = state->dser_ops->init_settings(state->dser_dev);
		if (ret) {
			dev_warn(&c->dev, "%s, failed to init %s settings\n",
				__func__, state->dser_ops->name);
			goto serdes_setup_end;
		}
	}

serdes_setup_end:
	if (ret)
		ds5_serdes_cleanup(state);

	return ret;
}
#endif
enum state_sid {
	DEPTH_SID = 0,
	RGB_SID,
	IR_SID,
	IMU_SID,
	MUX_SID = -1
};

static const struct v4l2_ctrl_config d500_ctrl_minz = {
	.ops = &ds5_ctrl_ops,
	.id = D500_CAMERA_CID_MINZ,
	.name = "MinZ Configuration",
	.type = V4L2_CTRL_TYPE_U8,
	.min = 0,
	.max = U8_MAX,
	.step = 1,
	.def = 0,
	.dims = { sizeof(struct d500_dpp_xu_control) },
	.elem_size = sizeof(u8),
	.flags = V4L2_CTRL_FLAG_VOLATILE |
		 V4L2_CTRL_FLAG_EXECUTE_ON_WRITE,
};

static const struct v4l2_ctrl_config d500_ctrl_decimation = {
	.ops = &ds5_ctrl_ops,
	.id = D500_CAMERA_CID_DECIMATION,
	.name = "D500 Decimation Configuration",
	.type = V4L2_CTRL_TYPE_U8,
	.min = 0,
	.max = U8_MAX,
	.step = 1,
	.def = 0,
	.dims = { sizeof(struct d500_dpp_xu_control) },
	.elem_size = sizeof(u8),
	.flags = V4L2_CTRL_FLAG_VOLATILE |
		 V4L2_CTRL_FLAG_EXECUTE_ON_WRITE,
};

static const struct v4l2_ctrl_config d500_ctrl_temporal = {
	.ops = &ds5_ctrl_ops,
	.id = D500_CAMERA_CID_TEMPORAL,
	.name = "D500 Temporal Configuration",
	.type = V4L2_CTRL_TYPE_U8,
	.min = 0,
	.max = U8_MAX,
	.step = 1,
	.def = 0,
	.dims = { sizeof(struct d500_dpp_xu_control) },
	.elem_size = sizeof(u8),
	.flags = V4L2_CTRL_FLAG_VOLATILE |
		 V4L2_CTRL_FLAG_EXECUTE_ON_WRITE,
};

/* Register one published control (docs/camera-control-descriptor.md §12.1).
 * A rejected registration is contained: v4l2_ctrl_new() sets hdl->error and
 * every later v4l2_ctrl_new*() early-returns while it is set, so the error is
 * cleared here rather than dropping every control after this one.
 */
/* The hooked arms (ds5_ctrl_hooked()) read the control's storage the way
 * the built-in configs declare it; a record of another shape is not
 * registered, so the arm is never entered on it.
 */
static bool ds5_ctrl_hooked_shape_ok(const struct ds5_desc_ctrl *c)
{
	switch (c->cid) {
	case DS5_CAMERA_CID_HW_RESET:
		return c->type == V4L2_CTRL_TYPE_BUTTON;
	case DS5_CAMERA_CID_ERB:
		return c->type == V4L2_CTRL_TYPE_U8 &&
		       c->elems == ds5_ctrl_erb.dims[0];
	case DS5_CAMERA_CID_EWB:
		return c->type == V4L2_CTRL_TYPE_U8 &&
		       c->elems == ds5_ctrl_ewb.dims[0];
	default:
		return true;
	}
}

static struct v4l2_ctrl *ds5_ctrl_new_from_desc(struct ds5 *state,
						struct v4l2_ctrl_handler *hdl,
						struct ds5_sensor *sensor,
						const struct ds5_desc_ctrl *c)
{
	struct v4l2_ctrl_config cfg = {
		.ops = &ds5_ctrl_ops,
		.id = c->cid,
		.name = c->name,
		.type = c->type,
		.min = c->min,
		.max = c->max,
		.step = c->step,
		.def = c->def,
		.flags = c->v4l2_flags,
		.menu_skip_mask = c->menu_mask,
		.qmenu = c->qmenu,
	};
	struct v4l2_ctrl *ctrl;
	int saved = hdl->error;

	if (!ds5_ctrl_hooked_shape_ok(c)) {
		dev_warn(&state->client->dev,
			 "control descriptor: %s (0x%x) published as type %u x %u, not the driver's\n",
			 c->name, c->cid, c->type, c->elems);
		return NULL;
	}
	if (c->elems > 1 || c->type >= V4L2_CTRL_COMPOUND_TYPES)
		cfg.dims[0] = c->elems;
	ctrl = v4l2_ctrl_new_custom(hdl, &cfg, sensor);
	if (!ctrl)
		dev_warn(&state->client->dev,
			 "control descriptor: %s (0x%x) not registered (%d)\n",
			 c->name, c->cid, hdl->error);
	if (hdl->error && !saved)
		hdl->error = 0;
	return ctrl;
}

/* Register this sensor's published controls; d4xx_desc.c has resolved and
 * validated every record, so this is a loop.
 */
static void ds5_ctrl_init_from_desc(struct ds5 *state,
				    struct v4l2_ctrl_handler *hdl,
				    struct ds5_sensor *sensor)
{
	unsigned int i, n = 0;

	for (i = 0; i < sensor->n_desc_ctrls; i++)
		if (ds5_ctrl_new_from_desc(state, hdl, sensor,
					   &sensor->desc_ctrls[i]))
			n++;
	dev_dbg(&state->client->dev,
		"%s(): %s: %u of %u published controls registered\n",
		__func__, ds5_get_sensor_name(state), n, sensor->n_desc_ctrls);
}

/* The control pointers the rest of the driver dereferences, found by CID:
 * HW-reset recovery re-applies ESYNC from sync_mode, d500_refresh_device_mode()
 * hides the 2C-only ones, d500_refresh_aligned_depth_default() rewrites a default.
 */
static const struct {
	u32 cid;
	size_t slot;	/* offset of the pointer in struct ds5_ctrls */
} ds5_ctrl_stored_tbl[] = {
	{ DS5_CAMERA_CID_SYNC_MODE, offsetof(struct ds5_ctrls, sync_mode) },
	{ D500_CAMERA_CID_DUAL_RGB_AE_POLICY,
	  offsetof(struct ds5_ctrls, dual_rgb_ae_policy) },
	{ D500_CAMERA_CID_PASSIVE_DEPTH,
	  offsetof(struct ds5_ctrls, passive_depth) },
	{ D500_CAMERA_CID_ALIGNED_DEPTH,
	  offsetof(struct ds5_ctrls, aligned_depth) },
	{ V4L2_CID_EXPOSURE_AUTO_PRIORITY,
	  offsetof(struct ds5_ctrls, ae_priority) },
};
#define DS5_N_STORED ARRAY_SIZE(ds5_ctrl_stored_tbl)

static struct v4l2_ctrl **ds5_ctrl_stored(struct ds5_ctrls *ctrls,
					  unsigned int i)
{
	return (struct v4l2_ctrl **)((u8 *)ctrls + ds5_ctrl_stored_tbl[i].slot);
}

static struct v4l2_subdev *ds5_role_sd(struct ds5 *state);

/* A control published on several streams has a copy per sensor; keep the role
 * sensor's, the one the video node serves, else the first one offered.
 */
static void ds5_ctrl_offer(struct ds5 *state, struct ds5_sensor *sensor,
			   struct v4l2_ctrl *found[], struct v4l2_ctrl *ctrl)
{
	unsigned int i;

	for (i = 0; ctrl && i < DS5_N_STORED; i++)
		if (ctrl->id == ds5_ctrl_stored_tbl[i].cid &&
		    (!found[i] || &sensor->sd == ds5_role_sd(state)))
			found[i] = ctrl;
}

static void ds5_ctrl_find_stored(struct ds5 *state,
				 struct v4l2_ctrl_handler *hdl,
				 struct ds5_sensor *sensor)
{
	struct v4l2_ctrl *found[DS5_N_STORED];
	unsigned int i;

	for (i = 0; i < DS5_N_STORED; i++)
		found[i] = *ds5_ctrl_stored(&state->ctrls, i);
	for (i = 0; i < DS5_N_STORED; i++)
		ds5_ctrl_offer(state, sensor, found,
			       v4l2_ctrl_find(hdl, ds5_ctrl_stored_tbl[i].cid));
	for (i = 0; i < DS5_N_STORED; i++)
		WRITE_ONCE(*ds5_ctrl_stored(&state->ctrls, i), found[i]);
}

/* The built-in control set for @sid, into @hdl; the control pointers the
 * driver keeps land in @ctrls. Probe passes the live ones, the post-reset
 * re-sync a scratch copy (ds5_ctrl_sync_to_builtin()).
 */
static void ds5_ctrl_add_builtin(struct ds5 *state, struct ds5_ctrls *ctrls,
				 struct v4l2_ctrl_handler *hdl,
				 struct ds5_sensor *sensor, int sid)
{
	const struct v4l2_ctrl_ops *ops = &ds5_ctrl_ops;
	bool is_d58x = READ_ONCE(state->ds5_dev->cached_device_type) ==
		       DS5_DEVICE_TYPE_D58X;

	if (sid == DEPTH_SID || sid == IR_SID) {
		ctrls->laser_power = v4l2_ctrl_new_custom(hdl,
							&ds5_ctrl_laser_power,
							sensor);
		if (is_d58x) {
			ctrls->manual_laser_power = v4l2_ctrl_new_custom(hdl,
					&ds5_ctrl_manual_laser_power_d58x, sensor);
		} else {
			ctrls->manual_laser_power = v4l2_ctrl_new_custom(hdl,
					&ds5_ctrl_manual_laser_power, sensor);
		}
	}

	/* Total gain */
	if (sid == DEPTH_SID || sid == IR_SID) {
		ctrls->gain = v4l2_ctrl_new_std(hdl, ops,
						V4L2_CID_ANALOGUE_GAIN,
						16, 248, 1, 16);
	} else if (sid == RGB_SID) {
		if (is_d58x)
			ctrls->gain = v4l2_ctrl_new_std(hdl, ops,
							V4L2_CID_ANALOGUE_GAIN,
							16, 248, 1, 16);
		else
			ctrls->gain = v4l2_ctrl_new_std(hdl, ops,
							V4L2_CID_ANALOGUE_GAIN,
							0, 128, 1, 64);
	}

	if ((ctrls->gain) && (sid >= DEPTH_SID && sid < IMU_SID)) {
		ctrls->gain->priv = sensor;
		ctrls->gain->flags =
				V4L2_CTRL_FLAG_VOLATILE | V4L2_CTRL_FLAG_EXECUTE_ON_WRITE;
	}
	if (sid >= DEPTH_SID && sid < IMU_SID) {

		ctrls->auto_exp = v4l2_ctrl_new_std_menu(hdl, ops,
				V4L2_CID_EXPOSURE_AUTO,
				V4L2_EXPOSURE_APERTURE_PRIORITY,
				~((1 << V4L2_EXPOSURE_MANUAL) |
						(1 << V4L2_EXPOSURE_APERTURE_PRIORITY)),
						V4L2_EXPOSURE_APERTURE_PRIORITY);

		if (ctrls->auto_exp) {
			ctrls->auto_exp->flags |=
					V4L2_CTRL_FLAG_VOLATILE | V4L2_CTRL_FLAG_EXECUTE_ON_WRITE;
			ctrls->auto_exp->priv = sensor;
		}
	}

	/* Exposure time: V4L2_CID_EXPOSURE_ABSOLUTE default unit: 100 us. */
	if (sid == DEPTH_SID || sid == IR_SID) {
		ctrls->exposure = v4l2_ctrl_new_std(hdl, ops,
					V4L2_CID_EXPOSURE_ABSOLUTE,
					1, MAX_DEPTH_EXP, 1, DEF_DEPTH_EXP);
	} else if (sid == RGB_SID) {
		ctrls->exposure = v4l2_ctrl_new_std(hdl, ops,
					V4L2_CID_EXPOSURE_ABSOLUTE,
					1, MAX_RGB_EXP, 1, DEF_RGB_EXP);
	}

	if ((ctrls->exposure) && (sid >= DEPTH_SID && sid < IMU_SID)) {
		ctrls->exposure->priv = sensor;
		ctrls->exposure->flags |=
				V4L2_CTRL_FLAG_VOLATILE | V4L2_CTRL_FLAG_EXECUTE_ON_WRITE;
		/* override default int type to u32 to match SKU & UVC */
		ctrls->exposure->type = V4L2_CTRL_TYPE_U32;
	}

	/* RGB-only ISP controls wired into the FW via DS5_RGB_CONTROL_BASE
	 * (see RSDEV-5918): saturation, sharpness, white-balance temperature,
	 * auto white-balance, power-line frequency, AE priority. The default
	 * values mirror the FW UVC table.
	 */
	if (sid == RGB_SID) {
		struct v4l2_ctrl *ctrl;

		if (is_d58x) {
			ctrl = v4l2_ctrl_new_std(hdl, ops,
					V4L2_CID_BRIGHTNESS, -64, 64, 1, 0);
			if (ctrl) {
				ctrl->priv = sensor;
				ctrl->flags |= V4L2_CTRL_FLAG_VOLATILE |
						V4L2_CTRL_FLAG_EXECUTE_ON_WRITE;
			}

			ctrl = v4l2_ctrl_new_std(hdl, ops,
					V4L2_CID_CONTRAST, 0, 100, 1, 50);
			if (ctrl) {
				ctrl->priv = sensor;
				ctrl->flags |= V4L2_CTRL_FLAG_VOLATILE |
						V4L2_CTRL_FLAG_EXECUTE_ON_WRITE;
			}

			ctrl = v4l2_ctrl_new_std(hdl, ops,
					V4L2_CID_GAMMA, 40, 260, 1, 100);
			if (ctrl) {
				ctrl->priv = sensor;
				ctrl->flags |= V4L2_CTRL_FLAG_VOLATILE |
						V4L2_CTRL_FLAG_EXECUTE_ON_WRITE;
			}
		}

		ctrl = v4l2_ctrl_new_std(hdl, ops,
				V4L2_CID_SATURATION, 0, 100, 1, 64);
		if (ctrl) {
			ctrl->priv = sensor;
			ctrl->flags |= V4L2_CTRL_FLAG_VOLATILE |
					V4L2_CTRL_FLAG_EXECUTE_ON_WRITE;
		}

		ctrl = v4l2_ctrl_new_std(hdl, ops,
				V4L2_CID_SHARPNESS, 0, 100, 1, 50);
		if (ctrl) {
			ctrl->priv = sensor;
			ctrl->flags |= V4L2_CTRL_FLAG_VOLATILE |
					V4L2_CTRL_FLAG_EXECUTE_ON_WRITE;
		}

		ctrl = v4l2_ctrl_new_std(hdl, ops,
				V4L2_CID_WHITE_BALANCE_TEMPERATURE,
				2800, 6500, 10, 4600);
		if (ctrl) {
			ctrl->priv = sensor;
			ctrl->flags |= V4L2_CTRL_FLAG_VOLATILE |
					V4L2_CTRL_FLAG_EXECUTE_ON_WRITE;
		}

		/* Hue is implemented by the D58x RGB extension window only. */
		if (ds5_is_d58x(state)) {
			ctrl = v4l2_ctrl_new_std(hdl, ops,
						 V4L2_CID_HUE,
						 -180, 180, 1, 0);
			if (ctrl) {
				ctrl->priv = sensor;
				ctrl->flags |= V4L2_CTRL_FLAG_VOLATILE |
						V4L2_CTRL_FLAG_EXECUTE_ON_WRITE;
			}
		}

		ctrl = v4l2_ctrl_new_std(hdl, ops,
				V4L2_CID_AUTO_WHITE_BALANCE, 0, 1, 1, 1);
		if (ctrl) {
			ctrl->priv = sensor;
			ctrl->flags |= V4L2_CTRL_FLAG_VOLATILE |
					V4L2_CTRL_FLAG_EXECUTE_ON_WRITE;
		}

		if (ds5_is_d58x(state))
			ctrl = v4l2_ctrl_new_std_menu(hdl, ops,
						      V4L2_CID_POWER_LINE_FREQUENCY,
						      V4L2_CID_POWER_LINE_FREQUENCY_60HZ,
						      0, V4L2_CID_POWER_LINE_FREQUENCY_60HZ);
		else
			ctrl = v4l2_ctrl_new_std_menu(hdl, ops,
						      V4L2_CID_POWER_LINE_FREQUENCY,
						      V4L2_CID_POWER_LINE_FREQUENCY_AUTO,
						      0, V4L2_CID_POWER_LINE_FREQUENCY_AUTO);
		if (ctrl) {
			ctrl->priv = sensor;
			ctrl->flags |= V4L2_CTRL_FLAG_VOLATILE |
					V4L2_CTRL_FLAG_EXECUTE_ON_WRITE;
		}

		/* AE priority is gated per-SKU in ds5_adjust_rgb_controls(),
		 * called from ds5_v4l_init() once DS5_DEVICE_TYPE is readable.
		 */
		ctrls->ae_priority = v4l2_ctrl_new_std(hdl, ops,
				V4L2_CID_EXPOSURE_AUTO_PRIORITY, 0, 1, 1, 0);
		if (ctrls->ae_priority) {
			ctrls->ae_priority->priv = sensor;
			ctrls->ae_priority->flags |= V4L2_CTRL_FLAG_VOLATILE |
					V4L2_CTRL_FLAG_EXECUTE_ON_WRITE;
		}
	}

	// Add these after v4l2_ctrl_handler_setup so they won't be set up
	if (sid >= DEPTH_SID && sid < IMU_SID) {
		/* GVD payload size differs per product line. */
		struct v4l2_ctrl_config gvd_cfg = ds5_ctrl_gvd;

		if (state->ds5_dev->cached_device_type == DS5_DEVICE_TYPE_D58X)
			gvd_cfg.dims[0] = DS5_GVD_LEN_D5XX;

		ctrls->log = v4l2_ctrl_new_custom(hdl, &ds5_ctrl_log, sensor);
		ctrls->fw_version = v4l2_ctrl_new_custom(hdl, &ds5_ctrl_fw_version, sensor);
		ctrls->gvd = v4l2_ctrl_new_custom(hdl, &gvd_cfg, sensor);
		ctrls->get_depth_calib =
				v4l2_ctrl_new_custom(hdl, &ds5_ctrl_get_depth_calib, sensor);
		ctrls->set_depth_calib =
				v4l2_ctrl_new_custom(hdl, &ds5_ctrl_set_depth_calib, sensor);
		ctrls->get_coeff_calib =
				v4l2_ctrl_new_custom(hdl, &ds5_ctrl_get_coeff_calib, sensor);
		ctrls->set_coeff_calib =
				v4l2_ctrl_new_custom(hdl, &ds5_ctrl_set_coeff_calib, sensor);
		ctrls->ae_roi_get = v4l2_ctrl_new_custom(hdl, &ds5_ctrl_ae_roi_get, sensor);
		ctrls->ae_roi_set = v4l2_ctrl_new_custom(hdl, &ds5_ctrl_ae_roi_set, sensor);
		ctrls->ae_setpoint_get =
				v4l2_ctrl_new_custom(hdl, &ds5_ctrl_ae_setpoint_get, sensor);
		ctrls->ae_setpoint_set =
				v4l2_ctrl_new_custom(hdl, &ds5_ctrl_ae_setpoint_set, sensor);
		ctrls->ae_mode =
				v4l2_ctrl_new_custom(hdl, &ds5_ctrl_ae_mode, sensor);
		ctrls->erb = v4l2_ctrl_new_custom(hdl, &ds5_ctrl_erb, sensor);
		ctrls->ewb = v4l2_ctrl_new_custom(hdl, &ds5_ctrl_ewb, sensor);
		ctrls->hwmc = v4l2_ctrl_new_custom(hdl, &ds5_ctrl_hwmc, sensor);
		v4l2_ctrl_new_custom(hdl, &ds5_ctrl_hwmc_rw, sensor);
		v4l2_ctrl_new_custom(hdl, &ds5_ctrl_hw_reset, sensor);
	}
	// DEPTH custom
	if (sid == DEPTH_SID) {
		ctrls->sync_mode = v4l2_ctrl_new_custom(hdl, &ds5_ctrl_sync_mode, sensor);
		if (is_d58x) {
			v4l2_ctrl_new_custom(hdl, &ds5_ctrl_device_mode_d58x,
					     sensor);
			ctrls->dual_rgb_ae_policy =
				v4l2_ctrl_new_custom(hdl,
						     &ds5_ctrl_dual_rgb_ae_policy_d58x,
						     sensor);
			ds5_v4l2_ctrl_set_disabled(ctrls->dual_rgb_ae_policy, true);
			v4l2_ctrl_new_custom(hdl, &ds5_ctrl_visual_preset, sensor);
			v4l2_ctrl_new_custom(hdl, &ds5_ctrl_soc_pvt_temperature,
					     sensor);
			v4l2_ctrl_new_custom(hdl, &ds5_ctrl_ohm_temperature,
					     sensor);
			v4l2_ctrl_new_custom(hdl, &ds5_ctrl_projector_temperature,
					     sensor);
			ctrls->minz = v4l2_ctrl_new_custom(hdl, &d500_ctrl_minz, sensor);
			v4l2_ctrl_new_custom(hdl, &d500_ctrl_decimation, sensor);
			v4l2_ctrl_new_custom(hdl, &d500_ctrl_temporal, sensor);
			ctrls->aligned_depth =
				v4l2_ctrl_new_custom(hdl, &d500_ctrl_aligned_depth,
						     sensor);
			ctrls->passive_depth =
				v4l2_ctrl_new_custom(hdl, &ds5_ctrl_passive_depth_d58x,
						     sensor);
			ds5_v4l2_ctrl_set_disabled(ctrls->passive_depth, true);
			v4l2_ctrl_new_custom(hdl, &d500_ctrl_od_distance, sensor);
		} else {
			v4l2_ctrl_new_custom(hdl, &ds5_ctrl_readout_shaping,
					     sensor);
		}
		v4l2_ctrl_new_custom(hdl, &ds5_ctrl_pwm, sensor);
		v4l2_ctrl_new_custom(hdl, &ds5_ctrl_error_code, sensor);
	}
	// IMU custom
	if (sid == IMU_SID) {
		ctrls->fw_version = v4l2_ctrl_new_custom(hdl, &ds5_ctrl_fw_version, sensor);
		if (is_d58x) {
			v4l2_ctrl_new_custom(hdl,
					     &ds5_ctrl_gyro_sensitivity_d58x,
					     sensor);
			v4l2_ctrl_new_custom(hdl,
					     &ds5_ctrl_accel_sensitivity_d58x,
					     sensor);
		}
	}
}

static int ds5_ctrl_init(struct ds5 *state, int sid)
{
	struct ds5_ctrls *ctrls = &state->ctrls;
	struct v4l2_ctrl_handler *hdl = &ctrls->handler;
	struct v4l2_subdev *sd = &state->mux.sd.subdev;
	int ret = -1;
	struct ds5_sensor *sensor = NULL;

	switch (sid) {
	case DEPTH_SID:
		hdl = &ctrls->handler_depth;
		sensor = &state->depth.sensor;
		break;
	case RGB_SID:
		hdl = &ctrls->handler_rgb;
		sensor = &state->rgb.sensor;
		break;
	case IR_SID:
		hdl = &ctrls->handler_y8;
		sensor = &state->ir.sensor;
		break;
	case IMU_SID:
		hdl = &ctrls->handler_imu;
		sensor = &state->imu.sensor;
		break;
	default:
		/* control for MUX */
		hdl = &ctrls->handler;
		sensor = NULL;
		break;
	}

	dev_dbg(NULL, "%s():%d sid: %d\n", __func__, __LINE__, sid);
	ret = v4l2_ctrl_handler_init(hdl, DS5_N_CONTROLS);
	if (ret < 0) {
		v4l2_err(sd, "cannot init ctrl handler (%d)\n", ret);
		return ret;
	}

	/* A camera that published its controls registers them from the wire;
	 * the built-in set below serves one that did not. The MUX has no
	 * sensor and keeps its own handler either way.
	 */
	if (sensor && sensor->desc_ctrls) {
		ds5_ctrl_init_from_desc(state, hdl, sensor);
		if (sid >= DEPTH_SID && sid < IMU_SID) {
			ctrls->hwmc = v4l2_ctrl_new_custom(hdl, &ds5_ctrl_hwmc,
							   sensor);
			v4l2_ctrl_new_custom(hdl, &ds5_ctrl_hwmc_rw, sensor);
		}
		ds5_ctrl_find_stored(state, hdl, sensor);
		goto attach;
	}

	ds5_ctrl_add_builtin(state, ctrls, hdl, sensor, sid);
	if (hdl->error) {
		v4l2_err(sd, "error creating controls (%d)\n", hdl->error);
		ret = hdl->error;
		v4l2_ctrl_handler_free(hdl);
		return ret;
	}

attach:
	switch (sid) {
	case DEPTH_SID:
		state->depth.sensor.sd.ctrl_handler = hdl;
		dev_dbg(state->depth.sensor.sd.dev,
			"%s():%d set ctrl_handler pad:%d\n",
			__func__, __LINE__, state->depth.sensor.mux_pad);
		break;
	case RGB_SID:
		state->rgb.sensor.sd.ctrl_handler = hdl;
		dev_dbg(state->rgb.sensor.sd.dev,
			"%s():%d set ctrl_handler pad:%d\n",
			__func__, __LINE__, state->rgb.sensor.mux_pad);
		break;
	case IR_SID:
		state->ir.sensor.sd.ctrl_handler = hdl;
		dev_dbg(state->ir.sensor.sd.dev,
			"%s():%d set ctrl_handler pad:%d\n",
			__func__, __LINE__, state->ir.sensor.mux_pad);
		break;
	case IMU_SID:
		state->imu.sensor.sd.ctrl_handler = hdl;
		dev_dbg(state->imu.sensor.sd.dev,
			"%s():%d set ctrl_handler pad:%d\n",
			__func__, __LINE__, state->imu.sensor.mux_pad);
		break;
	default:
		state->mux.sd.subdev.ctrl_handler = hdl;
		dev_dbg(state->mux.sd.subdev.dev,
			"%s():%d set ctrl_handler for MUX\n", __func__, __LINE__);
		break;
	}

	return 0;
}

static int ds5_sensor_init(struct i2c_client *c, struct ds5 *state,
		struct ds5_sensor *sensor, const struct v4l2_subdev_ops *ops,
		const char *name)
{
	struct v4l2_subdev *sd = &sensor->sd;
	struct media_entity *entity = &sensor->sd.entity;
	struct media_pad *pad = &sensor->pad;
	dev_t *dev_num = &state->client->dev.devt;
#ifndef CONFIG_OF
	struct d4xx_pdata *dpdata = c->dev.platform_data;
	char suffix = dpdata->suffix;
#endif
	sensor->pipe_id = PIPE_NOT_CONFIGURED;
	/* 0 is a real value: the IMU's MD word on VC 0 */
	ds5_config_cache_clear(sensor);
	v4l2_i2c_subdev_init(sd, c, ops);
	// See tegracam_v4l2.c tegracam_v4l2subdev_register()
	// Set owner to NULL so we can unload the driver module
	sd->owner = NULL;
	sd->internal_ops = &ds5_sensor_internal_ops;
	sd->grp_id = *dev_num;
	v4l2_set_subdevdata(sd, state);
#ifndef CONFIG_OF
	/*
	 * TODO: suffix for 2 D457 connected to 1 Deser
	 */
	if (state->aggregated & 1)
		suffix += 4;
	snprintf(sd->name, sizeof(sd->name), "D4XX %s %c", name, suffix);
#else
	snprintf(sd->name, sizeof(sd->name), "D4XX %s %d-%04x",
		 name, i2c_adapter_id(c->adapter), c->addr);
#endif

	sd->flags |= V4L2_SUBDEV_FL_HAS_DEVNODE;

	pad->flags = MEDIA_PAD_FL_SOURCE;
	entity->obj_type = MEDIA_ENTITY_TYPE_V4L2_SUBDEV;
	entity->function = MEDIA_ENT_F_CAM_SENSOR;
	return media_entity_pads_init(entity, 1, pad);
}

static int ds5_sensor_register(struct ds5 *state, struct ds5_sensor *sensor)
{
	struct v4l2_subdev *sd = &sensor->sd;
	struct media_entity *entity = &sensor->sd.entity;
	int ret = -1;

	// FIXME: is async needed?
	ret = v4l2_device_register_subdev(state->mux.sd.subdev.v4l2_dev, sd);
	if (ret < 0) {
		dev_err(sd->dev, "%s(): %d: %d\n", __func__, __LINE__, ret);
		return ret;
	}

	ret = media_create_pad_link(entity, 0,
			&state->mux.sd.subdev.entity, sensor->mux_pad,
			MEDIA_LNK_FL_IMMUTABLE | MEDIA_LNK_FL_ENABLED);
	if (ret < 0) {
		dev_err(sd->dev, "%s(): %d: %d\n", __func__, __LINE__, ret);
		goto e_sd;
	}

	dev_dbg(sd->dev, "%s(): 0 -> %d\n", __func__, sensor->mux_pad);

	return 0;

e_sd:
	v4l2_device_unregister_subdev(sd);

	return ret;
}

static void ds5_sensor_remove(struct ds5_sensor *sensor)
{
	v4l2_device_unregister_subdev(&sensor->sd);

	media_entity_cleanup(&sensor->sd.entity);
}

static int ds5_depth_init(struct i2c_client *c, struct ds5 *state)
{
	/* Which mux pad we're connecting to */
	state->depth.sensor.mux_pad = DS5_MUX_PAD_DEPTH;
	return ds5_sensor_init(c, state, &state->depth.sensor,
		       &ds5_subdev_ops, "depth");
}

static int ds5_ir_init(struct i2c_client *c, struct ds5 *state)
{
	state->ir.sensor.mux_pad = DS5_MUX_PAD_IR;
	return ds5_sensor_init(c, state, &state->ir.sensor,
		       &ds5_subdev_ops, "ir");
}

static int ds5_rgb_init(struct i2c_client *c, struct ds5 *state)
{
	state->rgb.sensor.mux_pad = DS5_MUX_PAD_RGB;
	return ds5_sensor_init(c, state, &state->rgb.sensor,
		       &ds5_subdev_ops, "rgb");
}

static int ds5_imu_init(struct i2c_client *c, struct ds5 *state)
{
	state->imu.sensor.mux_pad = DS5_MUX_PAD_IMU;
	return ds5_sensor_init(c, state, &state->imu.sensor,
		       &ds5_subdev_ops, "imu");
}

/* The sensor a node streams from, per its DT cam-type; NULL without one. */
static struct v4l2_subdev *ds5_role_sd(struct ds5 *state)
{
	struct ds5_sensor *sensor = ds5_role_sensor(state, state->role);

	return sensor ? &sensor->sd : NULL;
}

/* The stream a pad op names; kernels before the streams API have only stream 0. */
#ifdef CONFIG_VIDEO_D4XX_STREAMS
#define ds5_arg_stream(arg)	((arg)->stream)
#else
#define ds5_arg_stream(arg)	0
#endif

/*
 * The sensor a mux pad and stream stand for. A node pinned to one stream
 * answers for it on every pad. One serving every stream answers by pad: a
 * sink pad is its sensor's, and the source pad carries the sensors' streams
 * in pad order.
 */
static struct ds5_sensor *ds5_mux_sensor(struct ds5 *state, u32 pad, u32 stream)
{
	if (state->role != DS5_ROLE_ANY)
		return ds5_role_sensor(state, state->role);

#ifdef CONFIG_VIDEO_D4XX_STREAMS
	if (pad == DS5_MUX_PAD_EXTERNAL)
		return stream < DS5_MAX_STREAMS ?
		       ds5_role_sensor(state, DS5_MUX_PAD_DEPTH + stream) : NULL;

	return stream ? NULL : ds5_role_sensor(state, pad);
#else
	return NULL;
#endif
}

#ifdef CONFIG_VIDEO_D4XX_STREAMS
/* Whether a pad and stream of a node serving every stream are the embedded
 * metadata of one of its sensors: stream 1 of its sink pad, routed to a
 * source-pad stream above the sensors' own.
 */
static bool ds5_mux_is_metadata(struct ds5 *state, u32 pad, u32 stream)
{
	if (state->role != DS5_ROLE_ANY)
		return false;

	if (pad != DS5_MUX_PAD_EXTERNAL)
		return stream == 1 && pad < DS5_MUX_PAD_COUNT &&
		       ds5_metadata(state, pad);

	return stream >= DS5_MAX_STREAMS && stream < 2 * DS5_MAX_STREAMS &&
	       ds5_metadata(state, DS5_MUX_PAD_DEPTH + stream - DS5_MAX_STREAMS);
}
#endif

/* A pinned node has always answered with its role's pad, whichever was asked. */
static u32 ds5_mux_reply_pad(struct ds5 *state, u32 pad)
{
	return state->role != DS5_ROLE_ANY ? state->role : pad;
}

/* Every pad lists the node's own sensor; a mux without a role has none. */
static int ds5_mux_enum_mbus_code(struct v4l2_subdev *sd,
#if LINUX_VERSION_CODE < KERNEL_VERSION(5, 15, 10)
				     struct v4l2_subdev_pad_config *cfg,
#else
				     struct v4l2_subdev_state *v4l2_state,
#endif
				  struct v4l2_subdev_mbus_code_enum *mce)
{
	struct ds5 *state = container_of(sd, struct ds5, mux.sd.subdev);
	struct v4l2_subdev_mbus_code_enum tmp = *mce;
	struct ds5_sensor *sensor = ds5_mux_sensor(state, mce->pad,
						   ds5_arg_stream(mce));
	int ret;

	dev_dbg(&state->client->dev, "%s(): %s \n", __func__, sd->name);
	if (!sensor)
		return -EINVAL;

	tmp.pad = 0;
	/* Locks internally */
#if LINUX_VERSION_CODE < KERNEL_VERSION(5, 15, 10)
	ret = ds5_sensor_enum_mbus_code(&sensor->sd, cfg, &tmp);
#else
	ret = ds5_sensor_enum_mbus_code(&sensor->sd, v4l2_state, &tmp);
#endif
	if (!ret)
		mce->code = tmp.code;

	return ret;
}

/* No locking needed */
static int ds5_mux_enum_frame_size(struct v4l2_subdev *sd,
#if LINUX_VERSION_CODE < KERNEL_VERSION(5, 15, 10)
				     struct v4l2_subdev_pad_config *cfg,
#else
				     struct v4l2_subdev_state *v4l2_state,
#endif
				   struct v4l2_subdev_frame_size_enum *fse)
{
	struct ds5 *state = container_of(sd, struct ds5, mux.sd.subdev);
	struct v4l2_subdev_frame_size_enum tmp = *fse;
	struct ds5_sensor *sensor = ds5_mux_sensor(state, fse->pad,
						   ds5_arg_stream(fse));
	u32 pad = ds5_mux_reply_pad(state, fse->pad);
	int ret;

	if (!sensor)
		return -EINVAL;

	tmp.pad = 0;

	/* Locks internally */
	ret = ds5_sensor_enum_frame_size(&sensor->sd, NULL, &tmp);
	if (!ret) {
		*fse = tmp;
		fse->pad = pad;
	}

	return ret;
}

/* No locking needed */
static int ds5_mux_enum_frame_interval(struct v4l2_subdev *sd,
#if LINUX_VERSION_CODE < KERNEL_VERSION(5, 15, 10)
				     struct v4l2_subdev_pad_config *cfg,
#else
				     struct v4l2_subdev_state *v4l2_state,
#endif
				     struct v4l2_subdev_frame_interval_enum *fie)
{
	struct ds5 *state = container_of(sd, struct ds5, mux.sd.subdev);
	struct v4l2_subdev_frame_interval_enum tmp = *fie;
	struct ds5_sensor *sensor = ds5_mux_sensor(state, fie->pad,
						   ds5_arg_stream(fie));
	u32 pad = ds5_mux_reply_pad(state, fie->pad);
	int ret;

	tmp.pad = 0;

	dev_dbg(state->depth.sensor.sd.dev,
			"%s(): pad %d code %x width %d height %d\n",
			__func__, fie->pad, tmp.code, tmp.width, tmp.height);

	if (!sensor)
		return -EINVAL;

	/* Locks internally */
	ret = ds5_sensor_enum_frame_interval(&sensor->sd, NULL, &tmp);
	if (!ret) {
		*fie = tmp;
		fie->pad = pad;
	}

	return ret;
}

/* No locking needed */
static int ds5_mux_get_fmt(struct v4l2_subdev *sd,
#if LINUX_VERSION_CODE < KERNEL_VERSION(5, 15, 10)
		struct v4l2_subdev_pad_config *cfg,
#else
		struct v4l2_subdev_state *v4l2_state,
#endif
		struct v4l2_subdev_format *fmt)
{
	struct ds5 *state = container_of(sd, struct ds5, mux.sd.subdev);
	struct v4l2_subdev_format tmp;
	struct ds5_sensor *sensor;
	u32 pad;
	int ret = 0;

	if (!state) return -EINVAL;
	if (!fmt) return -EINVAL;

	sensor = ds5_mux_sensor(state, fmt->pad, ds5_arg_stream(fmt));
	pad = ds5_mux_reply_pad(state, fmt->pad);
	tmp = *fmt;

	dev_dbg(sd->dev, "%s(): %u %s %p\n", __func__, pad, ds5_get_sensor_name(state), state->mux.last_set);

#ifdef CONFIG_VIDEO_D4XX_STREAMS
	if (ds5_mux_is_metadata(state, fmt->pad, fmt->stream)) {
		memset(&fmt->format, 0, sizeof(fmt->format));
		fmt->format.code = MEDIA_BUS_FMT_METADATA_FIXED;
		fmt->format.width = DS5_METADATA_BUFSIZE;
		fmt->format.height = 1;
		fmt->format.field = V4L2_FIELD_NONE;
		return 0;
	}
#endif

	if (!sensor)
		return -EINVAL;

#ifdef CONFIG_VIDEO_D4XX_STREAMS
	/* The sensor has one pad and keeps no try format of its own, and the
	 * mux state holds routes, not formats: every read is the active one.
	 */
	if (state->role == DS5_ROLE_ANY) {
		tmp.pad = 0;
		tmp.which = V4L2_SUBDEV_FORMAT_ACTIVE;
		v4l2_state = NULL;
	}
#endif

	dev_dbg(sd->dev, "%s(): fmt->pad:%d, sensor->mux_pad:%u size:%d-%d, code:0x%x field:%d, color:%d\n",
		__func__, fmt->pad, pad,
		fmt->format.width, fmt->format.height, fmt->format.code,
		fmt->format.field, fmt->format.colorspace);
	/* Locks internally */
#if LINUX_VERSION_CODE < KERNEL_VERSION(5, 15, 10)
	ret = ds5_sensor_get_fmt(&sensor->sd, cfg, &tmp);
#else
	ret = ds5_sensor_get_fmt(&sensor->sd, v4l2_state, &tmp);
#endif
	if (!ret) {
		tmp.which = fmt->which;
		*fmt = tmp;
		fmt->pad = pad;
	}

	return ret;
}

/* No locking needed */
static int ds5_mux_set_fmt(struct v4l2_subdev *sd,
#if LINUX_VERSION_CODE < KERNEL_VERSION(5, 15, 10)
		struct v4l2_subdev_pad_config *cfg,
#else
		struct v4l2_subdev_state *v4l2_state,
#endif
		struct v4l2_subdev_format *fmt)
{
	struct ds5 *state = container_of(sd, struct ds5, mux.sd.subdev);
	struct v4l2_subdev_format tmp;
	struct ds5_sensor *sensor;
	u32 pad;
	int ret = 0;

	if (!state) return -EINVAL;
	if (!fmt) return -EINVAL;

	sensor = ds5_mux_sensor(state, fmt->pad, ds5_arg_stream(fmt));
	pad = ds5_mux_reply_pad(state, fmt->pad);
	tmp = *fmt;

	dev_dbg(sd->dev, "%s(): pad: %x %x: %ux%u\n",
			__func__, pad, fmt->format.code,
			fmt->format.width, fmt->format.height);

#ifdef CONFIG_VIDEO_D4XX_STREAMS
	/* A stream's format is set where it enters, on its sensor's sink pad;
	 * the source pad, a metadata stream and a try request only report
	 * what is set.
	 */
	if (state->role == DS5_ROLE_ANY &&
	    (!sensor || fmt->pad == DS5_MUX_PAD_EXTERNAL ||
	     fmt->which == V4L2_SUBDEV_FORMAT_TRY))
		return ds5_mux_get_fmt(sd, v4l2_state, fmt);
#endif

	if (!sensor)
		return -EINVAL;

#ifdef CONFIG_VIDEO_D4XX_STREAMS
	/* The format lives in the sensor; the mux state holds routes only */
	if (state->role == DS5_ROLE_ANY)
		v4l2_state = NULL;
#endif

	tmp.pad = 0;

	/* Locks internally */
#if LINUX_VERSION_CODE < KERNEL_VERSION(5, 15, 10)
	ret = ds5_sensor_set_fmt(&sensor->sd, cfg, &tmp);
#else
	ret = ds5_sensor_set_fmt(&sensor->sd, v4l2_state, &tmp);
#endif
	if (!ret) {
		*fmt = tmp;
		fmt->pad = pad;
	}
	return ret;
}

/* Video ops */
static int ds5_mux_g_frame_interval(struct v4l2_subdev *sd,
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 8, 0)
		struct v4l2_subdev_state *state,
#endif
		struct v4l2_subdev_frame_interval *fi)
{
	struct ds5 *ds5_state = container_of(sd, struct ds5, mux.sd.subdev);
	struct ds5_sensor *sensor = NULL;

	if (NULL == sd || NULL == fi)
		return -EINVAL;

	sensor = ds5_state->mux.last_set;
#ifdef CONFIG_VIDEO_D4XX_STREAMS
	if (ds5_state->role == DS5_ROLE_ANY)
		sensor = ds5_mux_sensor(ds5_state, fi->pad, fi->stream);
	if (!sensor)
		return -EINVAL;
#endif

	fi->interval.numerator = 1;
	fi->interval.denominator = sensor->config.framerate;

	dev_dbg(sd->dev, "%s(): %s %u\n", __func__, sd->name,
			fi->interval.denominator);

	return 0;
}

static u16 __ds5_probe_framerate(const struct ds5_resolution *res, u16 target)
{
	int i;
	u16 framerate;

	for (i = 0; i < res->n_framerates; i++) {
		framerate = res->framerates[i];
		if (target <= framerate)
			return framerate;
	}

	return res->framerates[res->n_framerates - 1];
}

static int ds5_mux_s_frame_interval(struct v4l2_subdev *sd,
#if LINUX_VERSION_CODE < KERNEL_VERSION(5, 10, 0) || LINUX_VERSION_CODE >= KERNEL_VERSION(6, 8, 0)
		struct v4l2_subdev_state *state,
#endif
		struct v4l2_subdev_frame_interval *fi)
{
	struct ds5 *ds5_state = container_of(sd, struct ds5, mux.sd.subdev);
	struct ds5_sensor *sensor = NULL;
	u16 framerate = 1;

	if (NULL == sd || NULL == fi || fi->interval.numerator == 0)
		return -EINVAL;

	sensor = ds5_state->mux.last_set;
#ifdef CONFIG_VIDEO_D4XX_STREAMS
	if (ds5_state->role == DS5_ROLE_ANY)
		sensor = ds5_mux_sensor(ds5_state, fi->pad, fi->stream);
	if (!sensor)
		return -EINVAL;
#endif

	framerate = fi->interval.denominator / fi->interval.numerator;
	framerate = __ds5_probe_framerate(sensor->config.resolution, framerate);
	sensor->config.framerate = framerate;
	fi->interval.numerator = 1;
	fi->interval.denominator = framerate;

	dev_dbg(sd->dev, "%s(): %s %u\n", __func__, sd->name, framerate);

	return 0;
}

#ifdef CONFIG_VIDEO_D4XX_SERDES
/* RSDSO-21786: fire the link flush at most once per cold bring-up. The flag is
 * consumed under ds5_dev->lock; the flush itself runs outside it. */
static void ds5_flush_idle_link(struct ds5 *state)
{
	bool flush;

	if (!state->dser_ops->reset_oneshot_link)
		return;

	mutex_lock(&state->ds5_dev->lock);
	flush = state->ds5_dev->link_flush_pending;
	state->ds5_dev->link_flush_pending = false;
	mutex_unlock(&state->ds5_dev->lock);

	if (flush)
		ds5_reset_oneshot_link(state);
}
#endif

/*
 * A pipe release marks serializer stream-stop pending when supported, even if
 * the release fails. The optional Y8/RGB888 one-shot reset drops the camera's
 * link (every link without a per-link reset), so it must not be requested
 * when FW may still be active.
 */
static int ds5_release_dser_pipe(struct ds5 *state, struct ds5_sensor *sensor,
				 bool reset_oneshot)
{
	int ret = 0;
#ifdef CONFIG_VIDEO_D4XX_SERDES
	mutex_lock(&serdes_lock__);
	if (sensor->pipe_id >= 0) {
		sensor->ser_stop_pending = state->ser_ops->stream_stop != NULL;
		ret = state->dser_ops->release_pipe(state->dser_dev, sensor->pipe_id);
		if (ret < 0) {
			/* A partial release can disable the pipe; rebuild it on retry. */
			sensor->pipe_data_type1 = 0;
			sensor->pipe_data_type2 = 0;
			sensor->pipe_vc_id = 0xFFFF;
			dev_warn(&state->client->dev, "release pipe %d failed: %d\n",
				 sensor->pipe_id, ret);
		} else {
			sensor->pipe_id = PIPE_NOT_CONFIGURED;
			sensor->pipe_held = false;
		}
	}
	if (reset_oneshot && ds5_role(state, sensor) == DS5_MUX_PAD_IR &&
	    state->ir.sensor.config.format->data_type == GMSL_CSI_DT_RGB_888 &&
	    !ds5_reset_oneshot_link(state))
		state->dser_ops->reset_oneshot(state->dser_dev);
	mutex_unlock(&serdes_lock__);
#else
	(void)state;
	(void)sensor;
	(void)reset_oneshot;
#endif
	return ret;
}

/* Drop the pipe of a stream the camera may still be sending. A MAX9296 pipe's
 * number is the VC the camera sends on, so no other stream may take that pipe
 * until the camera is idle (next start) or rebooted (ds5_free_held_pipes()). */
static int ds5_drop_active_pipe(struct ds5 *state, struct ds5_sensor *sensor)
{
#ifdef CONFIG_VIDEO_D4XX_SERDES
	if (ds5_dser_is_max9296(state)) {
		mutex_lock(&serdes_lock__);
		sensor->pipe_held = sensor->pipe_id >= 0;
		mutex_unlock(&serdes_lock__);
		dev_warn(&state->client->dev,
			 "stop not confirmed, pipe %d stays reserved until the next start or camera reset\n",
			 sensor->pipe_id);
		return 0;
	}
#endif
	return ds5_release_dser_pipe(state, sensor, false);
}

/* Release host SerDes resources and retry any pending serializer stop. */
static int ds5_stop_serdes(struct ds5 *state, struct ds5_sensor *sensor, u16 vc_id,
			   bool reset_oneshot)
{
	int ret = 0;
#ifdef CONFIG_VIDEO_D4XX_SERDES
	int err;

	if (sensor->pipe_id < 0 && !sensor->ser_stop_pending && !reset_oneshot)
		return 0;
	/* The camera reports idle before its last frame is out, and the other
	 * camera may remap a freed MAX9296 pipe at once: let the frame out first. */
	if (ds5_dser_is_max9296(state))
		msleep_range(100);
	ret = ds5_release_dser_pipe(state, sensor, reset_oneshot);

	if (sensor->ser_stop_pending) {
		int ser_vc_id = state->dser_ops->get_ser_vc_id ?
			state->dser_ops->get_ser_vc_id(state->dser_dev,
						    state->gmsl_link, vc_id) :
			(int)vc_id;

		if (ser_vc_id < 0) {
			err = ser_vc_id;
		} else {
			/* The serializer is reached over the link (RSDSO-21053). */
			ds5_dfu_read_lock(&ds5_io_sem);
			err = state->ser_ops->stream_stop(state->ser_dev, ser_vc_id);
			ds5_dfu_read_unlock(&ds5_io_sem);
		}
		if (err < 0)
			dev_warn(&state->client->dev, "serializer stream %u stop failed: %d\n",
				 vc_id, err);
		else
			sensor->ser_stop_pending = false;
		if (!ret)
			ret = err;
	}
	if (!ds5_dser_is_max9296(state))
		msleep_range(100);
#endif
	return ret;
}

/* Start or stop @sensor's stream; the caller picks which one. */
static int ds5_stream_set(struct ds5 *state, struct ds5_sensor *sensor, int on)
{
	enum ds5_mux_pad role = ds5_role(state, sensor);
	u16 streaming, status;
	int ret = 0;
	unsigned int i = 0, ds5_config_retries = MAX_DS5_CONFIG_RETRIES;
	unsigned long timeout, ts;
	int restore_val = 0;
	u16 stream_cmd;
	u16 config_status_base, stream_status_base, stream_id, vc_id;
	u16 expected_streaming_state;
	bool ds5_config_done = !on; /* for stop, skip config */
	bool ser_pipe_setup_attempted = false;
	bool reset_invalidated = false;
	bool fw_stop_pending;
	bool *streaming_flag = NULL;
	int cur_ds5 = atomic_read(ds5_get_reset_gen(state));

	/* Lazy invalidation after HW or deserializer reset.
	 * Detect gen-counter bumps, clear stale streaming/config/pipe
	 * state, then update refs.  Must run before the duplicate-call
	 * guard so a reset-killed stream is not mistaken for "already off".
	 */
	if (state->reset_ref_ds5 != cur_ds5) {
		ds5_invalidate_stale(state, sensor);
		reset_invalidated = true;
		state->reset_ref_ds5 = cur_ds5;
	}

	if (role == DS5_MUX_PAD_DEPTH) {
		config_status_base = DS5_DEPTH_CONFIG_STATUS;
		stream_status_base = DS5_DEPTH_STREAM_STATUS;
		stream_id = DS5_STREAM_DEPTH;
		vc_id = 0;
		streaming_flag = &state->ds5_dev->depth_streaming;
	} else if (role == DS5_MUX_PAD_RGB) {
		config_status_base = DS5_RGB_CONFIG_STATUS;
		stream_status_base = DS5_RGB_STREAM_STATUS;
		stream_id = DS5_STREAM_RGB;
		vc_id = 1;
		streaming_flag = &state->ds5_dev->rgb_streaming;
	} else if (role == DS5_MUX_PAD_IR) {
		config_status_base = DS5_IR_CONFIG_STATUS;
		stream_status_base = DS5_IR_STREAM_STATUS;
		stream_id = DS5_STREAM_IR;
		vc_id = 2;
		streaming_flag = &state->ds5_dev->ir_streaming;
	} else if (role == DS5_MUX_PAD_IMU) {
		config_status_base = DS5_IMU_CONFIG_STATUS;
		stream_status_base = DS5_IMU_STREAM_STATUS;
		stream_id = DS5_STREAM_IMU;
		vc_id = 3;
		streaming_flag = &state->ds5_dev->imu_streaming;
	} else {
		return -EINVAL;
	}
	/* Only a DFU-blocked or timed-out stop leaves host capture off but
	 * firmware active. Reset invalidation keeps its original recovery
	 * behaviour below, except for a pipe still held: that reset failed.
	 */
	fw_stop_pending = !sensor->streaming &&
			  ((!reset_invalidated && *streaming_flag) || sensor->pipe_held);

#ifdef CONFIG_VIDEO_D4XX_SERDES
	vc_id = ds5_output_vc_id(state, role);
#endif
	/* A duplicate stop does not confirm FW idle; do not reset the link. */
	if (sensor->streaming == on && !fw_stop_pending)
		return on ? 0 : ds5_stop_serdes(state, sensor, vc_id, false);

	if (on && fw_stop_pending) {
		/* Finish the blocked stop before configuring or flushing the link. */
		ret = ds5_write(state, DS5_START_STOP_STREAM, DS5_STREAM_STOP | stream_id);
		if (ret < 0)
			return ret;
		streaming = DS5_STREAM_STREAMING;
		for (timeout = jiffies + msecs_to_jiffies(DS5_START_MAX_TIME);
		     time_before(jiffies, timeout); msleep_range(DS5_START_POLL_TIME)) {
			ret = ds5_read(state, stream_status_base, &streaming);
			if (ret < 0 || streaming == DS5_STREAM_IDLE)
				break;
		}
		if (ret < 0 || streaming != DS5_STREAM_IDLE)
			return ret < 0 ? ret : -ETIMEDOUT;
		/* The camera is idle now; complete the deferred SerDes cleanup. */
		ret = ds5_stop_serdes(state, sensor, vc_id, true);
		if (ret < 0)
			return ret;
		mutex_lock(&state->ds5_dev->lock);
		*streaming_flag = false;
		mutex_unlock(&state->ds5_dev->lock);
	}

	if (on && sensor->ser_stop_pending) {
		ret = ds5_stop_serdes(state, sensor, vc_id, false);
		if (ret < 0)
			return ret;
	}

	dev_dbg(&state->client->dev, "s_stream for stream %s, vc:%d, SENSOR=%s on = %d\n",
			sensor->sd.name, vc_id, ds5_get_sensor_name(state), on);

	if (on) {
		stream_cmd = (DS5_STREAM_START | stream_id);
		expected_streaming_state = DS5_STREAM_STREAMING;
		status = 0;
	} else {
		stream_cmd = (DS5_STREAM_STOP | stream_id);
		expected_streaming_state = DS5_STREAM_IDLE;
		status = DS5_STATUS_STREAMING;
	}

	/* Verify stream is in the expected state before issuing command */
	ts = jiffies;
	for (timeout = ts + msecs_to_jiffies(DS5_START_MAX_TIME), i = 0;
			time_before(jiffies, timeout); i++, msleep_range(i*DS5_START_POLL_TIME))
	{
		ret = ds5_read(state, config_status_base, &status);
		if ((ret >= 0) && (on == !(status & DS5_STATUS_STREAMING))) {
			break;
		}
	}
	if (on == !(status & DS5_STATUS_STREAMING))
	{
		dev_dbg(&state->client->dev,
			"stream %d in expected state, toggling to %d (status: 0x%04x) %dms\n",
			stream_id, on, status, jiffies_to_msecs(jiffies - ts));
	} else {
		/* If state was invalidated by reset-generation bump and FW still
		 * reports this stream as active, force a stop to guarantee next
		 * start goes through full reconfiguration.
		 */
		if (on && reset_invalidated && (status & DS5_STATUS_STREAMING)) {
			dev_warn(&state->client->dev,
				"stream %d reports streaming after reset invalidation (status: 0x%04x), forcing stop and reconfigure\n",
				stream_id, status);

			ret = ds5_write(state, DS5_START_STOP_STREAM,
					DS5_STREAM_STOP | stream_id);
			if (ret < 0)
				dev_warn(&state->client->dev,
					"stream %d forced stop write failed (%d), continuing with reconfigure\n",
					stream_id, ret);

			mutex_lock(&state->ds5_dev->lock);
			*streaming_flag = false;
			mutex_unlock(&state->ds5_dev->lock);
			sensor->streaming = false;
		} else {
			/* After HW reset the FW reboots and all streams return to
			 * idle.  If VI error recovery tries to stop a stream that
			 * is already stopped (or start one already started), treat
			 * it as a no-op so the upper layer can proceed with
			 * restart instead of getting stuck in an EBUSY loop.
			 */
			dev_warn(&state->client->dev,
				"stream %d in %d state already (status: 0x%04x) %dms, treating as no-op\n",
				stream_id, on, status, jiffies_to_msecs(jiffies - ts));
			mutex_lock(&state->ds5_dev->lock);
#ifdef CONFIG_VIDEO_D4XX_SERDES
			/* FW reports this stream live without passing the consume
			 * point; drop the arm so it cannot flush a live link. */
			if (on)
				state->ds5_dev->link_flush_pending = false;
#endif
			*streaming_flag = on;
			mutex_unlock(&state->ds5_dev->lock);
			sensor->streaming = on;
#ifdef CONFIG_VIDEO_D4XX_SERDES
			if (on && state->dser_ops->retrigger_datapath)
				state->dser_ops->retrigger_datapath(state->dser_dev);
#endif
			return on ? 0 : ds5_stop_serdes(state, sensor, vc_id, true);
		}
	}

	restore_val = sensor->streaming;
	mutex_lock(&state->ds5_dev->lock);
#ifdef CONFIG_VIDEO_D4XX_SERDES
	/* Test before setting our own flag: all four down means the link is idle,
	 * so the flush cannot truncate a sibling's in-flight frames. */
	if (on && !(state->ds5_dev->depth_streaming ||
		    state->ds5_dev->rgb_streaming ||
		    state->ds5_dev->ir_streaming ||
		    state->ds5_dev->imu_streaming))
		state->ds5_dev->link_flush_pending = true;
#endif
	*streaming_flag = on;
	mutex_unlock(&state->ds5_dev->lock);
	sensor->streaming = on;

	/*
	 * Execute command, poll state (retry if necessary) and poll completion.
	 * For start, also confirm config status is valid and not rejected by FW, otherwise retry.
	 */
	ts = jiffies;
	streaming = ~expected_streaming_state; /* force initial toggle */
	for (timeout = ts + msecs_to_jiffies(DS5_START_MAX_TIME), i = 0;
			time_before(jiffies, timeout); i++, msleep_range(i*DS5_START_POLL_TIME))
	{
		if (!ds5_config_done) {
			ret = ds5_configure(state, role, &ser_pipe_setup_attempted);
			if (ret < 0) {
				if (ret == -ENOSR) {
					/* No recovery can help if no resources are available */
					goto restore_streaming;
				}
				dev_warn(&state->client->dev, "stream %d config failed, retry %d, %dms\n",
					stream_id, i, jiffies_to_msecs(jiffies - ts));
				continue;
			}
			ds5_config_done = true;
#ifdef CONFIG_VIDEO_D4XX_SERDES
			ds5_flush_idle_link(state);
#endif
		}

		if (streaming != expected_streaming_state) {
			ret = ds5_write(state, DS5_START_STOP_STREAM, stream_cmd);
			if (ret < 0) {
				dev_warn(&state->client->dev, "stream %d cmd 0x%x write failed, retry %d, %dms\n",
					stream_id, stream_cmd, i, jiffies_to_msecs(jiffies - ts));
			}
		}

		ret = ds5_read(state, stream_status_base, &streaming);
		if (ret < 0) {
			dev_warn(&state->client->dev,
				"stream %d status i2c read failed (%d), retry %u, %dms\n",
				stream_id, ret, i, jiffies_to_msecs(jiffies - ts));
		}

		if (streaming != expected_streaming_state) {
			dev_warn(&state->client->dev, "stream %d status not as expected (%d != %d), retry %d, %dms\n",
				stream_id, streaming, expected_streaming_state, i, jiffies_to_msecs(jiffies - ts));
			continue;
		}

		ret = ds5_read(state, config_status_base, &status);
		if (ret < 0) {
			dev_warn(&state->client->dev,
				"stream %d config status i2c read failed (%d), retry %u, %dms\n",
				stream_id, ret, i, jiffies_to_msecs(jiffies - ts));
			continue;
		}

		if (on && (status & (DS5_STATUS_INVALID_DT |
								DS5_STATUS_INVALID_RES |
								DS5_STATUS_INVALID_FPS)))
		{
			dev_warn(&state->client->dev,
				"stream %d config rejected, status 0x%04x, retry %u, %dms\n",
				stream_id, status, i, jiffies_to_msecs(jiffies - ts));
			if (ds5_config_retries > 0) {
				ds5_config_retries--;
				ds5_config_done = false;
				ds5_config_cache_clear(sensor);
			} else {
				dev_warn(&state->client->dev,
					"stream %d config failed after %d retries, aborting, %dms\n",
					stream_id, i, jiffies_to_msecs(jiffies - ts));
				break;
			}
			continue;
		}

		if (!on == !(status & DS5_STATUS_STREAMING))
		{
			dev_info(&state->client->dev,
				"stream %d toggle ok to %d in %dms, retries %d\n",
				stream_id, on, jiffies_to_msecs(jiffies - ts), i);
			break;
		}
	}

	if (on == !(status & DS5_STATUS_STREAMING))
	{
		dev_warn(&state->client->dev,
			"stream %d toggle to %d timeout in %dms, retries %d\n",
			stream_id, on, jiffies_to_msecs(jiffies - ts), i);

		/* A timed-out STREAMOFF is left pending and finished before restart;
		 * only a timed-out STREAMON is toggled back.
		 */
		if (on && streaming == expected_streaming_state)
			ds5_write(state, DS5_START_STOP_STREAM, DS5_STREAM_STOP | stream_id);
		ret = -EAGAIN;
restore_streaming:
#ifdef CONFIG_VIDEO_D4XX_SERDES
		if (on) {
			/*
			 * ds5_stop_serdes() handles a retained pipe. A previous setup
			 * attempt still needs cleanup if allocation lost the pipe ID.
			 */
			if (ser_pipe_setup_attempted && sensor->pipe_id < 0 &&
			    state->ser_ops->stream_stop)
				sensor->ser_stop_pending = true;
			ds5_stop_serdes(state, sensor, vc_id, false);
		}
#endif
		/* STREAMOFF ends host capture; the FW flag records the pending stop. */
		mutex_lock(&state->ds5_dev->lock);
		*streaming_flag = on ? restore_val : true;
		mutex_unlock(&state->ds5_dev->lock);
		sensor->streaming = on ? restore_val : false;
	}
	if (!on) {
		/* Serializer re-arm waits while the FW stop is still pending. */
		int cleanup_ret = *streaming_flag ?
				  ds5_drop_active_pipe(state, sensor) :
				  ds5_stop_serdes(state, sensor, vc_id, true);

		if (!ret)
			ret = cleanup_ret;
	}

#ifdef CONFIG_VIDEO_D4XX_SERDES
	if (on && ret >= 0 && state->dser_ops->retrigger_datapath)
		state->dser_ops->retrigger_datapath(state->dser_dev);
#endif
	return ret;
}

#ifdef CONFIG_VIDEO_D4XX_STREAMS
/* Streams above the sensors' own are the embedded metadata of the first
 * three, which the camera sends with the image: nothing to start or stop.
 */
static int ds5_mux_set_streams(struct v4l2_subdev *sd, u32 pad,
			       u64 streams_mask, int on)
{
	struct ds5 *state = container_of(sd, struct ds5, mux.sd.subdev);
	struct ds5_sensor *sensor;
	unsigned int stream;
	int err;

	for (stream = 0; stream < DS5_MAX_STREAMS; stream++) {
		if (!(streams_mask & BIT_ULL(stream)))
			continue;

		sensor = ds5_mux_sensor(state, pad, stream);
		err = sensor ? ds5_stream_set_guarded(state, sensor, on) : -EINVAL;
		if (!err)
			continue;

		/*
		 * A failed stop returns 0 so the core clears the stream: an error would
		 * keep it enabled and refuse the next start, which finishes the stop.
		 */
		if (!on) {
			dev_warn(&state->client->dev, "stream %u stop failed: %d\n",
				 stream, err);
			continue;
		}

		while (stream--) {
			if (streams_mask & BIT_ULL(stream))
				ds5_stream_set_guarded(state,
						       ds5_mux_sensor(state, pad, stream), 0);
		}

		return err;
	}

	return 0;
}

static int ds5_mux_enable_streams(struct v4l2_subdev *sd,
				  struct v4l2_subdev_state *v4l2_state,
				  u32 pad, u64 streams_mask)
{
	return ds5_mux_set_streams(sd, pad, streams_mask, 1);
}

static int ds5_mux_disable_streams(struct v4l2_subdev *sd,
				   struct v4l2_subdev_state *v4l2_state,
				   u32 pad, u64 streams_mask)
{
	return ds5_mux_set_streams(sd, pad, streams_mask, 0);
}

/* Sink pad k stream 0 is sensor k's image and stream 1 its metadata; on the
 * source pad they are streams k - 1 and DS5_MAX_STREAMS + k - 1.
 */
static int ds5_mux_init_state(struct v4l2_subdev *sd,
			      struct v4l2_subdev_state *v4l2_state)
{
	struct ds5 *state = container_of(sd, struct ds5, mux.sd.subdev);
	struct v4l2_subdev_route routes[2 * DS5_MAX_STREAMS] = { };
	struct v4l2_subdev_krouting routing = { .routes = routes };
	enum ds5_mux_pad role;

	if (!(sd->flags & V4L2_SUBDEV_FL_STREAMS))
		return 0;

	for (role = DS5_MUX_PAD_DEPTH; role < DS5_MUX_PAD_COUNT; role++) {
		unsigned int stream = role - DS5_MUX_PAD_DEPTH;
		struct v4l2_subdev_route *route = &routes[routing.num_routes++];

		route->sink_pad = role;
		route->source_pad = DS5_MUX_PAD_EXTERNAL;
		route->source_stream = stream;
		route->flags = V4L2_SUBDEV_ROUTE_FL_ACTIVE;

		if (!ds5_metadata(state, role))
			continue;

		route = &routes[routing.num_routes++];
		route->sink_pad = role;
		route->sink_stream = 1;
		route->source_pad = DS5_MUX_PAD_EXTERNAL;
		route->source_stream = DS5_MAX_STREAMS + stream;
		route->flags = V4L2_SUBDEV_ROUTE_FL_ACTIVE;
	}

	return v4l2_subdev_set_routing(sd, v4l2_state, &routing);
}
#endif

static int ds5_mux_get_frame_desc(struct v4l2_subdev *sd,
	unsigned int pad, struct v4l2_mbus_frame_desc *desc)
{
	unsigned int i;
#ifdef CONFIG_VIDEO_D4XX_STREAMS
	struct ds5 *state = container_of(sd, struct ds5, mux.sd.subdev);
	enum ds5_mux_pad role;

	/* One CSI-2 entry per stream, so the receiver can demultiplex them */
	if (state->role == DS5_ROLE_ANY) {
		desc->type = V4L2_MBUS_FRAME_DESC_TYPE_CSI2;

		mutex_lock(&state->lock);
		for (role = DS5_MUX_PAD_DEPTH; role < DS5_MUX_PAD_COUNT; role++) {
			struct ds5_sensor *sensor = ds5_role_sensor(state, role);
			unsigned int stream = role - DS5_MUX_PAD_DEPTH;
			struct v4l2_mbus_frame_desc_entry *entry;

			if (!sensor->config.format)
				continue;

			entry = &desc->entry[desc->num_entries++];
			entry->stream = stream;
			entry->pixelcode = sensor->config.format->mbus_code;
			entry->bus.csi2.vc = ds5_output_vc_id(state, role);
			entry->bus.csi2.dt = ds5_wire_data_type(sensor->config.format);

			if (!ds5_metadata(state, role))
				continue;

			entry = &desc->entry[desc->num_entries++];
			entry->stream = DS5_MAX_STREAMS + stream;
			entry->pixelcode = MEDIA_BUS_FMT_METADATA_FIXED;
			entry->bus.csi2.vc = ds5_output_vc_id(state, role);
			entry->bus.csi2.dt = GMSL_CSI_DT_EMBED;
		}
		mutex_unlock(&state->lock);

		return 0;
	}
#endif

	desc->num_entries = V4L2_FRAME_DESC_ENTRY_MAX;

	for (i = 0; i < desc->num_entries; i++) {
		desc->entry[i].flags = 0;
		desc->entry[i].pixelcode = MEDIA_BUS_FMT_FIXED;
		desc->entry[i].length = 0;
		if (i == desc->num_entries - 1) {
			desc->entry[i].pixelcode = 0x12;
			desc->entry[i].length = 68;
		}
	}
	return 0;
}

static const struct v4l2_subdev_pad_ops ds5_mux_pad_ops = {
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 8, 0)
	.get_frame_interval	= ds5_mux_g_frame_interval,
	.set_frame_interval	= ds5_mux_s_frame_interval,
#endif
	.enum_mbus_code		= ds5_mux_enum_mbus_code,
	.enum_frame_size	= ds5_mux_enum_frame_size,
	.enum_frame_interval	= ds5_mux_enum_frame_interval,
	.get_fmt		= ds5_mux_get_fmt,
	.set_fmt		= ds5_mux_set_fmt,
	.get_frame_desc		= ds5_mux_get_frame_desc,
#ifdef CONFIG_VIDEO_D4XX_STREAMS
	.enable_streams		= ds5_mux_enable_streams,
	.disable_streams	= ds5_mux_disable_streams,
#endif
};

#ifdef CONFIG_TEGRA_CAMERA_PLATFORM
/* Scalars __v4l2_ctrl_modify_range() handles safely: it compares and resets
 * through p_s32, 4 bytes, so a U8 scalar keeps its range like an array does.
 */
static bool ds5_ctrl_rangeable(const struct v4l2_ctrl *ctrl)
{
	if (ctrl->is_array)
		return false;
	switch (ctrl->type) {
	case V4L2_CTRL_TYPE_INTEGER:
	case V4L2_CTRL_TYPE_BOOLEAN:
	case V4L2_CTRL_TYPE_MENU:
	case V4L2_CTRL_TYPE_U32:
		return true;
	default:
		return false;
	}
}

static void ds5_adjust_sync_mode_control(struct i2c_client *client,
					 struct ds5 *state);
static void ds5_adjust_rgb_controls(struct i2c_client *client,
				    struct ds5 *state);
static void d500_adjust_device_mode_controls(struct i2c_client *client,
					     struct ds5 *state);

static int ds5_sensor_sid(struct ds5 *state, struct ds5_sensor *sensor)
{
	if (sensor == &state->depth.sensor)
		return DEPTH_SID;
	if (sensor == &state->rgb.sensor)
		return RGB_SID;
	if (sensor == &state->ir.sensor)
		return IR_SID;
	return IMU_SID;
}

/* Bring @ctrl to its new range, mask and default. QUERYMENU reads qmenu[] and
 * maximum unlocked, so a longer label run goes in before the range grows and
 * a shorter one after it shrinks. Caller holds the handler lock.
 */
/* A sensor handler other than the node's role is reached only through its
 * subdev node and never drives the camera, so it takes its new range without
 * s_ctrl, which would write through this instance's control block.
 */
static void ds5_ctrl_rerange_quiet(struct v4l2_ctrl *ctrl,
				   const char * const *qmenu, s64 min, s64 max,
				   u64 step_or_mask, s64 def)
{
	bool menu = ctrl->type == V4L2_CTRL_TYPE_MENU;

	if (min > max || def < min || def > max ||
	    (!menu && !step_or_mask) ||
	    (menu && (def > 63 || (step_or_mask & BIT_ULL(def)))))
		return;
	if (qmenu && max >= ctrl->maximum)
		ctrl->qmenu = qmenu;
	ctrl->minimum = min;
	ctrl->maximum = max;
	ctrl->step = step_or_mask;	/* a menu's skip mask shares it */
	ctrl->default_value = def;
	if (qmenu)
		ctrl->qmenu = qmenu;
	if (!ctrl->is_ptr &&
	    (ctrl->cur.val < min || ctrl->cur.val > max ||
	     (menu && (step_or_mask & BIT_ULL(ctrl->cur.val)))))
		ctrl->cur.val = ctrl->val = def;
}

static void ds5_ctrl_rerange(struct ds5 *state, struct v4l2_ctrl *ctrl,
			     bool quiet, const char * const *qmenu, s64 min,
			     s64 max, u64 step_or_mask, s64 def)
{
	const char * const *old_qmenu = ctrl->qmenu;
	int ret;

	if (quiet) {
		ds5_ctrl_rerange_quiet(ctrl, qmenu, min, max, step_or_mask, def);
		return;
	}
	if (!ds5_ctrl_rangeable(ctrl)) {
		/* The core re-ranges value scalars only. Here the range bounds
		 * later writes and nothing re-validates the stored value.
		 */
		if (ctrl->is_ptr && step_or_mask && min <= max &&
		    def >= min && def <= max) {
			ctrl->minimum = min;
			ctrl->maximum = max;
			ctrl->step = step_or_mask;
			ctrl->default_value = def;
		}
		return;
	}
	if (qmenu && max >= ctrl->maximum)
		ctrl->qmenu = qmenu;
	ret = __v4l2_ctrl_modify_range(ctrl, min, max, step_or_mask, def);
	if (qmenu && !ret && ctrl->qmenu == old_qmenu)
		ctrl->qmenu = qmenu;
	if (ret && ctrl->maximum != max)
		ctrl->qmenu = old_qmenu;
	if (ret)
		dev_warn(&state->client->dev,
			 "control %s (0x%x) keeps its old range (%d)\n",
			 ctrl->name, ctrl->id, ret);
}

/* The one change a live control cannot follow: its storage is fixed at
 * registration and its CID cannot be re-registered.
 */
static void ds5_ctrl_warn_shape(struct ds5 *state, const struct v4l2_ctrl *ctrl)
{
	dev_warn(&state->client->dev,
		 "control %s (0x%x) changed shape across the firmware update; reload the driver to use it\n",
		 ctrl->name, ctrl->id);
}

/* Records installed: re-range the controls they describe, disable the rest,
 * register a record that has no control yet.
 */
static void ds5_ctrl_sync_to_desc(struct ds5 *state,
				  struct v4l2_ctrl_handler *hdl,
				  struct ds5_sensor *sensor,
				  struct v4l2_ctrl *found[])
{
	bool quiet = &sensor->sd != ds5_role_sd(state);
	const struct ds5_desc_ctrl *ctrls;
	struct v4l2_ctrl_ref *ref;
	unsigned int i, n;

	mutex_lock(hdl->lock);
	list_for_each_entry(ref, &hdl->ctrl_refs, node) {
		struct v4l2_ctrl *ctrl = ref->ctrl;
		const struct ds5_desc_ctrl *c;

		if (ctrl->handler != hdl ||
		    ctrl->type == V4L2_CTRL_TYPE_CTRL_CLASS ||
		    ds5_ctrl_driver_owned(ctrl->id))
			continue;
		c = ds5_ctrl_record(state, sensor, ctrl->id);
		if (c && !ds5_ctrl_record_fits(c, ctrl))
			ds5_ctrl_warn_shape(state, ctrl);
		if (!c || !ds5_ctrl_record_fits(c, ctrl)) {
			ds5_v4l2_ctrl_set_disabled(ctrl, true);
			continue;
		}
		ctrl->name = c->name;
		if (!ctrl->is_ptr)
			ctrl->type = c->type;	/* INTEGER <-> relabelled U32 */
		/* as registering the record would set them: its flags, plus
		 * what the core adds to a button
		 */
		ctrl->flags = c->v4l2_flags;
		if (ctrl->type == V4L2_CTRL_TYPE_BUTTON)
			ctrl->flags |= V4L2_CTRL_FLAG_WRITE_ONLY |
				       V4L2_CTRL_FLAG_EXECUTE_ON_WRITE;
		ds5_ctrl_rerange(state, ctrl, quiet, c->qmenu, c->min, c->max,
				 ctrl->type == V4L2_CTRL_TYPE_MENU ?
				 c->menu_mask : c->step, c->def);
		ds5_ctrl_offer(state, sensor, found, ctrl);
	}
	mutex_unlock(hdl->lock);

	mutex_lock(&state->ds5_dev->lock);
	ctrls = sensor->desc_ctrls;
	n = sensor->n_desc_ctrls;
	mutex_unlock(&state->ds5_dev->lock);
	for (i = 0; i < n; i++)
		if (!v4l2_ctrl_find(hdl, ctrls[i].cid))
			ds5_ctrl_offer(state, sensor, found,
				       ds5_ctrl_new_from_desc(state, hdl, sensor,
							      &ctrls[i]));
}

/* A built-in control the node does not have yet, configured as @src. */
static struct v4l2_ctrl *ds5_ctrl_new_like(struct ds5 *state,
					   struct v4l2_ctrl_handler *hdl,
					   struct ds5_sensor *sensor,
					   const struct v4l2_ctrl *src)
{
	bool relabelled = !src->is_ptr && src->type == V4L2_CTRL_TYPE_U32;
	struct v4l2_ctrl_config cfg = {
		.ops = &ds5_ctrl_ops,
		.id = src->id,
		.name = src->name,
		.type = relabelled ? V4L2_CTRL_TYPE_INTEGER : src->type,
		.min = src->minimum,
		.max = src->maximum,
		.def = src->default_value,
		.flags = src->flags,
		.qmenu = src->qmenu,
	};
	struct v4l2_ctrl *ctrl;
	int saved = hdl->error;

	if (src->type == V4L2_CTRL_TYPE_MENU)
		cfg.menu_skip_mask = src->menu_skip_mask;
	else
		cfg.step = src->step;
	if (src->is_array)
		memcpy(cfg.dims, src->dims, sizeof(cfg.dims));
	ctrl = v4l2_ctrl_new_custom(hdl, &cfg, sensor);
	if (ctrl && relabelled)
		ctrl->type = V4L2_CTRL_TYPE_U32;
	if (!ctrl)
		dev_warn(&state->client->dev,
			 "built-in control %s (0x%x) not registered (%d)\n",
			 src->name, src->id, hdl->error);
	if (hdl->error && !saved)
		hdl->error = 0;
	return ctrl;
}

/* No records: the node serves the built-in set, built into a scratch handler
 * so the live control pointers never point at it. A control of the same
 * storage takes its built-in range and flags; a missing one is registered;
 * a control with no built-in counterpart is disabled.
 */
static void ds5_ctrl_sync_to_builtin(struct ds5 *state,
				     struct v4l2_ctrl_handler *hdl,
				     struct ds5_sensor *sensor,
				     struct v4l2_ctrl *found[])
{
	bool quiet = &sensor->sd != ds5_role_sd(state);
	struct ds5_ctrls *scratch;
	struct v4l2_ctrl_ref *ref;

	scratch = kzalloc(sizeof(*scratch), GFP_KERNEL);
	if (!scratch)
		return;
	if (v4l2_ctrl_handler_init(&scratch->handler, DS5_N_CONTROLS)) {
		kfree(scratch);
		return;
	}
	ds5_ctrl_add_builtin(state, scratch, &scratch->handler, sensor,
			     ds5_sensor_sid(state, sensor));

	mutex_lock(hdl->lock);
	list_for_each_entry(ref, &hdl->ctrl_refs, node) {
		struct v4l2_ctrl *ctrl = ref->ctrl;
		struct v4l2_ctrl *src;

		if (ctrl->handler != hdl ||
		    ctrl->type == V4L2_CTRL_TYPE_CTRL_CLASS ||
		    ds5_ctrl_driver_owned(ctrl->id))
			continue;
		src = v4l2_ctrl_find(&scratch->handler, ctrl->id);
		if (!src || !ds5_ctrl_shape_eq(ctrl, src->type, src->is_ptr,
					       src->elems, src->elem_size)) {
			if (src)
				ds5_ctrl_warn_shape(state, ctrl);
			ds5_v4l2_ctrl_set_disabled(ctrl, true);
			continue;
		}
		ctrl->name = src->name;
		if (!ctrl->is_ptr)
			ctrl->type = src->type;	/* INTEGER <-> relabelled U32 */
		ctrl->flags = src->flags;
		ds5_ctrl_rerange(state, ctrl, quiet, src->qmenu, src->minimum,
				 src->maximum,
				 ctrl->type == V4L2_CTRL_TYPE_MENU ?
				 src->menu_skip_mask : src->step,
				 src->default_value);
		ds5_ctrl_offer(state, sensor, found, ctrl);
	}
	mutex_unlock(hdl->lock);

	list_for_each_entry(ref, &scratch->handler.ctrl_refs, node)
		if (ref->ctrl->type != V4L2_CTRL_TYPE_CTRL_CLASS &&
		    !v4l2_ctrl_find(hdl, ref->ctrl->id))
			ds5_ctrl_offer(state, sensor, found,
				       ds5_ctrl_new_like(state, hdl, sensor,
							 ref->ctrl));
	v4l2_ctrl_handler_free(&scratch->handler);
	kfree(scratch);
}

static DEFINE_MUTEX(ds5_ctrl_refresh_lock);

/* Re-sync controls after descriptor/SKU reload under the VI's video_lock,
 * which excludes unregister. Handler locks are acquired inside the refresh;
 * the reload marks the channel after publishing its module-lifetime records.
 */

static void ds5_ctrl_refresh(struct ds5 *state)
{
	struct ds5_sensor *sensors[] = {
		&state->depth.sensor, &state->ir.sensor,
		&state->rgb.sensor, &state->imu.sensor,
	};
	bool from_desc[ARRAY_SIZE(sensors)];
	struct v4l2_ctrl *found[DS5_N_STORED] = {};
	struct v4l2_subdev *role = ds5_role_sd(state);
	unsigned int i;

	/* The built-in set depends on the SKU; mid-reset it is not known yet */
	if (READ_ONCE(state->ds5_dev->cached_device_type) ==
	    DS5_DEVICE_TYPE_UNKNOWN) {
		tegra_channel_mark_ctrls_dirty(
			v4l2_get_subdev_hostdata(&state->mux.sd.subdev));
		return;
	}

	mutex_lock(&ds5_ctrl_refresh_lock);
	/* The video node shows its role's sensor; each sensor's subdev node
	 * shows its own handler, so all four follow the firmware.
	 */
	for (i = 0; i < ARRAY_SIZE(sensors); i++) {
		struct v4l2_ctrl_handler *hdl = sensors[i]->sd.ctrl_handler;

		mutex_lock(&state->ds5_dev->lock);
		from_desc[i] = sensors[i]->desc_ctrls;
		mutex_unlock(&state->ds5_dev->lock);
		if (!hdl)
			continue;
		if (from_desc[i])
			ds5_ctrl_sync_to_desc(state, hdl, sensors[i], found);
		else
			ds5_ctrl_sync_to_builtin(state, hdl, sensors[i], found);
	}
	/* Only controls the new set serves; a withdrawn one leaves its slot NULL
	 * so no pass below can re-enable it.
	 */
	for (i = 0; i < DS5_N_STORED; i++)
		WRITE_ONCE(*ds5_ctrl_stored(&state->ctrls, i), found[i]);
	/* One hop up; the VI re-merges the mux into its channel. */
	if (role && role->ctrl_handler)
		v4l2_ctrl_add_handler(&state->ctrls.handler, role->ctrl_handler,
				      NULL, true);

	/* The probe-time passes, for the set each sensor now serves */
	if (!from_desc[0] && state->ctrls.sync_mode) {
		v4l2_ctrl_lock(state->ctrls.sync_mode);
		ds5_adjust_sync_mode_control(state->client, state);
		v4l2_ctrl_unlock(state->ctrls.sync_mode);
	}
	if (!from_desc[2])
		ds5_adjust_rgb_controls(state->client, state);
	d500_adjust_device_mode_controls(state->client, state);
	mutex_unlock(&ds5_ctrl_refresh_lock);
}

static long ds5_mux_command(struct v4l2_subdev *sd, unsigned int cmd,
			    void *arg)
{
	struct ds5 *state = container_of(sd, struct ds5, mux.sd.subdev);

	if (cmd != TEGRA_CHANNEL_CMD_REFRESH_CTRLS)
		return -ENOIOCTLCMD;
	ds5_ctrl_refresh(state);
	return 0;
}
#endif

static const struct v4l2_subdev_core_ops ds5_mux_core_ops = {
	//.s_power = ds5_mux_set_power,
	.log_status = v4l2_ctrl_subdev_log_status,
#ifdef CONFIG_TEGRA_CAMERA_PLATFORM
	.command = ds5_mux_command,
#endif
};

static const struct v4l2_subdev_video_ops ds5_mux_video_ops = {
#if LINUX_VERSION_CODE < KERNEL_VERSION(6, 8, 0)
	.g_frame_interval	= ds5_mux_g_frame_interval,
	.s_frame_interval	= ds5_mux_s_frame_interval,
#endif
	.s_stream		= ds5_mux_s_stream_guarded,
};

static const struct v4l2_subdev_ops ds5_mux_subdev_ops = {
	.core = &ds5_mux_core_ops,
	.pad = &ds5_mux_pad_ops,
	.video = &ds5_mux_video_ops,
};

static int ds5_mux_registered(struct v4l2_subdev *sd)
{
	struct ds5 *state = v4l2_get_subdevdata(sd);
	int ret = ds5_sensor_register(state, &state->depth.sensor);
	if (ret < 0)
		return ret;

	ret = ds5_sensor_register(state, &state->ir.sensor);
	if (ret < 0)
		goto e_depth;

	ret = ds5_sensor_register(state, &state->rgb.sensor);
	if (ret < 0)
		goto e_rgb;

	ret = ds5_sensor_register(state, &state->imu.sensor);
	if (ret < 0)
		goto e_imu;

	return 0;

e_imu:
	v4l2_device_unregister_subdev(&state->rgb.sensor.sd);

e_rgb:
	v4l2_device_unregister_subdev(&state->ir.sensor.sd);

e_depth:
	v4l2_device_unregister_subdev(&state->depth.sensor.sd);

	return ret;
}

static void ds5_mux_unregistered(struct v4l2_subdev *sd)
{
	struct ds5 *state = v4l2_get_subdevdata(sd);
	ds5_sensor_remove(&state->imu.sensor);
	ds5_sensor_remove(&state->rgb.sensor);
	ds5_sensor_remove(&state->ir.sensor);
	ds5_sensor_remove(&state->depth.sensor);
}

static const struct v4l2_subdev_internal_ops ds5_mux_internal_ops = {
	.open = ds5_mux_open,
	.close = ds5_mux_close,
	.registered = ds5_mux_registered,
	.unregistered = ds5_mux_unregistered,
#ifdef CONFIG_VIDEO_D4XX_STREAMS
	.init_state = ds5_mux_init_state,
#endif
};

static int ds5_mux_register(struct i2c_client *c, struct ds5 *state)
{
	return v4l2_async_register_subdev(&state->mux.sd.subdev);
}

static int ds5_hw_init(struct i2c_client *c, struct ds5 *state)
{
	struct v4l2_subdev *sd = &state->mux.sd.subdev;
	u16 mipi_status, n_lanes, phy, drate_min, drate_max;
	u16 lane_rate;
	u32 dt_lane_rate;
	bool is_d58x = ds5_is_d58x(state);
	int ret = ds5_read(state, DS5_MIPI_SUPPORT_LINES, &n_lanes);
	if (!ret)
		ret = ds5_read(state, DS5_MIPI_SUPPORT_PHY, &phy);

	if (!ret)
		ret = ds5_read(state, DS5_MIPI_DATARATE_MIN, &drate_min);

	if (!ret)
		ret = ds5_read(state, DS5_MIPI_DATARATE_MAX, &drate_max);

	if (!ret)
		dev_dbg(sd->dev, "%s(): %d: %u lanes, phy %x, data rate %u-%u\n",
			 __func__, __LINE__, n_lanes, phy, drate_min, drate_max);

	/*
	 * Product defaults remain in-driver. A board/link overlay may request a
	 * different input rate, but an explicit rate must match the FW-reported
	 * capabilities so the camera and serializer cannot silently drift.
	 */
	lane_rate = is_d58x ? MIPI_LANE_RATE_HKR : MIPI_LANE_RATE_DS5;
	if (sd->dev->of_node &&
	    of_find_property(sd->dev->of_node, "mipi-lane-rate-mbps", NULL)) {
		if (ret) {
			dev_err(sd->dev,
				"cannot validate DT MIPI lane rate: FW caps unavailable\n");
			return ret;
		}
		ret = of_property_read_u32(sd->dev->of_node,
					   "mipi-lane-rate-mbps", &dt_lane_rate);
		if (ret) {
			dev_err(sd->dev, "invalid mipi-lane-rate-mbps property\n");
			return ret;
		}
		if (!dt_lane_rate || dt_lane_rate > U16_MAX ||
		    dt_lane_rate < drate_min || dt_lane_rate > drate_max) {
			dev_err(sd->dev,
				"DT MIPI lane rate %u outside FW range %u-%u\n",
				dt_lane_rate, drate_min, drate_max);
			return -EINVAL;
		}
		lane_rate = dt_lane_rate;
	}

#ifdef CONFIG_TEGRA_CAMERA_PLATFORM
	n_lanes = state->mux.sd.numlanes;
#else
	n_lanes = 2;
#endif

	ret = ds5_write(state, DS5_MIPI_LANE_NUMS, n_lanes - 1);
	if (!ret)
		ret = ds5_write(state, DS5_MIPI_LANE_DATARATE, lane_rate);
	if (!ret)
		dev_info(sd->dev, "MIPI TX configured: %u lanes at %u Mbps/lane\n",
			 n_lanes, lane_rate);

	if (!ret && state->d58x_pixel_mode) {
		/* Tell HKR FW the deserializer runs in PIXEL mode so it
		 * strictly serializes CSI frame grants across VCs. Non-fatal:
		 * FW without this register rejects the write. */
		if (ds5_write(state, DS5_MIPI_SERDES_PIXEL_MODE, 1))
			dev_warn(sd->dev, "FW has no serdes_pixel_mode support (reg 0x0404)\n");
	}

	if (!ret)
		ret = ds5_read(state, DS5_MIPI_CONF_STATUS, &mipi_status);

#ifdef CONFIG_TEGRA_CAMERA_PLATFORM
	dev_dbg(sd->dev, "%s(): %d phandle %x node %s status %x\n", __func__, __LINE__,
		 c->dev.of_node->phandle, c->dev.of_node->full_name, mipi_status);
#endif

	return ret;
}

static int ds5_mux_init(struct i2c_client *c, struct ds5 *state)
{
	struct v4l2_subdev *sd = &state->mux.sd.subdev;
	struct media_entity *entity = &state->mux.sd.subdev.entity;
	struct media_pad *pads = state->mux.pads, *pad;
	unsigned int i;
	int ret;
#ifndef CONFIG_OF
	struct d4xx_pdata *dpdata = c->dev.platform_data;
	char suffix = dpdata->suffix;
#endif
	v4l2_i2c_subdev_init(sd, c, &ds5_mux_subdev_ops);
	// See tegracam_v4l2.c tegracam_v4l2subdev_register()
	// Set owner to NULL so we can unload the driver module
	sd->owner = NULL;
	sd->internal_ops = &ds5_mux_internal_ops;
	v4l2_set_subdevdata(sd, state);
#ifdef CONFIG_OF
	snprintf(sd->name, sizeof(sd->name), "DS5 mux %d-%04x",
		 i2c_adapter_id(c->adapter), c->addr);
#else
	if (state->aggregated)
		suffix += 4;
	snprintf(sd->name, sizeof(sd->name), "DS5 mux %c", suffix);
#endif
	sd->flags |= V4L2_SUBDEV_FL_HAS_DEVNODE;
	entity->obj_type = MEDIA_ENTITY_TYPE_V4L2_SUBDEV;
	entity->function = MEDIA_ENT_F_CAM_SENSOR;

	pads[0].flags = MEDIA_PAD_FL_SOURCE;
	for (i = 1, pad = pads + 1; i < ARRAY_SIZE(state->mux.pads); i++, pad++)
		pad->flags = MEDIA_PAD_FL_SINK;

	ret = media_entity_pads_init(entity, ARRAY_SIZE(state->mux.pads), pads);
	if (ret < 0)
		return ret;

#ifdef CONFIG_VIDEO_D4XX_STREAMS
	/* One instance carries every stream, each a route to the source pad */
	if (state->role == DS5_ROLE_ANY) {
		sd->flags |= V4L2_SUBDEV_FL_STREAMS;
		ret = v4l2_subdev_init_finalize(sd);
		if (ret < 0)
			goto e_entity;
	}
#endif

	/*set for mux*/
	ret = ds5_ctrl_init(state, MUX_SID);
	if (ret < 0)
		goto e_entity;

	/*set for depth*/
	ret = ds5_ctrl_init(state, DEPTH_SID);
	if (ret < 0)
		goto e_entity;
	/*set for rgb*/
	ret = ds5_ctrl_init(state, RGB_SID);
	if (ret < 0)
		goto e_entity;
	/*set for y8*/
	ret = ds5_ctrl_init(state, IR_SID);
	if (ret < 0)
		goto e_entity;
	/*set for imu*/
	ret = ds5_ctrl_init(state, IMU_SID);
	if (ret < 0)
		goto e_entity;

	ds5_set_state_last_set(state);

#ifdef CONFIG_TEGRA_CAMERA_PLATFORM
	if (state->role == DS5_MUX_PAD_IMU)
		v4l2_ctrl_add_handler(&state->ctrls.handler,
				      &state->ctrls.handler_imu, NULL, true);

	if (state->role == DS5_MUX_PAD_DEPTH) {
#if LINUX_VERSION_CODE < KERNEL_VERSION(4, 20, 0)
		v4l2_ctrl_add_handler(&state->ctrls.handler,
					&state->ctrls.handler_depth, NULL);
#else
		v4l2_ctrl_add_handler(&state->ctrls.handler,
					&state->ctrls.handler_depth, NULL, true);
#endif
		state->mux.last_set = &state->depth.sensor;
	}
	else if (state->role == DS5_MUX_PAD_RGB) {
#if LINUX_VERSION_CODE < KERNEL_VERSION(4, 20, 0)
		v4l2_ctrl_add_handler(&state->ctrls.handler,
					&state->ctrls.handler_rgb, NULL);
#else
		v4l2_ctrl_add_handler(&state->ctrls.handler,
					&state->ctrls.handler_rgb, NULL, true);
#endif
		state->mux.last_set = &state->rgb.sensor;
	}
	else if (state->role == DS5_MUX_PAD_IR) {
#if LINUX_VERSION_CODE < KERNEL_VERSION(4, 20, 0)
		v4l2_ctrl_add_handler(&state->ctrls.handler,
					&state->ctrls.handler_y8, NULL);
#else
		v4l2_ctrl_add_handler(&state->ctrls.handler,
					&state->ctrls.handler_y8, NULL, true);
#endif
		state->mux.last_set = &state->ir.sensor;
	}

	state->mux.sd.dev = &c->dev;
	ret = camera_common_initialize(&state->mux.sd, "d4xx");
	if (ret) {
		dev_err(&c->dev, "Failed to initialize d4xx.\n");
		goto e_ctrl;
	}
#endif

	return 0;

#ifdef CONFIG_TEGRA_CAMERA_PLATFORM
e_ctrl:
	v4l2_ctrl_handler_free(sd->ctrl_handler);
#endif
e_entity:
#ifdef CONFIG_VIDEO_D4XX_STREAMS
	v4l2_subdev_cleanup(sd);
#endif
	media_entity_cleanup(entity);

	return ret;
}

#define USE_Y

static int ds5_fixed_configuration(struct i2c_client *client, struct ds5 *state)
{
	u16 cfg0 = 0, cfg0_md = 0, cfg1 = 0, cfg1_md = 0;
	u16 dw = 0, dh = 0, yw = 0, yh = 0, dev_type = 0;
	bool link_mode_configured = true;
	int ret;

	ret = ds5_read(state, DS5_DEPTH_STREAM_DT, &cfg0);
	if (!ret)
		ret = ds5_read(state, DS5_DEPTH_STREAM_MD, &cfg0_md);
	if (!ret)
		ret = ds5_read(state, DS5_DEPTH_RES_WIDTH, &dw);
	if (!ret)
		ret = ds5_read(state, DS5_DEPTH_RES_HEIGHT, &dh);
	if (!ret)
		ret = ds5_read(state, DS5_IR_STREAM_DT, &cfg1);
	if (!ret)
		ret = ds5_read(state, DS5_IR_STREAM_MD, &cfg1_md);
	if (!ret)
		ret = ds5_read(state, DS5_IR_RES_WIDTH, &yw);
	if (!ret)
		ret = ds5_read(state, DS5_IR_RES_HEIGHT, &yh);
	if (!ret)
		ret = ds5_read(state, DS5_DEVICE_TYPE, &dev_type);
	if (ret < 0)
		return ret;

	dev_dbg(&client->dev, "%s(): cfg0 %x %ux%u cfg0_md %x %ux%u\n", __func__,
		 cfg0, dw, dh, cfg0_md, yw, yh);

	dev_dbg(&client->dev, "%s(): cfg1 %x %ux%u cfg1_md %x %ux%u\n", __func__,
		 cfg1, dw, dh, cfg1_md, yw, yh);

	dev_type = ds5_dev_type(state, dev_type);

	state->d58x_pixel_mode = false;
#ifdef CONFIG_VIDEO_D4XX_SERDES
	/* A MAX96712 always runs its links in PIXEL mode, a MAX96724 per its DT. */
	state->d58x_pixel_mode = (dev_type == DS5_DEVICE_TYPE_D58X) &&
				 (ds5_dser_is_max96712(state) ||
				  (state->dser_ops->pixel_mode &&
				   state->dser_ops->pixel_mode(state->dser_dev)));
	/* The FW serves only the formats valid for the serdes link mode, which
	 * the host alone knows: tell it before asking for the descriptor.
	 * Non-fatal, as in ds5_hw_init(): FW without this register rejects the
	 * write, and the descriptor read then simply falls back.
	 */
	if (state->d58x_pixel_mode &&
	    ds5_write(state, DS5_MIPI_SERDES_PIXEL_MODE, 1)) {
		dev_warn(&client->dev,
			 "FW has no serdes_pixel_mode support (reg 0x0404)\n");
		link_mode_configured = false;
	}
#endif

	/* A camera that was not told the link mode publishes the other mode's
	 * IMU width, so prefer the static tables over a table built for it.
	 */
	if (link_mode_configured && ds5_desc_apply(state))
		goto formats_done;

	ds5_apply_builtin_tables(state, dev_type);

formats_done:
	/* Development: set a configuration during probing */
	if ((cfg0 & 0xff00) == 0x1800) {
		/* MIPI CSI-2 YUV420 isn't supported by V4L, reconfigure to Y8 */
		struct v4l2_subdev_format fmt = {
			.which = V4L2_SUBDEV_FORMAT_ACTIVE,
			.pad = 0,
			/* Use template to fill in .field, .colorspace etc. */
			.format = ds5_mbus_framefmt_template,
		};

//#undef USE_Y
#ifdef USE_Y
		/* Override .width, .height, .code */
		fmt.format.width = yw;
		fmt.format.height = yh;
		fmt.format.code = MEDIA_BUS_FMT_UYVY8_2X8;
#ifdef CONFIG_TEGRA_CAMERA_PLATFORM
		state->mux.sd.mode_prop_idx = 0;
#endif
		state->ir.sensor.streaming = true;
		state->depth.sensor.streaming = true;
		ret = __ds5_sensor_set_fmt(state, &state->ir.sensor, NULL, &fmt);
#else
		fmt.format.width = dw;
		fmt.format.height = dh;
		fmt.format.code = MEDIA_BUS_FMT_UYVY8_1X16;
#ifdef CONFIG_TEGRA_CAMERA_PLATFORM
		state->mux.sd.mode_prop_idx = 1;
#endif
		state->ir.sensor.streaming = false;
		state->depth.sensor.streaming = true;
		ret = __ds5_sensor_set_fmt(state, &state->depth.sensor, NULL, &fmt);
#endif
		if (ret < 0)
			return ret;
	}

	return 0;
}

static int ds5_parse_cam(struct i2c_client *client, struct ds5 *state)
{
	int ret;

	ret = ds5_fixed_configuration(client, state);
	if (ret < 0)
		return ret;

	ds5_sensor_format_init(&state->depth.sensor);
	ds5_sensor_format_init(&state->ir.sensor);
	ds5_sensor_format_init(&state->rgb.sensor);
	ds5_sensor_format_init(&state->imu.sensor);

	return 0;
}

static void ds5_mux_remove(struct ds5 *state)
{
#ifdef CONFIG_TEGRA_CAMERA_PLATFORM
	camera_common_cleanup(&state->mux.sd);
#endif
	v4l2_async_unregister_subdev(&state->mux.sd.subdev);
	v4l2_ctrl_handler_free(state->mux.sd.subdev.ctrl_handler);
#ifdef CONFIG_VIDEO_D4XX_STREAMS
	v4l2_subdev_cleanup(&state->mux.sd.subdev);
#endif
	media_entity_cleanup(&state->mux.sd.subdev.entity);
}

static const struct regmap_config ds5_regmap_config = {
	.reg_bits = 16,
	.val_bits = 8,
	.reg_format_endian = REGMAP_ENDIAN_NATIVE,
	.val_format_endian = REGMAP_ENDIAN_NATIVE,
};

static int ds5_dfu_wait_for_status(struct ds5 *state)
{
	int i, ret = 0;
	u16 status;

	for (i = 0; i < DS5_START_MAX_COUNT; i++) {
		ds5_read(state, 0x5000, &status);
		if (status == 0x0001 || status == 0x0002) {
			dev_err(&state->client->dev,
					"%s(): dfu failed status(0x%4x)\n",
					__func__, status);
			ret = -EREMOTEIO;
			break;
		}
		if (!status)
			break;
		msleep_range(DS5_START_POLL_TIME);
	}

	return ret;
};

static int ds5_dfu_switch_to_dfu(struct ds5 *state)
{
	int ret;
	int i = DS5_START_MAX_COUNT;
	u16 status;

	mutex_lock(&state->ds5_dev->hwmc_lock);
	ret = ds5_hwmc_send_dfu_locked(state, sizeof(cmd_switch_to_dfu),
				      &cmd_switch_to_dfu);
	if (!ret) {
		/* Wait for DFU FW to boot before admitting another HWMC command. */
		do {
			msleep_range(DS5_START_POLL_TIME * 10);
			ret = ds5_read(state, 0x5000, &status);
		} while (ret && i--);
	}
	mutex_unlock(&state->ds5_dev->hwmc_lock);
	return ret;
};

/* D4xx-only DFU rules. WAIT_RESET is the D58x hint from init or detach. */
static bool ds5_dfu_is_d4xx(struct ds5 *state)
{
	return !ds5_is_d58x(state) &&
		state->dfu_dev.manifest_state != dfuMANIFEST_WAIT_RESET &&
		!of_device_is_compatible(state->client->dev.of_node, "realsense,d5xx");
}

static int ds5_dfu_wait_for_get_dfu_status(struct ds5 *state,
		enum dfu_fw_state exp_state)
{
	int ret = 0;
	u16 status, dfu_state_len = 0x0000;
	unsigned char dfu_asw_buf[DFU_WAIT_RET_LEN];
	unsigned int dfu_wr_wait_msec = 0;
	unsigned long manifest_deadline = jiffies +
			msecs_to_jiffies(DFU_MANIFEST_TIMEOUT_MS);

	do {
		ds5_write_with_check(state, 0x5008, 0x0003); // Get Write state
		do {
			ds5_read_with_check(state, 0x5000, &status);
			if (status == 0x0001) {
				dev_err(&state->client->dev,
						"%s(): Write status error I2C_STATUS_ERROR(1)\n",
						__func__);
				return -EINVAL;
			} else
				if (status == 0x0002 && dfu_wr_wait_msec)
					msleep_range(dfu_wr_wait_msec);

		} while (status);

		ds5_read_with_check(state, 0x5004, &dfu_state_len);
		if (dfu_state_len != DFU_WAIT_RET_LEN) {
			dev_err(&state->client->dev,
					"%s(): Wrong answer len (%d)\n", __func__, dfu_state_len);
			return -EINVAL;
		}
		ds5_raw_read_with_check(state, 0x4e00, &dfu_asw_buf, DFU_WAIT_RET_LEN);
		if (dfu_asw_buf[0]) {
			dev_err(&state->client->dev,
					"%s(): Wrong dfu_status (%d)\n", __func__, dfu_asw_buf[0]);
			if (dfu_asw_buf[0] != DFU_STATUS_DOWNGRADE_LOCKED ||
			    !ds5_dfu_is_d4xx(state))
				return -EINVAL;
			dev_err(&state->client->dev,
				"%s(): image rejected: DFU downgrade counter at its limit, only FW newer than %u.%u.%u.%u is accepted\n",
				__func__, (state->dfu_dev.highest_fw_version >> 24) & 0xff,
				(state->dfu_dev.highest_fw_version >> 16) & 0xff,
				(state->dfu_dev.highest_fw_version >> 8) & 0xff,
				state->dfu_dev.highest_fw_version & 0xff);
			return -EPERM;
		}
		dfu_wr_wait_msec = (((unsigned int)dfu_asw_buf[3]) << 16)
						| (((unsigned int)dfu_asw_buf[2]) << 8)
						| dfu_asw_buf[1];
	/*
	 * D58x manifestation runs dfuMANIFEST_SYNC -> dfuMANIFEST ->
	 * dfuMANIFEST_WAIT_RESET; keep polling through the intermediate
	 * states until the terminal wait-reset state is reached, bounded by
	 * manifest_deadline so a stuck device errors out instead of hanging.
	 */
	} while ((dfu_asw_buf[4] == dfuDNBUSY &&
		  exp_state == dfuDNLOAD_IDLE) ||
		 ((dfu_asw_buf[4] == dfuMANIFEST_SYNC ||
		   dfu_asw_buf[4] == dfuMANIFEST) &&
		  exp_state == dfuMANIFEST_WAIT_RESET &&
		  time_before(jiffies, manifest_deadline)));

	if (dfu_asw_buf[4] != exp_state) {
		dev_notice(&state->client->dev,
				"%s(): Wrong dfu_state (%d) while expected(%d)\n",
				__func__, dfu_asw_buf[4], exp_state);
		ret = -EINVAL;
	}
	return ret;
};

static int ds5_dfu_get_dev_info(struct ds5 *state, struct __fw_status *buf)
{
	int ret = 0;
	u16 len = 0;

	ret = ds5_write(state, 0x5008, 0x0002); //Upload DFU cmd
	if (!ret)
		ret = ds5_dfu_wait_for_status(state);
	if (!ret)
		ds5_read_with_check(state, 0x5004, &len);
	/*Sanity check*/
	if (len == sizeof(struct __fw_status)) {
		ds5_raw_read_with_check(state, 0x4e00, buf, len);
	} else {
		dev_err(&state->client->dev,
				"%s(): Wrong state size (%d)\n",
				__func__, len);
		ret = -EINVAL;
	}
	return ret;
};

static int ds5_dfu_detach(struct ds5 *state)
{
	int ret;
	u8 fw_major;
	struct __fw_status buf = {0};

	ds5_write_with_check(state, 0x500c, 0x00);
	ret = ds5_dfu_wait_for_get_dfu_status(state, dfuIDLE);
	if (!ret)
		ret = ds5_dfu_get_dev_info(state, &buf);
	dev_notice(&state->client->dev, "%s():DFU ver (0x%x) received\n",
			__func__, buf.DFU_version);
	dev_notice(&state->client->dev, "%s():FW last version (0x%x) received\n",
			__func__, buf.FW_lastVersion);
	dev_notice(&state->client->dev, "%s():FW status (%s)\n",
			__func__, buf.DFU_isLocked ? "locked" : "unlocked");
	/* Recovery never ran ds5_wait_device_type(), so use the known D58x FW
	 * major range only as a DFU-session hint. Do not write cached_device_type:
	 * that cache is reserved for a value read from DS5_DEVICE_TYPE and is also
	 * used outside DFU for readiness and register routing.
	 */
	fw_major = (buf.FW_lastVersion >> 24) & 0xff;
	if (!ret && fw_major >= DS5_D58X_FW_MAJOR_MIN &&
	    fw_major <= DS5_D58X_FW_MAJOR_MAX)
		state->dfu_dev.manifest_state = dfuMANIFEST_WAIT_RESET;
	state->dfu_dev.highest_fw_version = buf.FW_highestVersion;
	return ret;
};

/* When a process reads from our device, this gets called. */
static ssize_t ds5_dfu_device_read(struct file *flip,
		char __user *buffer, size_t len, loff_t *offset)
{
	struct ds5 *state = flip->private_data;
	u16 fw_ver, fw_build;
	char msg[64];
	int ret = 0;
	struct __fw_status f = {0};

	if (mutex_lock_interruptible(&state->lock))
		return -ERESTARTSYS;
	if (state->dfu_dev.dfu_state_flag == DS5_DFU_RECOVERY) {
		/* Read device info in recovery mode */
		ret = ds5_dfu_detach(state);
		if (ret < 0)
			goto e_dfu_read_failed;
		ret = ds5_dfu_get_dev_info(state, &f);
		if (ret < 0)
			goto e_dfu_read_failed;
		snprintf(msg, sizeof(msg) ,
			 "DFU info: \trecovery:  %02x%02x%02x%02x%02x%02x\n",
			 f.ivcamSerialNum[0], f.ivcamSerialNum[1], f.ivcamSerialNum[2],
			 f.ivcamSerialNum[3], f.ivcamSerialNum[4], f.ivcamSerialNum[5] );
	} else {
		ret |= ds5_read(state, DS5_FW_VERSION, &fw_ver);
		ret |= ds5_read(state, DS5_FW_BUILD, &fw_build);
		if (ret < 0)
			goto e_dfu_read_failed;
		snprintf(msg, sizeof(msg) ,"DFU info: \tver:  %d.%d.%d.%d\n",
			(fw_ver >> 8) & 0xff, fw_ver & 0xff,
			(fw_build >> 8) & 0xff, fw_build & 0xff);
	}

	if (copy_to_user(buffer, msg, strlen(msg)))
		ret = -EFAULT;
	else {
		state->dfu_dev.msg_write_once = ~state->dfu_dev.msg_write_once;
		ret = strlen(msg) & state->dfu_dev.msg_write_once;
	}

e_dfu_read_failed:
	mutex_unlock(&state->lock);
	return ret;
};

static void ds5_dfu_arm_exit_wait(struct ds5 *state)
{
	state->dfu_dev.dfu_exit_deadline = jiffies + msecs_to_jiffies(DS5_DFU_EXIT_WAIT_MS);
	state->dfu_dev.dfu_exit_pending = true;
}

/* The D4xx DFU recovers from errors itself; 0x5010 is a DFU register only in its bootloader. */
static void ds5_dfu_clear_status(struct ds5 *state)
{
	ds5_dfu_arm_exit_wait(state);
	state->dfu_dev.dfu_state_flag = DS5_DFU_ERROR;
	if (!ds5_dfu_is_d4xx(state) && !ds5_write(state, 0x5010, 0x0))
		state->dfu_dev.dfu_state_flag = DS5_DFU_IDLE;
}

/* Confirm manifestation, then release this camera's clock session.
 * The caller must hold state->lock; other DFU owners keep the bus fast.
 */
static int ds5_dfu_finalize_download(struct ds5 *state)
{
	enum dfu_fw_state manifest_state = state->dfu_dev.manifest_state;
	int ret, restore;

	ret = ds5_write(state, 0x4a04, 0x00); /* Download complete */
	if (!ret)
		ret = ds5_dfu_wait_for_get_dfu_status(state, manifest_state);
	if (!ret)
		state->dfu_dev.dfu_state_flag = DS5_DFU_DONE;
	if (!ret) {
		WRITE_ONCE(state->dfu_dev.manifest_complete, true);
		ds5_dfu_arm_exit_wait(state);
	}

	if (!ret) {
		restore = ds5_dfu_session_end(state);
		if (restore)
			dev_warn(&state->client->dev,
				 "DFU completed; host clock restore failed: %d\n", restore);
	}
	return ret;
}

static ssize_t ds5_dfu_device_write(struct file *flip,
		const char __user *buffer, size_t len, loff_t *offset)
{
	struct ds5 *state = flip->private_data;
	int ret = 0;
	(void)offset;

	if (mutex_lock_interruptible(&state->lock))
		return -ERESTARTSYS;
	/* Only the new Fm+ path waits for a nonempty image write.
	 * Preserve legacy zero-length write behaviour.
	 */
	if (!len && d5xx_i2c_fast_plus_capable(state)) {
		mutex_unlock(&state->lock);
		return 0;
	}
	if (state->dfu_dev.dfu_state_flag == DS5_DFU_OPEN ||
	    state->dfu_dev.dfu_state_flag == DS5_DFU_RECOVERY) {
		ret = ds5_dfu_session_begin(state);
		if (ret) {
			mutex_unlock(&state->lock);
			return ret;
		}
		WRITE_ONCE(state->dfu_dev.manifest_complete, false);
	}
	switch (state->dfu_dev.dfu_state_flag) {

	case DS5_DFU_OPEN:
		ret = ds5_dfu_switch_to_dfu(state);
		if (ret < 0) {
			dev_err(&state->client->dev, "%s(): Switch to dfu failed (%d)\n",
					__func__, ret);
			goto dfu_write_error;
		}
	/* fallthrough - procceed to recovery */
	__attribute__((__fallthrough__));
	case DS5_DFU_RECOVERY:
		ret = ds5_dfu_detach(state);
		if (ret < 0) {
			dev_err(&state->client->dev, "%s(): Detach failed (%d)\n",
					__func__, ret);
			goto dfu_write_error;
		}
		state->dfu_dev.dfu_state_flag = DS5_DFU_IN_PROGRESS;
	/* find a better way to reinitialize driver from recovery to operational */
		// state->dfu_dev.init_v4l_f = 1;
	/* fallthrough - procceed to download */
	__attribute__((__fallthrough__));
	case DS5_DFU_IN_PROGRESS: {
		unsigned int dfu_full_blocks = len / DFU_BLOCK_SIZE;
		unsigned int dfu_part_blocks = len % DFU_BLOCK_SIZE;

		if (ds5_dfu_is_d4xx(state))
			WRITE_ONCE(state->dfu_dev.download_task, current);
		while (dfu_full_blocks--) {
			if (copy_from_user(state->dfu_dev.dfu_msg, buffer, DFU_BLOCK_SIZE)) {
				ret = -EFAULT;
				goto dfu_write_error;
			}
			ret = ds5_raw_write(state, 0x4a00,
					state->dfu_dev.dfu_msg, DFU_BLOCK_SIZE);
			if (ret < 0)
				goto dfu_write_error;
			ret = ds5_dfu_wait_for_get_dfu_status(state, dfuDNLOAD_IDLE);
			if (ret < 0)
				goto dfu_write_error;
			buffer += DFU_BLOCK_SIZE;
		}
		if (copy_from_user(state->dfu_dev.dfu_msg, buffer, dfu_part_blocks)) {
				ret = -EFAULT;
				goto dfu_write_error;
		}
		if (dfu_part_blocks) {
			ret = ds5_raw_write(state, 0x4a00,
					state->dfu_dev.dfu_msg, dfu_part_blocks);
			if (!ret)
				ret = ds5_dfu_wait_for_get_dfu_status(state, dfuDNLOAD_IDLE);
			if (!ret)
				ret = ds5_dfu_finalize_download(state);
			if (ret < 0)
				goto dfu_write_error;
		}
		if (len)
			dev_notice(&state->client->dev, "%s(): DFU block (%d) bytes written\n",
				__func__, (int)len);
		WRITE_ONCE(state->dfu_dev.download_task, NULL);
		break;
	}
	default:
		dev_err(&state->client->dev, "%s(): Wrong state (%d)\n",
				__func__, state->dfu_dev.dfu_state_flag);
		ret = -EINVAL;
		goto dfu_write_error;

	};
	mutex_unlock(&state->lock);
	return len;

dfu_write_error:
	WRITE_ONCE(state->dfu_dev.download_task, NULL);
	ds5_dfu_clear_status(state);
	ds5_dfu_session_end(state);
	mutex_unlock(&state->lock);
	return ret;
};

/* Caller holds state->lock; trylock, since a camera reset holds hwmc_lock for seconds. */
static int ds5_dfu_redetect(struct ds5 *state)
{
	struct ds5_dev *dev = state->ds5_dev;
	u16 magic = 0;
	long wait;
	int ret;

	if (!dev || !ds5_dfu_is_d4xx(state))
		return 0;
	if (!mutex_trylock(&dev->hwmc_lock))
		goto busy;
	ret = ds5_read_poll(state, DS5_DFU_MAGIC_REG, &magic);
	wait = (long)(state->dfu_dev.dfu_exit_deadline - jiffies);
	if (!ret && magic == DS5_DFU_MAGIC_LSW && state->dfu_dev.dfu_exit_pending &&
	    wait > 0) {
		mutex_unlock(&dev->hwmc_lock);
		msleep(jiffies_to_msecs(wait));
		if (!mutex_trylock(&dev->hwmc_lock))
			goto busy;
		ret = ds5_read_poll(state, DS5_DFU_MAGIC_REG, &magic);
	}
	if (!ret || wait <= 0)
		state->dfu_dev.dfu_exit_pending = false;
	if (!ret && magic == DS5_DFU_MAGIC_LSW &&
	    state->dfu_dev.dfu_state_flag != DS5_DFU_RECOVERY) {
		dev_warn(&state->client->dev,
			 "%s(): device in DFU/recovery mode\n", __func__);
		/* Back in the bootloader: stream state and in-flight HWMC commands are stale. */
		atomic_inc(ds5_get_reset_gen(state));
		ds5_reset_streaming_flags(dev);
		ds5_free_held_pipes(state, false);
		state->dfu_dev.dfu_state_flag = DS5_DFU_RECOVERY;
	} else if (!ret && magic != DS5_DFU_MAGIC_LSW &&
		   state->dfu_dev.dfu_state_flag == DS5_DFU_RECOVERY) {
		dev_info(&state->client->dev,
			 "%s(): device left DFU/recovery mode\n", __func__);
		state->dfu_dev.dfu_state_flag = DS5_DFU_IDLE;
	}
	mutex_unlock(&dev->hwmc_lock);
	if (!ret)
		return 0;
busy:
	/* A stale mark would send detach into an unbounded poll. */
	return state->dfu_dev.dfu_state_flag == DS5_DFU_RECOVERY ? -EBUSY : 0;
}

static int ds5_dfu_device_open(struct inode *inode, struct file *file)
{
	struct ds5 *state = container_of(inode->i_cdev, struct ds5,
			dfu_dev.ds5_cdev);
	int ret;

	/* Enumeration may probe an updating camera on its way to another one.
	 * Do not wait behind the full-image write just to reject an exclusive
	 * open. Recheck under the lock to serialize competing first opens.
	 */
	if (READ_ONCE(state->dfu_dev.device_open_count))
		return -EBUSY;
	mutex_lock(&state->lock);
	if (state->dfu_dev.device_open_count) {
		mutex_unlock(&state->lock);
		return -EBUSY;
	}

	if (state->dfu_dev.dfu_state_flag != DS5_DFU_RECOVERY &&
	    (READ_ONCE(state->ds5_dev->d585f_reconnect) ||
	     READ_ONCE(state->ds5_dev->d585f_check))) {
		ds5_dfu_read_lock(&ds5_maintenance_sem);
		ret = ds5_prepare_access(state, false);
		ds5_dfu_read_unlock(&ds5_maintenance_sem);
		if (ret) {
			mutex_unlock(&state->lock);
			return ret;
		}
	}

	/*
	 * Operational probe has an authoritative type; recovery defaults to the
	 * D4xx terminal state until ds5_dfu_detach() obtains a D58x-only hint.
	 */
	state->dfu_dev.manifest_state = ds5_is_d58x(state) ?
		dfuMANIFEST_WAIT_RESET : dfuMANIFEST;
	state->dfu_dev.dfu_msg = devm_kzalloc(&state->client->dev,
			DFU_BLOCK_SIZE, GFP_KERNEL);
	if (!state->dfu_dev.dfu_msg) {
		mutex_unlock(&state->lock);
		return -ENOMEM;
	}
	/* Keep the existing 400 kHz open behavior. D585 information queries
	 * must not start a 980 kHz session; its first image write does that.
	 */
	if (!d5xx_i2c_fast_plus_capable(state)) {
		ret = ds5_dfu_session_begin(state);
		if (ret) {
			devm_kfree(&state->client->dev, state->dfu_dev.dfu_msg);
			state->dfu_dev.dfu_msg = NULL;
			mutex_unlock(&state->lock);
			return ret;
		}
	}
	ret = ds5_dfu_redetect(state);
	if (ret) {
		ds5_dfu_session_end(state);
		devm_kfree(&state->client->dev, state->dfu_dev.dfu_msg);
		state->dfu_dev.dfu_msg = NULL;
		mutex_unlock(&state->lock);
		return ret;
	}
	/* A failed open has no release callback: preserve its entry state. */
	if (state->dfu_dev.dfu_state_flag != DS5_DFU_RECOVERY)
		state->dfu_dev.dfu_state_flag = DS5_DFU_OPEN;
	WRITE_ONCE(state->dfu_dev.device_open_count, 1);
	file->private_data = state;
	mutex_unlock(&state->lock);
	return 0;
};

static int ds5_dfu_device_flush(struct file *file, fl_owner_t id)
{
	struct ds5 *state = file->private_data;
	int ret = 0;

	(void)id;
	mutex_lock(&state->lock);
	/* A partial block finalizes in write(). Use close as the end signal for an
	 * aligned image because userspace may split it across multiple writes.
	 */
	if (state->dfu_dev.dfu_state_flag == DS5_DFU_IN_PROGRESS) {
		if (ds5_dfu_is_d4xx(state))
			WRITE_ONCE(state->dfu_dev.download_task, current);
		ret = ds5_dfu_finalize_download(state);
		WRITE_ONCE(state->dfu_dev.download_task, NULL);
		if (ret < 0)
			ds5_dfu_clear_status(state);
	}
	if (ret)
		ds5_dfu_session_end(state);
	mutex_unlock(&state->lock);

	return ret;
}

/* Adjust sync_mode control range based on device type.
 * Must be called after ds5_mux_init() which creates the control.
 */
static void ds5_adjust_sync_mode_control(struct i2c_client *client, struct ds5 *state)
{
	u16 dev_type = 0;
	int ret;

	if (!state->ctrls.sync_mode)
		return;

	ret = ds5_read(state, DS5_DEVICE_TYPE, &dev_type);
	if (ret < 0) {
		dev_warn(&client->dev, "%s(): Failed to read device type\n", __func__);
		return;
	}

	dev_type = ds5_dev_type(state, dev_type);
	switch (dev_type) {
	case DS5_DEVICE_TYPE_D40X:
	case DS5_DEVICE_TYPE_D41X:
	case DS5_DEVICE_TYPE_D43X:
	case DS5_DEVICE_TYPE_D45X:
		/* Unified 3-value public interface (RSDEV-6449): Default/Master/External */
		__v4l2_ctrl_modify_range(state->ctrls.sync_mode,
					 0, DS5_SYNC_MODE_EXTERNAL, 0, 0);
		state->ctrls.sync_mode->qmenu = sync_mode_menu;
		dev_dbg(&client->dev, "%s(): sync mode: 0-2 (Default/Master/External)\n",
			__func__);
		break;
	case DS5_DEVICE_TYPE_D58X:
		/* D58x has no master role, so Master is skip-masked out of the menu
		 * (RSDEV-14614). The mask keeps External's FW wire value at 2. */
		__v4l2_ctrl_modify_range(state->ctrls.sync_mode,
					 0, DS5_SYNC_MODE_EXTERNAL,
					 BIT(DS5_SYNC_MODE_MASTER), 0);
		state->ctrls.sync_mode->qmenu = sync_mode_menu;
		dev_dbg(&client->dev, "%s(): sync mode: 0,2 (Default/External)\n",
			__func__);
		break;
	default:
		/* Unknown device - disable sync mode */
		dev_warn(&client->dev, "%s(): Unknown device type %d, disabling sync mode\n",
			__func__, dev_type);
		__v4l2_ctrl_modify_range(state->ctrls.sync_mode, 0, 0, 0, 0);
		break;
	}
}

static void d500_adjust_device_mode_controls(struct i2c_client *client,
					     struct ds5 *state)
{
	int ret;

	if (READ_ONCE(state->ds5_dev->cached_device_type) != DS5_DEVICE_TYPE_D58X)
		return;

	ret = d500_refresh_device_mode(state, true);
	if (ret)
		dev_warn(&client->dev,
			 "%s(): failed to read D58x device mode; 2C-only controls remain inactive (%d)\n",
			 __func__, ret);
	d500_refresh_aligned_depth_default(state);
}

/* Per-SKU adjustment of the RGB ISP controls registered in ds5_ctrl_init().
 * Must be called after ds5_mux_init() so DS5_DEVICE_TYPE is populated. The
 * controls themselves are registered unconditionally so callers do not race
 * with the FW liveness probe.
 */
static void ds5_adjust_rgb_controls(struct i2c_client *client,
				    struct ds5 *state)
{
	u16 dev_type = 0;
	int ret;

	if (!state->ctrls.ae_priority)
		return;

	ret = ds5_read(state, DS5_DEVICE_TYPE, &dev_type);
	if (ret < 0) {
		dev_warn(&client->dev, "%s(): Failed to read device type\n",
			 __func__);
		return;
	}

	dev_type = ds5_dev_type(state, dev_type);
	if (dev_type == DS5_DEVICE_TYPE_D40X) {
		/* D40X / D401 does not expose AE Priority. */
		state->ctrls.ae_priority->flags |= V4L2_CTRL_FLAG_DISABLED;
		dev_dbg(&client->dev,
			"%s(): D40X - disabling AE Priority control\n",
			__func__);
	}
}

static int ds5_v4l_init(struct i2c_client *c, struct ds5 *state)
{
	int ret;

	ret = ds5_parse_cam(c, state);
	if (ret < 0)
		return ret;

	ret = ds5_depth_init(c, state);
	if (ret < 0)
		return ret;

	ret = ds5_ir_init(c, state);
	if (ret < 0)
		goto e_depth;

	ret = ds5_rgb_init(c, state);
	if (ret < 0)
		goto e_ir;

	ret = ds5_imu_init(c, state);
	if (ret < 0)
		goto e_rgb;

	ret = ds5_mux_init(c, state);
	if (ret < 0)
		goto e_imu;

	/* Per-SKU fixups of the built-in controls, after ds5_mux_init() has
	 * registered them. A camera that published its own carries the sync
	 * mode mask and the SKU differences in the blob, so those two passes
	 * would only overwrite it. Switchable cameras can still publish
	 * controls for both modes, so check for a selector separately.
	 */
	if (!state->depth.sensor.desc_ctrls)
		ds5_adjust_sync_mode_control(c, state);
	d500_adjust_device_mode_controls(c, state);
	if (!state->rgb.sensor.desc_ctrls)
		ds5_adjust_rgb_controls(c, state);

	ret = ds5_hw_init(c, state);
	if (ret < 0)
		goto e_mux;

	ret = ds5_mux_register(c, state);
	if (ret < 0)
		goto e_mux;

	return 0;
e_mux:
	ds5_mux_remove(state);
e_imu:
	media_entity_cleanup(&state->imu.sensor.sd.entity);
e_rgb:
	media_entity_cleanup(&state->rgb.sensor.sd.entity);
e_ir:
	media_entity_cleanup(&state->ir.sensor.sd.entity);
e_depth:
	media_entity_cleanup(&state->depth.sensor.sd.entity);
	return ret;
}

static int ds5_dfu_device_release(struct inode *inode, struct file *file)
{
	struct ds5 *state = container_of(inode->i_cdev, struct ds5, dfu_dev.ds5_cdev);
	int ret = 0, retry = 10;
	mutex_lock(&state->lock);
	WRITE_ONCE(state->dfu_dev.device_open_count,
		   state->dfu_dev.device_open_count - 1);
	if (state->dfu_dev.dfu_state_flag != DS5_DFU_RECOVERY)
		state->dfu_dev.dfu_state_flag = DS5_DFU_IDLE;
	/* We disable this section as it has no effect when device in operational
	   mode and has not enough effect when device in recovery mode */
	// if (state->dfu_dev.dfu_state_flag == DS5_DFU_DONE
	// 		&& state->dfu_dev.init_v4l_f)
	// 	ds5_v4l_init(state->client, state);
	// state->dfu_dev.init_v4l_f = 0;
	if (state->dfu_dev.dfu_msg)
		devm_kfree(&state->client->dev, state->dfu_dev.dfu_msg);
	state->dfu_dev.dfu_msg = NULL;
	ret = ds5_dfu_session_end(state);
	if (ret) {
		mutex_unlock(&state->lock);
		return ret;
	}
	/* Verify communication */
	do {
		ret = ds5_read(state, DS5_FW_VERSION, &state->fw_version);
		if (ret)
			msleep_range(10);
	} while (retry-- && ret != 0 );
	if (ret) {
		dev_warn(&state->client->dev,
			"%s(): no communication with d4xx\n", __func__);
		mutex_unlock(&state->lock);
		return ret;
	}
	ret = ds5_read(state, DS5_FW_BUILD, &state->fw_build);
	mutex_unlock(&state->lock);
	return ret;
};

static const struct file_operations ds5_device_file_ops = {
	.owner = THIS_MODULE,
	.read = &ds5_dfu_device_read,
	.write = &ds5_dfu_device_write,
	.open = &ds5_dfu_device_open,
	.flush = &ds5_dfu_device_flush,
	.release = &ds5_dfu_device_release
};

struct class *g_ds5_class;
atomic_t primary_chardev = ATOMIC_INIT(0);

static int ds5_chrdev_init(struct i2c_client *c, struct ds5 *state)
{
	struct cdev *ds5_cdev = &state->dfu_dev.ds5_cdev;
	struct class **ds5_class = &state->dfu_dev.ds5_class;
#ifndef CONFIG_OF
	struct d4xx_pdata *pdata = c->dev.platform_data;
	char suffix = pdata->suffix;
#endif
	struct device *chr_dev;
	char dev_name[sizeof(DS5_DRIVER_NAME_DFU) + 8];
	dev_t *dev_num = &c->dev.devt;
	int ret;

	dev_dbg(&c->dev, "%s()\n", __func__);
	/* Request the kernel for N_MINOR devices */
	ret = alloc_chrdev_region(dev_num, 0, 1, DS5_DRIVER_NAME_DFU);
	if (ret < 0)
		return ret;

	if (!atomic_read(&primary_chardev)) {
		dev_dbg(&c->dev, "%s(): <Major, Minor>: <%d, %d>\n",
				__func__, MAJOR(*dev_num), MINOR(*dev_num));
		/* Create a class : appears at /sys/class */
#if defined(NV_CLASS_CREATE_HAS_NO_OWNER_ARG)
		/* conftest: kernel's class_create() dropped the owner arg (single-arg form).
		 * NVIDIA's L4T R39.2 (JetPack 7.2) defines this on its 6.8 kernel. */
		*ds5_class = class_create(DS5_DRIVER_NAME_CLASS);
#elif LINUX_VERSION_CODE < KERNEL_VERSION(6, 8, 0)
		*ds5_class = class_create(THIS_MODULE, DS5_DRIVER_NAME_CLASS);
#else
		*ds5_class = class_create(DS5_DRIVER_NAME_CLASS);
#endif
		dev_warn(&state->client->dev, "%s() class_create\n", __func__);
		if (IS_ERR(*ds5_class)) {
			dev_err(&c->dev, "Could not create class device\n");
			unregister_chrdev_region(0, 1);
			ret = PTR_ERR(*ds5_class);
			return ret;
		}
		g_ds5_class = *ds5_class;
	} else
		*ds5_class = g_ds5_class;
	/* Associate the cdev with a set of file_operations */
	cdev_init(ds5_cdev, &ds5_device_file_ops);
	/* Build up the current device number. To be used further */
	*dev_num = MKDEV(MAJOR(*dev_num), MINOR(*dev_num));
	/* Create a device node for this device. */
#ifndef CONFIG_OF
	if (state->aggregated)
		suffix += 4;
	snprintf(dev_name, sizeof(dev_name), "%s-%c",
		DS5_DRIVER_NAME_DFU, suffix);
#else
	snprintf (dev_name, sizeof(dev_name), "%s-%d-%04x",
			DS5_DRIVER_NAME_DFU, i2c_adapter_id(c->adapter), c->addr);
#endif
	chr_dev = device_create(*ds5_class, NULL, *dev_num, NULL, dev_name);
	if (IS_ERR(chr_dev)) {
		ret = PTR_ERR(chr_dev);
		dev_err(&c->dev, "Could not create device\n");
		class_destroy(*ds5_class);
		unregister_chrdev_region(0, 1);
		return ret;
	}
	cdev_add(ds5_cdev, *dev_num, 1);
	atomic_inc(&primary_chardev);
	return 0;
};

static int ds5_chrdev_remove(struct ds5 *state)
{
	struct class **ds5_class = &state->dfu_dev.ds5_class;
	dev_t *dev_num = &state->client->dev.devt;
	if (!ds5_class) {
		return 0;
	}
	dev_dbg(&state->client->dev, "%s()\n", __func__);
	unregister_chrdev_region(*dev_num, 1);
	device_destroy(*ds5_class, *dev_num);
	if (atomic_dec_and_test(&primary_chardev)) {
		dev_warn(&state->client->dev, "%s() class_destroy\n", __func__);
		class_destroy(*ds5_class);
	}
	return 0;
}

/* SYSFS attributes */
#ifdef CONFIG_SYSFS
static ssize_t ds5_fw_ver_show(struct device *dev,
		struct device_attribute *attr, char *buf)
{
	struct i2c_client *c = to_i2c_client(dev);
	struct ds5 *state = container_of(i2c_get_clientdata(c),
			struct ds5, mux.sd.subdev);

	ds5_read(state, DS5_FW_VERSION, &state->fw_version);
	ds5_read(state, DS5_FW_BUILD, &state->fw_build);

	return snprintf(buf, PAGE_SIZE, "D4XX Sensor: %s, Version: %d.%d.%d.%d\n",
			ds5_get_sensor_name(state),
			(state->fw_version >> 8) & 0xff, state->fw_version & 0xff,
			(state->fw_build >> 8) & 0xff, state->fw_build & 0xff);
}

static DEVICE_ATTR_RO(ds5_fw_ver);

/* Derive 'device_attribute' structure for a read register's attribute */
struct dev_ds5_reg_attribute {
	struct device_attribute attr;
	u16 reg;	// register
	u8 valid;	// validity of above data
};

/** Read DS5 register.
 * ds5_read_reg_show will actually read register from ds5 while
 * ds5_read_reg_store will store register to read
 * Example:
 * echo -n "0xc03c" >ds5_read_reg
 * Read register result:
 * cat ds5_read_reg
 * Expected:
 * reg:0xc93c, result:0x11
 */
static ssize_t ds5_read_reg_show(struct device *dev,
		struct device_attribute *attr, char *buf)
{
	u16 rbuf;
	int n;
	struct i2c_client *c = to_i2c_client(dev);
	struct ds5 *state = container_of(i2c_get_clientdata(c),
			struct ds5, mux.sd.subdev);
	struct dev_ds5_reg_attribute *ds5_rw_attr = container_of(attr,
			struct dev_ds5_reg_attribute, attr);
	if (ds5_rw_attr->valid != 1)
		return -EINVAL;
	n = ds5_read(state, ds5_rw_attr->reg, &rbuf);
	if (n)
		return n;

	n = snprintf(buf, PAGE_SIZE, "register:0x%4x, value:0x%02x\n",
			ds5_rw_attr->reg, rbuf);

	return n;
}

/** Read DS5 register - Store reg to attr struct pointer
 * ds5_read_reg_show will actually read register from ds5 while
 * ds5_read_reg_store will store module, offset and length
 */
static ssize_t ds5_read_reg_store(struct device *dev,
		struct device_attribute *attr, const char *buf, size_t count)
{
	struct dev_ds5_reg_attribute *ds5_rw_attr = container_of(attr,
			struct dev_ds5_reg_attribute, attr);
	int rc = -1;
	u32 reg;
	ds5_rw_attr->valid = 0;
	/* Decode input */
	rc = sscanf(buf, "0x%04x", &reg);
	if (rc != 1)
		return -EINVAL;
	ds5_rw_attr->reg = reg;
	ds5_rw_attr->valid = 1;
	return count;
}

#define DS5_RW_REG_ATTR(_name) \
		struct dev_ds5_reg_attribute dev_attr_##_name = { \
			__ATTR(_name, S_IRUGO | S_IWUSR, \
			ds5_read_reg_show, ds5_read_reg_store), \
			0, 0 }

static DS5_RW_REG_ATTR(ds5_read_reg);

static ssize_t ds5_write_reg_store(struct device *dev,
		struct device_attribute *attr, const char *buf, size_t count)
{
	struct i2c_client *c = to_i2c_client(dev);
	struct ds5 *state = container_of(i2c_get_clientdata(c),
			struct ds5, mux.sd.subdev);

	int rc = -1;
	u32 reg, w_val = 0;
	u16 val = -1;
	/* Decode input */
	rc = sscanf(buf, "0x%04x 0x%04x", &reg, &w_val);
	if (rc != 2)
		return -EINVAL;
	val = w_val & 0xffff;
	mutex_lock(&state->lock);
	rc = ds5_write(state, reg, val);
	mutex_unlock(&state->lock);
	return rc ? rc : count;
}

static DEVICE_ATTR_WO(ds5_write_reg);

static struct attribute *ds5_attributes[] = {
		&dev_attr_ds5_fw_ver.attr,
		&dev_attr_ds5_read_reg.attr.attr,
		&dev_attr_ds5_write_reg.attr,
		NULL
};

static const struct attribute_group ds5_attr_group = {
	.attrs = ds5_attributes,
};
#endif

static int ds5_probe(struct i2c_client *c
#if LINUX_VERSION_CODE < KERNEL_VERSION(6, 3, 0)
		, const struct i2c_device_id *id
#endif
		)
{
	struct ds5 *state = devm_kzalloc(&c->dev, sizeof(*state), GFP_KERNEL);
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 3, 0)
	const struct i2c_device_id *id = i2c_client_get_device_id(c);
#endif
	u16 rec_state;
	int ret, err = 0;
	int retry;
#ifdef CONFIG_OF
	const char *str;
	uint32_t override_addr = 0;
	struct device_node *mode0_node;
#endif
	if (!state)
		return -ENOMEM;

	mutex_init(&state->lock);

	state->client = c;

	/* Defer before SerDes setup or slot publication on a fast root. Keep
	 * the baseline stable through the entire probe. A queued speed change
	 * also delays later controls/stream transitions until probe completes.
	 */
	ds5_dfu_read_lock(&ds5_maintenance_sem);
	ds5_dfu_read_lock(&ds5_io_sem);
	ret = ds5_check_i2c_access(state, true);
	ds5_dfu_read_unlock(&ds5_io_sem);
	if (ret) {
		ds5_dfu_read_unlock(&ds5_maintenance_sem);
		return ret == -EBUSY ? -EPROBE_DEFER : ret;
	}

	dev_warn(&c->dev, "Probing driver for D4xx\n");
#ifdef CONFIG_OF
	ret = of_property_read_u32(c->dev.of_node, "override_reg", &override_addr);
	if (!ret) {
		// Override probed address
		dev_dbg(&c->dev, "Using override addr 0x%x\n", override_addr);
		c->addr = override_addr;
	}
#endif
	state->variant = ds5_variants + (id ? id->driver_data : DS5_DS5U);
#ifdef CONFIG_OF
	state->vcc = devm_regulator_get(&c->dev, "vcc");
	if (IS_ERR(state->vcc)) {
		ret = PTR_ERR(state->vcc);
		dev_warn(&c->dev, "failed %d to get vcc regulator\n", ret);
		ds5_dfu_read_unlock(&ds5_maintenance_sem);
		return ret;
	}

	if (state->vcc) {
		ret = regulator_enable(state->vcc);
		if (ret < 0) {
			dev_warn(&c->dev, "failed %d to enable the vcc regulator\n", ret);
			ds5_dfu_read_unlock(&ds5_maintenance_sem);
			return ret;
		}
	}
#endif
	state->regmap = devm_regmap_init_i2c(c, &ds5_regmap_config);
	if (IS_ERR(state->regmap)) {
		ret = PTR_ERR(state->regmap);
		dev_err(&c->dev, "regmap init failed: %d\n", ret);
		goto e_regulator;
	}

#ifdef CONFIG_VIDEO_D4XX_SERDES
	ret = ds5_serdes_setup(state);
	if (ret < 0)
		goto e_regulator;
#else
	ds5_init_global_slots_once();
	mutex_lock(&ds5_inited[0].lock);
	if (NULL == ds5_inited[0].ds5_primary) {
		ds5_init_ds5_dev(state, &ds5_inited[0]);
		dev_dbg(&c->dev, "%s(): set primary ds5 instance\n", __func__);
	}
	state->ds5_dev = &ds5_inited[0];
	mutex_unlock(&ds5_inited[0].lock);
#endif
	state->reset_ref_ds5 = atomic_read(ds5_get_reset_gen(state));

	/* Each role waits for camera startup after SerDes bring-up so the
	 * primary can finish probing before sibling roles bind.
	 */
	for (retry = 0; retry < DS5_HW_RESET_MAX_RETRIES; retry++) {
		ret = ds5_read_poll(state, DS5_FW_VERSION, &state->fw_version);
		if (!ret)
			break;
		if (retry < DS5_HW_RESET_MAX_RETRIES - 1)
			msleep(DS5_HW_RESET_POLL_INTERVAL_MS);
	}
	if (ret < 0) {
		dev_err(&c->dev,
			"%s(): cannot communicate with D4XX: %d on addr: 0x%x\n",
			__func__, ret, c->addr);
		goto e_regulator;
	}

	state->role = DS5_ROLE_ANY;
#ifdef CONFIG_OF
	ret = of_property_read_string(c->dev.of_node, "cam-type", &str);
	if (!ret && !strncmp(str, "Depth", strlen("Depth")))
		state->role = DS5_MUX_PAD_DEPTH;
	if (!ret && !strncmp(str, "Y8", strlen("Y8")))
		state->role = DS5_MUX_PAD_IR;
	if (!ret && !strncmp(str, "RGB", strlen("RGB")))
		state->role = DS5_MUX_PAD_RGB;
	if (!ret && !strncmp(str, "IMU", strlen("IMU")))
		state->role = DS5_MUX_PAD_IMU;

	mode0_node = of_get_child_by_name(state->client->dev.of_node, "mode0");
	if (mode0_node) {
		ret = of_property_read_string(mode0_node, "embedded_metadata_height", &str);
		if (!ret && !strncmp(str, "1", 1)) {
				state->metadata_enabled = 1;
		} else {
				state->metadata_enabled = 0;
		}
		of_node_put(mode0_node);
	} else if (state->role == DS5_ROLE_ANY) {
		/* No stream to take a mode from; see ds5_metadata() */
		ret = 0;
	} else {
		dev_err(&state->client->dev, "No mode0 provided\n");
		ret = -EINVAL;
		goto e_regulator;
	}

	if (ret < 0) {
		dev_err(&state->client->dev, "No embedded_metadata_height provided\n");
		goto e_regulator;
	}
	dev_dbg(&state->client->dev, "metadata_enabled = %d\n", state->metadata_enabled);
#else
	state->role = DS5_MUX_PAD_DEPTH;
#endif

	/* create DFU chardev once */
	if (ds5_serves(state, DS5_MUX_PAD_DEPTH)) {
		ret = ds5_chrdev_init(c, state);
		if (ret < 0)
			goto e_regulator;
	}

	/* Check for DFU recovery before waiting for device type: a bootloader
	 * device never serves DS5_DEVICE_TYPE (0x0310), so the wait would time
	 * out and tear down the chardev.  The DFU I2C slave *does* serve
	 * DS5_DFU_MAGIC_REG (0x5020) — check it first.
	 */
	ret = ds5_read(state, DS5_DFU_MAGIC_REG, &rec_state);
	if (!ret && rec_state == DS5_DFU_MAGIC_LSW) {
		dev_info(&c->dev, "%s(): D4XX recovery state\n", __func__);
		state->dfu_dev.dfu_state_flag = DS5_DFU_RECOVERY;
		/* Override I2C drvdata with state for use in remove function */
		i2c_set_clientdata(c, state);
#ifdef CONFIG_VIDEO_D4XX_SERDES
		if (state->ser_primary) {
			mutex_lock(&state->ds5_dev->lock);
			if (state->ds5_dev->ds5_primary == state)
				state->ds5_dev->serdes_setup_complete = true;
			mutex_unlock(&state->ds5_dev->lock);
		}
#endif
		ds5_dfu_read_unlock(&ds5_maintenance_sem);
		ds5_fast_i2c_check(state);
		return 0;
	}

	/* Verify format-discovery readiness.
	 * FW_VERSION becomes readable earlier than DS5_DEVICE_TYPE, while later
	 * probe code depends on DEVICE_TYPE to pick the correct format tables.
	 */
	ret = ds5_wait_device_type(state, &rec_state);
	if (ret < 0) {
		dev_err(&c->dev,
			"%s(): device type is not valid: %d (last val 0x%x)\n",
			__func__, ret, rec_state);
		goto e_chardev;
	}

	if (rec_state == DS5_DEVICE_TYPE_D58X) {
		mutex_lock(&state->ds5_dev->hwmc_lock);
		/* A sibling probe may have populated the PID while we waited. */
		ret = 0;
		if (!state->ds5_dev->d585_product_id)
			ret = d500_refresh_product_id_locked(state);
		mutex_unlock(&state->ds5_dev->hwmc_lock);
		if (ret)
			dev_warn(&c->dev,
				 "%s(): cannot cache D585 PID from GVD (%d)\n",
				 __func__, ret);
	}

	/* Do not use the early-return macros while holding maintenance_sem. */
	ret = ds5_read(state, DS5_FW_VERSION, &state->fw_version);
	if (!ret)
		ret = ds5_read(state, DS5_FW_BUILD, &state->fw_build);
	if (!ret) {
		dev_info(&c->dev, "D4XX Sensor: %s, firmware build: %d.%d.%d.%d\n",
				ds5_get_sensor_name(state),
				(state->fw_version >> 8) & 0xff, state->fw_version & 0xff,
				(state->fw_build >> 8) & 0xff, state->fw_build & 0xff);
		if (ds5_serves(state, DS5_MUX_PAD_DEPTH) && ds5_sync_full_slave(state))
			dev_info(&c->dev, "sync mode External Sync written as %d (Full Slave)\n",
				 DS5_SYNC_WIRE_SLAVE_FULL);

		ret = ds5_v4l_init(c, state);
	}
	if (ret < 0)
		goto e_chardev;

	/* Probe succeeded: publish this per-role instance so the post-HW-reset
	 * reload can reach its VI channel. Done last, after every failure path.
	 */
	if (state->ds5_dev) {
		enum ds5_mux_pad role;

		mutex_lock(&state->ds5_dev->lock);
		for (role = DS5_MUX_PAD_DEPTH; role < DS5_MUX_PAD_COUNT; role++)
			if (ds5_serves(state, role))
				state->ds5_dev->role_inst[role] = state;
#ifdef CONFIG_VIDEO_D4XX_SERDES
		/* Siblings may use the primary only after its entire probe succeeds. */
		if (state->ser_primary && state->ds5_dev->ds5_primary == state)
			state->ds5_dev->serdes_setup_complete = true;
#endif
		mutex_unlock(&state->ds5_dev->lock);
	}

	dev_info(&c->dev, "%s: driver version: %s\n", __func__,
		THIS_MODULE->version ? THIS_MODULE->version : "N/A");

#ifdef CONFIG_SYSFS
	/* Custom sysfs attributes */
	/* create the sysfs file group */
	err = sysfs_create_group(&state->client->dev.kobj, &ds5_attr_group);
#endif
	ds5_dfu_read_unlock(&ds5_maintenance_sem);
	ds5_fast_i2c_check(state);
	return 0;

e_chardev:
	if (state->dfu_dev.ds5_class)
		ds5_chrdev_remove(state);
e_regulator:
#ifdef CONFIG_VIDEO_D4XX_SERDES
	/* Probe failure frees state, so SerDes must release its g_ctx first. */
	ds5_serdes_cleanup(state);
#endif
	if (state->vcc)
		regulator_disable(state->vcc);
#ifdef CONFIG_VIDEO_D4XX_SERDES
#ifndef CONFIG_OF
	if (state->ser_i2c)
		i2c_unregister_device(state->ser_i2c);
	if (state->dser_i2c && !state->aggregated)
		i2c_unregister_device(state->dser_i2c);
#endif
#endif
	ds5_dfu_read_unlock(&ds5_maintenance_sem);
	return ret;
}

#if LINUX_VERSION_CODE < KERNEL_VERSION(6, 8, 12)
static int ds5_remove(struct i2c_client *c)
#else
static void ds5_remove(struct i2c_client *c)
#endif
{
	struct ds5 *state = container_of(i2c_get_clientdata(c), struct ds5, mux.sd.subdev);
	if (state && !state->mux.sd.subdev.v4l2_dev) {
		state = i2c_get_clientdata(c);
	}

	mutex_lock(&state->lock);
	ds5_dfu_session_end(state);
	mutex_unlock(&state->lock);

	/* Drop this instance from the reload registry before it is freed. */
	if (state->ds5_dev) {
		enum ds5_mux_pad role;

		ds5_free_held_pipes(state, true);
		mutex_lock(&state->ds5_dev->lock);
		for (role = DS5_MUX_PAD_DEPTH; role < DS5_MUX_PAD_COUNT; role++)
			if (state->ds5_dev->role_inst[role] == state)
				state->ds5_dev->role_inst[role] = NULL;
		mutex_unlock(&state->ds5_dev->lock);
	}

#ifdef CONFIG_VIDEO_D4XX_SERDES
	ds5_serdes_cleanup(state);
#ifndef CONFIG_OF
	if (state->ser_i2c)
		i2c_unregister_device(state->ser_i2c);
	if (state->dser_i2c && !state->aggregated)
		i2c_unregister_device(state->dser_i2c);
#endif
#endif /* CONFIG_VIDEO_D4XX_SERDES */
#ifndef CONFIG_TEGRA_CAMERA_PLATFORM
	state->role = DS5_MUX_PAD_DEPTH;
#endif
	dev_info(&c->dev, "D4XX remove %s\n",
			ds5_get_sensor_name(state));
	if (state->vcc)
		regulator_disable(state->vcc);

	if (state->mux.sd.subdev.v4l2_dev) {
#ifdef CONFIG_SYSFS
		sysfs_remove_group(&c->dev.kobj, &ds5_attr_group);
#endif
		ds5_mux_remove(state);
	}

	if (ds5_serves(state, DS5_MUX_PAD_DEPTH) && state->dfu_dev.ds5_class) {
		ds5_chrdev_remove(state);
	}

#if LINUX_VERSION_CODE < KERNEL_VERSION(6, 8, 12)
	return 0;
#endif
}

static const struct i2c_device_id ds5_id[] = {
	{ DS5_DRIVER_NAME, DS5_DS5U },
	{ DS5_DRIVER_NAME_ASR, DS5_ASR },
	{ DS5_DRIVER_NAME_AWG, DS5_AWG },
	{ },
};
MODULE_DEVICE_TABLE(i2c, ds5_id);

static const struct of_device_id d4xx_of_match[] = {
	{ .compatible = "intel,d4xx", },
	{ .compatible = "realsense,d5xx", },
	{ },
};
MODULE_DEVICE_TABLE(of, d4xx_of_match);

static struct i2c_driver ds5_i2c_driver = {
	.driver = {
		.owner = THIS_MODULE,
		.of_match_table = of_match_ptr(d4xx_of_match),
		.name = DS5_DRIVER_NAME
	},
	.probe		= ds5_probe,
	.remove		= ds5_remove,
	.id_table	= ds5_id,
};

static int __init ds5_module_init(void)
{
	int ret;

#ifdef CONFIG_VIDEO_D4XX_SERDES
	WRITE_ONCE(ds5_registering, current);
#endif
	ret = i2c_add_driver(&ds5_i2c_driver);
#ifdef CONFIG_VIDEO_D4XX_SERDES
	WRITE_ONCE(ds5_registering, NULL);
#endif
	return ret;
}

static void __exit ds5_module_exit(void)
{
#if defined(CONFIG_TEGRA_CAMERA_PLATFORM) && LINUX_VERSION_CODE < KERNEL_VERSION(6, 8, 0)
	struct ds5_dfu_status *bus, *tmp;
#endif

	i2c_del_driver(&ds5_i2c_driver);
#if defined(CONFIG_TEGRA_CAMERA_PLATFORM) && LINUX_VERSION_CODE < KERNEL_VERSION(6, 8, 0)
	ds5_fast_i2c_teardown();
	list_for_each_entry_safe(bus, tmp, &ds5_dfu_buses, list) {
		list_del(&bus->list);
		put_device(&bus->root->dev);
		kfree(bus);
	}
#endif
	ds5_desc_free_all();
}
module_init(ds5_module_init);
module_exit(ds5_module_exit);

MODULE_DESCRIPTION("RealSense D4XX and D5XX MIPI Camera Driver");
MODULE_AUTHOR("Guennadi Liakhovetski <guennadi.liakhovetski@intel.com>,\n\
				Nael Masalha <nael.masalha@intel.com>,\n\
				Alexander Gantman <alexander.gantman@intel.com>,\n\
				Emil Jahshan <emil.jahshan@intel.com>,\n\
				Xin Zhang <xin.x.zhang@intel.com>,\n\
				Qingwu Zhang <qingwu.zhang@intel.com>,\n\
				Evgeni Raikhel <evgeni.raikhel@intel.com>,\n\
				Shikun Ding <shikun.ding@intel.com>,\n\
				Dmitry Perchanov <dmitry.perchanov@intel.com>");
MODULE_LICENSE("GPL v2");
MODULE_VERSION("1.0.9.9");
