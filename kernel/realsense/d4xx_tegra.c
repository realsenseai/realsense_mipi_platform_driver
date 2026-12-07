// SPDX-License-Identifier: GPL-2.0
/*
 * d4xx_tegra.c - RealSense D4XX capture binding for NVIDIA Tegra VI
 *
 * What the d4xx core needs from the capture platform: the camera's device-tree
 * node, the mux subdev's registration with camera_common and the Tegra VI, and
 * the VI's dirty marks for a format or control set that changed at runtime.
 *
 * Copyright (c) 2017-2023, INTEL CORPORATION.  All rights reserved.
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

#include <linux/i2c.h>
#include <linux/of.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/version.h>
#include <media/v4l2-ctrls.h>
#include <media/v4l2-subdev.h>
#ifdef CONFIG_TEGRA_CAMERA_PLATFORM
#include <media/camera_common.h>
#include <media/mc_common.h>	/* tegra_channel_mark_*_dirty() */
#endif

#include "d4xx.h"

#ifdef CONFIG_TEGRA_CAMERA_PLATFORM
static struct camera_common_data *ds5_s_data(struct ds5 *state)
{
	return container_of(state->mux.sd, struct camera_common_data, subdev);
}
#endif

/* The VI finds camera_common_data from the I2C client, so on Tegra the mux
 * subdev lives inside it. Allocated first in probe: remove() reaches the
 * instance through it, mux set up or not.
 */
int ds5_cap_alloc(struct ds5 *state)
{
	struct device *dev = &state->client->dev;
#ifdef CONFIG_TEGRA_CAMERA_PLATFORM
	struct camera_common_data *s_data =
		devm_kzalloc(dev, sizeof(*s_data), GFP_KERNEL);

	if (!s_data)
		return -ENOMEM;
	state->mux.sd = &s_data->subdev;
#else
	state->mux.sd = devm_kzalloc(dev, sizeof(*state->mux.sd), GFP_KERNEL);
	if (!state->mux.sd)
		return -ENOMEM;
#endif
	v4l2_set_subdevdata(state->mux.sd, state);
	return 0;
}

void ds5_cap_client_addr(struct ds5 *state)
{
#ifdef CONFIG_OF
	struct i2c_client *c = state->client;
	uint32_t override_addr = 0;
	int ret;

	ret = of_property_read_u32(c->dev.of_node, "override_reg", &override_addr);
	if (!ret) {
		// Override probed address
		dev_dbg(&c->dev, "Using override addr 0x%x\n", override_addr);
		c->addr = override_addr;
	}
#endif
}

/* The stream DT pins this instance to, and whether its metadata is captured. */
int ds5_cap_parse(struct ds5 *state)
{
#ifdef CONFIG_OF
	struct i2c_client *c = state->client;
	struct device_node *mode0_node;
	const char *str;
	int ret;

	state->role = DS5_ROLE_ANY;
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
		return -EINVAL;
	}

	if (ret < 0) {
		dev_err(&state->client->dev, "No embedded_metadata_height provided\n");
		return ret;
	}
	dev_dbg(&state->client->dev, "metadata_enabled = %d\n", state->metadata_enabled);
#else
	state->role = DS5_MUX_PAD_DEPTH;
#endif
	return 0;
}

/* The VI shows the mux handler on the video node: merge the role sensor's
 * controls into it, then register the mux with camera_common.
 */
int ds5_cap_mux_init(struct ds5 *state)
{
#ifdef CONFIG_TEGRA_CAMERA_PLATFORM
	struct i2c_client *c = state->client;
	int ret;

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

	ds5_s_data(state)->dev = &c->dev;
	ret = camera_common_initialize(ds5_s_data(state), "d4xx");
	if (ret) {
		dev_err(&c->dev, "Failed to initialize d4xx.\n");
		return ret;
	}
#endif
	return 0;
}

void ds5_cap_mux_cleanup(struct ds5 *state)
{
#ifdef CONFIG_TEGRA_CAMERA_PLATFORM
	camera_common_cleanup(ds5_s_data(state));
#endif
}

/* Deserializer-to-SoC lane count, which the camera's own TX is set to. */
u16 ds5_cap_num_lanes(struct ds5 *state)
{
#ifdef CONFIG_TEGRA_CAMERA_PLATFORM
	return ds5_s_data(state)->numlanes;
#else
	return 2;
#endif
}

void ds5_cap_set_mode_prop(struct ds5 *state, int idx)
{
#ifdef CONFIG_TEGRA_CAMERA_PLATFORM
	ds5_s_data(state)->mode_prop_idx = idx;
#endif
}

/* Mark this node's VI format list stale (lock-free) so the VI rebuilds it on the
 * next format ioctl. A direct refresh would deadlock - the reload runs in the
 * reset node's s_ctrl under the video_lock the rebuild needs.
 */
void ds5_cap_mark_fmts_dirty(struct ds5 *state)
{
#ifdef CONFIG_TEGRA_CAMERA_PLATFORM
	struct v4l2_subdev *sd = state->mux.sd;
	struct tegra_channel *chan = v4l2_get_subdev_hostdata(sd);

	if (chan)
		tegra_channel_mark_fmts_dirty(chan);
	else
		dev_warn(&state->client->dev, "%s(): %s has no VI channel\n",
			 __func__, sd->name);
#endif
}

/* Marking stays lock-free during reset. The next control ioctl refreshes
 * subdev handlers under video_lock, before taking control handler locks.
 */
void ds5_cap_mark_ctrls_dirty(struct ds5 *state)
{
#ifdef CONFIG_TEGRA_CAMERA_PLATFORM
	struct tegra_channel *chan = v4l2_get_subdev_hostdata(state->mux.sd);

	if (chan)
		tegra_channel_mark_ctrls_dirty(chan);
#endif
}

/* The VI asks for a control re-sync before the next control ioctl. */
long ds5_cap_mux_command(struct v4l2_subdev *sd, unsigned int cmd, void *arg)
{
#ifdef CONFIG_TEGRA_CAMERA_PLATFORM
	if (cmd == TEGRA_CHANNEL_CMD_REFRESH_CTRLS) {
		ds5_ctrl_refresh(v4l2_get_subdevdata(sd));
		return 0;
	}
#endif
	return -ENOIOCTLCMD;
}
