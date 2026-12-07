/* SPDX-License-Identifier: GPL-2.0 */
/*
 * d4xx.h - RealSense D4XX camera driver, internal definitions
 *
 * Shared by the core (d4xx_main.c, d4xx_desc.c), its link backend
 * (d4xx_serdes_direct.c) and its capture binding (d4xx_tegra.c); not a UAPI or
 * cross-module header. Carries no SerDes or capture-engine header.
 *
 * Copyright (c) 2026, RealSense, Inc.  All rights reserved.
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

#ifndef __D4XX_H__
#define __D4XX_H__

/* Only what the declarations below need; each .c includes what its code uses. */
#include <linux/atomic.h>	/* atomic_t in struct ds5_dev */
#include <linux/cdev.h>		/* struct cdev in struct ds5_dfu_dev */
#include <linux/delay.h>	/* usleep_range() in ds5_msleep_range() */
#include <linux/mutex.h>
#include <linux/types.h>
#include <media/media-entity.h>
#include <media/v4l2-ctrls.h>
#include <media/v4l2-mediabus.h>
#include <media/v4l2-subdev.h>

/* Held only as pointers below; each is defined by the file that owns it. */
struct class;
struct device;
struct i2c_adapter;
struct i2c_client;
struct regmap;
struct regulator;
struct dser_interface;
struct ser_interface;
struct dser_control;
struct ds5_link;
struct ds5_variant;

/* MIPI CSI-2 data types the camera sends. */
#define DS5_CSI2_DT_EMBED	0x12
#define DS5_CSI2_DT_YUV420_8	0x18
#define DS5_CSI2_DT_YUV422_8	0x1E
#define DS5_CSI2_DT_RGB_888	0x24
#define DS5_CSI2_DT_RAW_8	0x2A
#define DS5_CSI2_DT_RAW_16	0x2E

/* Intel's userspace (mc-setup.sh, librealsense) tells depth from colour by a
 * MEDIA_BUS_FMT_FIXED entry listed first, the same Z16 as the UYVY8_1X16 one.
 */
#ifdef CONFIG_VIDEO_D4XX_DEPTH_FIXED
#define DS5_DEPTH_FIXED		1
#else
#define DS5_DEPTH_FIXED		0
#endif

/* Camera slots: up to 4 deserializers with 4 cameras each. */
#define DS5_MAX_CAMERAS		16

#define PIPE_NOT_CONFIGURED	-1

#define D585_2C_PROTO_PID		0x0C07
#define D585_3C_PROTO_PID		0x0C08

#include "d4xx_desc.h"

/* HWMC control size; HWMC_RW reserves its final u32 for the response length. */
#define DS5_HWMC_BUFFER_SIZE	1024

/* FW stream ids, and the format descriptor's stream_id wire values: this is
 * how d4xx_desc.c maps a parsed table onto a node.
 */
#define DS5_STREAM_DEPTH		0x0
#define DS5_STREAM_RGB			0x1
#define DS5_STREAM_IMU			0x2
#define DS5_STREAM_IR			0x4

/* The driver's private control class: camera class, offset 0x4000. Needed
 * by d4xx_desc.c to assign a published control's CID and by d4xx_main.c for
 * its own allocations.
 */
#define DS5_CAMERA_CID_BASE	(V4L2_CTRL_CLASS_CAMERA | 0x4000)
#define DS5_CAMERA_CID_HW_RESET	(DS5_CAMERA_CID_BASE + 33)	/* the one wrapped HWMC opcode */
/* The two whose payload the driver's own arms size (ds5_desc_wrapped_opcodes). */
#define DS5_CAMERA_CID_ERB		(DS5_CAMERA_CID_BASE + 13)
#define DS5_CAMERA_CID_EWB		(DS5_CAMERA_CID_BASE + 14)
/* Driver-owned raw passthroughs: no record may claim them. */
#define DS5_CAMERA_CID_HWMC		(DS5_CAMERA_CID_BASE + 15)
#define DS5_CAMERA_CID_HWMC_RW		(DS5_CAMERA_CID_BASE + 32)

enum ds5_mux_pad {
	DS5_MUX_PAD_EXTERNAL,
	DS5_MUX_PAD_DEPTH,
	DS5_MUX_PAD_RGB,
	DS5_MUX_PAD_IR,
	DS5_MUX_PAD_IMU,
	DS5_MUX_PAD_COUNT,
};

/* As an instance's role: DT pinned no stream, so it serves all of them.
 * Distinct from 0, which a role holds until probe has read the DT.
 */
#define DS5_ROLE_ANY	DS5_MUX_PAD_COUNT

