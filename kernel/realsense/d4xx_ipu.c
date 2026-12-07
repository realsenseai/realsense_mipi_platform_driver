// SPDX-License-Identifier: GPL-2.0
/*
 * d4xx_ipu.c - RealSense D4XX capture binding for Intel IPU platforms
 *
 * What the d4xx core needs from an Intel IPU platform: the camera comes from
 * ACPI behind maxim-serdes, one instance serves its four streams through the
 * streams API, and controls live on the sensor subdev nodes, since the IPU
 * video nodes carry none.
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
 */

#include <linux/device.h>
#include <linux/i2c.h>
#include <linux/jiffies.h>
#include <linux/property.h>
#include <linux/slab.h>
#include <linux/workqueue.h>
#include <media/v4l2-fwnode.h>
#include <media/v4l2-subdev.h>

#include "d4xx.h"

/* A control re-sync waits this long while the camera is mid-reset, and gives
 * up after a reset that never completes.
 */
#define DS5_IPU_REFRESH_DELAY_MS	100
#define DS5_IPU_REFRESH_MAX_TRIES	300

struct ds5_ipu {
	struct v4l2_subdev sd;
	struct ds5 *state;
	u16 num_lanes;
	struct delayed_work refresh;
	bool refreshing;
	unsigned int refresh_tries;
};

static struct ds5_ipu *ds5_ipu(struct ds5 *state)
{
	return container_of(state->mux.sd, struct ds5_ipu, sd);
}

/* No video-node ioctl to hang the re-sync on, as the Tegra VI has: run it
 * from a work item, which holds none of the locks the reload runs under.
 */
static void ds5_ipu_refresh_work(struct work_struct *work)
{
	struct ds5_ipu *ipu = container_of(to_delayed_work(work),
					   struct ds5_ipu, refresh);

	WRITE_ONCE(ipu->refreshing, true);
	ds5_ctrl_refresh(ipu->state);
	WRITE_ONCE(ipu->refreshing, false);
}

static void ds5_ipu_cancel_refresh(void *data)
{
	struct ds5_ipu *ipu = data;

	cancel_delayed_work_sync(&ipu->refresh);
}

int ds5_cap_alloc(struct ds5 *state)
{
	struct device *dev = &state->client->dev;
	struct ds5_ipu *ipu = devm_kzalloc(dev, sizeof(*ipu), GFP_KERNEL);

	if (!ipu)
		return -ENOMEM;
	ipu->state = state;
	ipu->num_lanes = 2;
	INIT_DELAYED_WORK(&ipu->refresh, ds5_ipu_refresh_work);
	state->mux.sd = &ipu->sd;
	v4l2_set_subdevdata(state->mux.sd, state);
	return 0;
}

/* i2c-atr gives the client the camera's own address on its link adapter. */
void ds5_cap_client_addr(struct ds5 *state)
{
}

/* The camera's MIPI TX lane count, from its endpoint (ACPI mipi-img-data-lanes). */
static u16 ds5_ipu_parse_lanes(struct ds5 *state)
{
	struct v4l2_fwnode_endpoint ep = { .bus_type = V4L2_MBUS_CSI2_DPHY };
	struct device *dev = &state->client->dev;
	struct fwnode_handle *fw;
	u16 lanes = ds5_ipu(state)->num_lanes;

	fw = fwnode_graph_get_next_endpoint(dev_fwnode(dev), NULL);
	if (!fw) {
		dev_warn(dev, "no endpoint, assuming %u lanes\n", lanes);
		return lanes;
	}
	if (!v4l2_fwnode_endpoint_parse(fw, &ep) && ep.bus.mipi_csi2.num_data_lanes)
		lanes = ep.bus.mipi_csi2.num_data_lanes;
	else
		dev_warn(dev, "no data lanes on the endpoint, assuming %u\n", lanes);
	fwnode_handle_put(fw);
	return lanes;
}

/* One instance per camera: the ACPI node pins no stream. */
int ds5_cap_parse(struct ds5 *state)
{
	state->role = DS5_ROLE_ANY;
	ds5_ipu(state)->num_lanes = ds5_ipu_parse_lanes(state);
	dev_dbg(&state->client->dev, "%u MIPI lanes\n", ds5_ipu(state)->num_lanes);
	return 0;
}

/* The IPU shows no controls on its video nodes; nothing to merge. The cancel
 * also covers a camera whose mux never registered, which skips cleanup, and
 * is devm-released before the ds5_dev the work reaches, allocated earlier.
 */
int ds5_cap_mux_init(struct ds5 *state)
{
	return devm_add_action_or_reset(&state->client->dev,
					ds5_ipu_cancel_refresh, ds5_ipu(state));
}

void ds5_cap_mux_cleanup(struct ds5 *state)
{
	cancel_delayed_work_sync(&ds5_ipu(state)->refresh);
}

u16 ds5_cap_num_lanes(struct ds5 *state)
{
	return ds5_ipu(state)->num_lanes;
}

void ds5_cap_set_mode_prop(struct ds5 *state, int idx)
{
}

/* The IPU video nodes keep no copy of the sensor's format list. */
void ds5_cap_mark_fmts_dirty(struct ds5 *state)
{
}

/* A mark from inside the re-sync is its own retry: the camera is mid-reset. */
void ds5_cap_mark_ctrls_dirty(struct ds5 *state)
{
	struct ds5_ipu *ipu = ds5_ipu(state);

	if (!READ_ONCE(ipu->refreshing)) {
		ipu->refresh_tries = 0;
	} else if (++ipu->refresh_tries > DS5_IPU_REFRESH_MAX_TRIES) {
		dev_warn(&state->client->dev,
			 "camera not back from reset, controls not re-synced\n");
		return;
	}
	schedule_delayed_work(&ipu->refresh,
			      msecs_to_jiffies(DS5_IPU_REFRESH_DELAY_MS));
}

long ds5_cap_mux_command(struct v4l2_subdev *sd, unsigned int cmd, void *arg)
{
	return -ENOIOCTLCMD;
}