enum dfu_fw_state {
	appIDLE                = 0x0000,
	appDETACH              = 0x0001,
	dfuIDLE                = 0x0002,
	dfuDNLOAD_SYNC         = 0x0003,
	dfuDNBUSY              = 0x0004,
	dfuDNLOAD_IDLE         = 0x0005,
	dfuMANIFEST_SYNC       = 0x0006,
	dfuMANIFEST            = 0x0007,
	dfuMANIFEST_WAIT_RESET = 0x0008,
	dfuUPLOAD_IDLE         = 0x0009,
	dfuERROR               = 0x000a
};

enum dfu_state {
	DS5_DFU_IDLE = 0,
	DS5_DFU_RECOVERY,
	DS5_DFU_OPEN,
	DS5_DFU_IN_PROGRESS,
	DS5_DFU_DONE,
	DS5_DFU_ERROR
};

struct ds5_ctrls {
	struct v4l2_ctrl_handler handler;
	struct v4l2_ctrl_handler handler_depth;
	struct v4l2_ctrl_handler handler_rgb;
	struct v4l2_ctrl_handler handler_y8;
	struct v4l2_ctrl_handler handler_imu;
	struct {
		struct v4l2_ctrl *log;
		struct v4l2_ctrl *fw_version;
		struct v4l2_ctrl *gvd;
		struct v4l2_ctrl *get_depth_calib;
		struct v4l2_ctrl *set_depth_calib;
		struct v4l2_ctrl *get_coeff_calib;
		struct v4l2_ctrl *set_coeff_calib;
		struct v4l2_ctrl *ae_roi_get;
		struct v4l2_ctrl *ae_roi_set;
		struct v4l2_ctrl *ae_setpoint_get;
		struct v4l2_ctrl *ae_setpoint_set;
		struct v4l2_ctrl *ae_mode;
		struct v4l2_ctrl *erb;
		struct v4l2_ctrl *ewb;
		struct v4l2_ctrl *hwmc;
		struct v4l2_ctrl *laser_power;
		struct v4l2_ctrl *manual_laser_power;
		struct v4l2_ctrl *auto_exp;
		struct v4l2_ctrl *exposure;
		/* in DS5 manual gain only works with manual exposure */
		struct v4l2_ctrl *gain;
		struct v4l2_ctrl *link_freq;
		struct v4l2_ctrl *query_sub_stream;
		struct v4l2_ctrl *set_sub_stream;
		struct v4l2_ctrl *sync_mode;
		struct v4l2_ctrl *device_mode;
		struct v4l2_ctrl *dual_rgb_ae_policy;
		struct v4l2_ctrl *passive_depth;
		struct v4l2_ctrl *minz;
		struct v4l2_ctrl *aligned_depth;
		/* RGB-only ISP controls. Only ae_priority needs a stored
		 * pointer because it must be disabled per-SKU after probe
		 * (D40X/D401 does not support it). The remaining controls
		 * are owned by the V4L2 handler and looked up by CID at dispatch.
		 */
		struct v4l2_ctrl *ae_priority;
	};
};

struct ds5_resolution {
	u16 width;
	u16 height;
	u8 n_framerates;
	const u16 *framerates;
};

struct ds5_format {
	unsigned int n_resolutions;
	const struct ds5_resolution *resolutions;
	u32 mbus_code;
	u8 data_type;		/* Source format DT programmed into HKR. */
	u8 override_data_type;	/* Non-zero CSI packet DT override on the wire. */
};

struct ds5_sensor {
	struct v4l2_subdev sd;
	struct media_pad pad;
	struct v4l2_mbus_framefmt format;
	u16 mux_pad;
	struct {
		const struct ds5_format *format;
		const struct ds5_resolution *resolution;
		u16 framerate;
	} config;
	bool streaming;
	const struct ds5_format *formats;
	unsigned int n_formats;
	/* The camera's published controls for this stream, resolved by
	 * d4xx_desc.c; NULL when the descriptor carries none and the built-in
	 * set registers instead. Module-lifetime, like formats.
	 */
	const struct ds5_desc_ctrl *desc_ctrls;
	unsigned int n_desc_ctrls;
	int pipe_id;
	/* Serializer re-arm can remain pending after the DES pipe is released. */
	bool ser_stop_pending;
	u16 pipe_data_type1;
	u16 pipe_data_type2;
	u32 pipe_vc_id;
	u16 cached_dt_value;
	u16 cached_md_value;
	u16 cached_override_value;
	u16 cached_fps_value;
	u16 cached_width_value;
	u16 cached_height_value;
	/* Each sensor has its own control handler, even within one ds5 instance.
	 * Save its completed SET response independently for subsequent GETs.
	 * All response fields are guarded by the camera's hwmc_lock.
	 */
	u8 hwmc_rw_response[DS5_HWMC_BUFFER_SIZE - sizeof(u32)];
	u16 hwmc_rw_response_len;
	int hwmc_rw_response_gen;
	bool hwmc_rw_response_valid;
};

/* DFU I2C state of one physical bus: original speed and active sessions. */
struct ds5_dfu_status {
	struct list_head list;
	struct i2c_adapter *root;
	unsigned int users;
	int normal_rate;
	bool fast_plus;
	bool fault;
	/* Pin the endpoints actually prepared, independent of probe/DFU state. */
	unsigned int num_links;
	struct {
		struct device *ser_dev, *dser_dev;
		const struct ser_interface *ser_ops;
		const struct dser_interface *dser_ops;
		u32 link;
	} links[DS5_MAX_CAMERAS];
};

struct ds5_dfu_dev {
	struct cdev ds5_cdev;
	struct class *ds5_class;
	int device_open_count;
	enum dfu_state dfu_state_flag;
	enum dfu_fw_state manifest_state;
	bool manifest_complete;
	unsigned char *dfu_msg;
	u16 msg_write_once;
	// unsigned char init_v4l_f; // need refactoring
};

struct ds5 {
	struct { struct ds5_sensor sensor; } depth;
	struct { struct ds5_sensor sensor; } ir;
	struct { struct ds5_sensor sensor; } rgb;
	struct { struct ds5_sensor sensor; } imu;
	struct {
		/* Owned by the capture binding, which may wrap it. */
		struct v4l2_subdev *sd;
		struct media_pad pads[DS5_MUX_PAD_COUNT];
		struct ds5_sensor *last_set;
	} mux;
	struct ds5_ctrls ctrls;
	struct ds5_dfu_dev dfu_dev;
	bool power;
	struct i2c_client *client;
	/* All below pointers are used for writing, cannot be const */
	struct mutex lock;
	struct regmap *regmap;
	struct regulator *vcc;
	const struct ds5_variant *variant;
	/* The stream DT cam-type pins this instance to, else DS5_ROLE_ANY. */
	enum ds5_mux_pad role;
	bool metadata_enabled;
	int aggregated;
	int reset_ref_ds5;
	u16 fw_version;
	u16 fw_build;
	/* D58x camera behind a PIXEL-mode deserializer - requires strict
	 * Scheduling and data sizes in HKR side */
	bool d58x_pixel_mode;
	/* NULL when the camera is not behind a SerDes link. */
	const struct ds5_link_ops *link_ops;
	struct ds5_link *link;
	struct ds5_dev *ds5_dev; /* pointer to DS5 device struct */
};

struct ds5_dev {
	/* Shared by all sensor roles; protected by ds5_io_sem. */
	struct ds5_dfu_status *dfu_status;
	struct mutex lock;
	/* One HW-monitor engine is shared by every subdevice of a camera. */
	struct mutex hwmc_lock;

	/*
	* Per-camera reset generation counter.
	* Incremented whenever the camera undergoes a HW reset,
	*  either from its own instance or a sibling's instance.
	* Each instance stores the last seen generation count
	*  and compares it on each access to detect if a reset has occurred
	*  and invalidates its own state if so.
	*/
	atomic_t reset_gen;

	/* Cached device type from post-reset device-type polling.
	* During probe the first instance resets the camera, causing DS5_DEVICE_TYPE
	* to temporarily return 0. The reset path polls until the register is valid
	* and stores the result here so that all four probe instances (and any
	* post-reset code path) can use the confirmed value even if the register
	* read still returns 0.
	*/
	u16 cached_device_type;
	u16 d585_product_id;

	/* Camera-resident format descriptor, parsed once per camera. Written
	 * under lock before any subdev registers; the tables it points at live
	 * until module exit, so stream-time readers need no lock.
	 */
	struct ds5_desc *desc;
	enum ds5_desc_state desc_state;

	/* Timestamp (jiffies) of last completed HW reset.
	* Used to enforce DS5_HW_RESET_COOLDOWN_MS between consecutive resets
	* and prevent GMSL link degradation from rapid reset cycles.
	*/
	unsigned long last_reset_jiffies;

 	/* The link backend's deserializer slot. */
	struct dser_control *dser_control;

	/* Cold-bring-up flush request for this camera's GMSL link: the first
	 * stream on a link the deser already served for another camera wedges
	 * (VI discards every frame) until a one-shot. Guarded by lock. */
	bool link_flush_pending;

	/* Pointer to the primary DS5 struct */
	struct ds5 *ds5_primary;
	bool serdes_setup_complete;
	int configured_device_mode;
	int active_device_mode;
	bool device_mode_valid;

	bool depth_streaming;
	bool ir_streaming;
	bool rgb_streaming;
	bool imu_streaming;

	/* Per-role probe instances (indexed by DS5_MUX_PAD_*); the post-reset
	 * reload uses them to reach every node's channel. Guarded by lock.
	 */
	struct ds5 *role_inst[DS5_MUX_PAD_COUNT];
};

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

static inline void ds5_msleep_range(unsigned int delay_base)
{
	usleep_range(delay_base * 1000, delay_base * 1000 + 500);
}

/* How the core drives a camera's GMSL link: the core decides when, a backend
 * carries it out. An absent op is a capability that backend lacks.
 */
struct ds5_link_ops {
	/* Probe: assigns state->ds5_dev. teardown also undoes a failed setup. */
	int (*setup)(struct ds5 *state);
	void (*teardown)(struct ds5 *state);
	/* The instance that set up this camera's serializer. */
	bool (*is_primary)(struct ds5 *state);
	bool (*d58x_pixel_mode)(struct ds5 *state);

	/* Deserializer-side VC of the stream @role. */
	u16 (*stream_vc)(struct ds5 *state, enum ds5_mux_pad role);
	/* Build this stream's pipe; @md_vc is the VC the camera tags metadata with. */
	int (*stream_config)(struct ds5 *state, struct ds5_sensor *sensor,
			     enum ds5_mux_pad role, u16 data_type1,
			     u16 data_type2, u16 *md_vc,
			     bool *ser_pipe_setup_attempted);
	int (*release_pipe)(struct ds5 *state, struct ds5_sensor *sensor,
			    bool reset_oneshot);
	int (*stream_stop)(struct ds5 *state, struct ds5_sensor *sensor,
			   u16 vc_id, bool reset_oneshot);
	/* A start that failed after stream_config may have armed the serializer. */
	void (*stream_abort)(struct ds5 *state, struct ds5_sensor *sensor,
			     u16 vc_id, bool ser_pipe_setup_attempted);
	/* Flush the link's line buffer; false if the deserializer keeps none.
	 * Only on an idle link: it truncates in-flight frames.
	 */
	bool (*flush_link)(struct ds5 *state);
	void (*retrigger)(struct ds5 *state);

	/* HW reset of a camera that power-cycles its serializer. recover returns
	 * 1 if @force is false and the control path is intact, else the result.
	 */
	bool (*can_recover)(struct ds5 *primary);
	int (*recover)(struct ds5 *primary, bool force);
	int (*set_external_sync)(struct ds5 *state, bool enable);

	/* DFU at Fast-mode Plus. lock/unlock freeze the camera topology. */
	bool (*fast_plus_capable)(struct ds5 *state);
	void (*lock)(struct ds5 *state);
	void (*unlock)(struct ds5 *state);
	int (*dfu_prepare)(struct ds5_dfu_status *bus);
	int (*dfu_restore)(struct ds5_dfu_status *bus);
	bool (*dfu_admits)(struct ds5_dfu_status *bus, struct ds5 *state);
};

extern const struct ds5_link_ops ds5_serdes_direct_ops;

/* d4xx_main.c, used by the link backend */
void ds5_init_ds5_dev(struct ds5 *state, struct ds5_dev *ds5_dev);
struct i2c_adapter *ds5_get_i2c_root_adapter(struct ds5 *state);
bool ds5_dfu_fast_plus_capable(struct ds5 *state);
/* ds5_io_sem: shared by camera and serializer transfers, exclusive for a
 * link outage or a bus clock change.
 */
void ds5_io_read_lock(void);
void ds5_io_read_unlock(void);
void ds5_io_write_lock(void);
void ds5_io_write_unlock(void);

/* d4xx_main.c, used by the capture binding */
void ds5_ctrl_refresh(struct ds5 *state);

/* The capture binding (d4xx_tegra.c); a build links exactly one. */
int ds5_cap_alloc(struct ds5 *state);
void ds5_cap_client_addr(struct ds5 *state);
int ds5_cap_parse(struct ds5 *state);
int ds5_cap_mux_init(struct ds5 *state);
void ds5_cap_mux_cleanup(struct ds5 *state);
u16 ds5_cap_num_lanes(struct ds5 *state);
void ds5_cap_set_mode_prop(struct ds5 *state, int idx);
void ds5_cap_mark_fmts_dirty(struct ds5 *state);
void ds5_cap_mark_ctrls_dirty(struct ds5 *state);
long ds5_cap_mux_command(struct v4l2_subdev *sd, unsigned int cmd, void *arg);

/* d4xx_main.c, used by d4xx_desc.c */
int ds5_raw_read(struct ds5 *state, u16 reg, void *val, size_t val_len);
/* Per-SKU built-in format tables: the fallback when the camera serves no
 * descriptor. Defined after the static tables it selects from.
 */
void ds5_apply_builtin_tables(struct ds5 *state, u16 dev_type);

#endif /* __D4XX_H__ */
