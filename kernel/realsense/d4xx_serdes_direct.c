// SPDX-License-Identifier: GPL-2.0
/*
 * d4xx_serdes_direct.c - RealSense D4XX direct SerDes link backend
 *
 * The d4xx core drives the GMSL link through struct ds5_link_ops. This backend
 * carries those ops out by calling our max9295/max9296/max96712/max96717/
 * max96724 drivers directly, over the dser_interface/ser_interface tables.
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

#include <linux/delay.h>
#include <linux/device.h>
#include <linux/i2c.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/of_device.h>
#include <linux/slab.h>

#include "d4xx.h"

#ifdef CONFIG_VIDEO_D4XX_SERDES
#include <media/max9295.h>
#include <media/max9296.h>
#include <media/max96712.h>
#include <media/max96717.h>
#include <media/max96724.h>

/* One d4xx instance's view of its GMSL link. */
struct ds5_link {
	struct gmsl_link_ctx g_ctx;
	/* GMSL link this camera is wired to. From the serializer node's
	 * "maxim,gmsl-link-id"; no longer derivable from dst_vc once a
	 * deserializer remaps virtual channels. */
	u32 gmsl_link;
	struct device *ser_dev;
	struct device *dser_dev;
	struct i2c_client *ser_i2c;
	struct i2c_client *dser_i2c;
	const struct dser_interface *dser_ops;
	const struct ser_interface *ser_ops;
	bool ser_primary; /* true for the first instance per serializer (first stream of a specific camera) */
	bool dser_primary; /* true for the first instance per deserializer (first camera of a specific dser) */
	bool ser_paired;
	bool dser_registered;
	bool ser_control_setup;
	bool dser_control_setup;
};

#define DS5_SERDES_STARTUP_TIMEOUT_MS 2000
#define DS5_SERDES_STARTUP_RETRY_DELAY_MS 100

#define DS5_MAX_STREAMS	4
#define DS5_MAX_GMSL_LINKS	4
/* No "maxim,gmsl-link-id" on the serializer node: derive it the old way. */
#define DS5_GMSL_LINK_UNSET	0xFFFFFFFFu

/* Deserializer interface structure for abstraction */
struct dser_interface {
	int (*set_i2c_fast_plus_mode)(struct device *dev, u32 link, bool enable);
	/* Pipeline management. */
	int (*get_available_pipe_id)(struct device *dev, int vc_id);
	/* Reverse the link's VC map: Optional - NULL on
	 * deserializers that do not remap */
	int (*get_ser_vc_id)(struct device *dev, u32 link, u32 dser_vc);
	/* Allocate/return a sticky multi-VC pipe for a link. Used for MAX96717
	 * serializers, which funnel all of a camera's VCs through one pipe.
	 * Optional - NULL if the deserializer has no multi-VC support. */
	int (*get_multi_vc_pipe_id)(struct device *dev, u32 link);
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


/* max96717 MFPs that receive the external sync */
#define SER_SYNC_MFP_NONE		(-1)
#define D585_PROTO_SYNC_MFP		0	/* HKR GP_40 */
#define D585_SYNC_MFP_A			3	/* HKR GP_52 */
#define D585_SYNC_MFP_B			4	/* HKR GP_75 */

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


/* MAX9296 deserializer interface implementation */
static const struct dser_interface max9296_interface = {
	.get_available_pipe_id = max9296_get_available_pipe_id,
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

static const struct dser_interface max96724_interface = {
	.set_i2c_fast_plus_mode = max96724_set_i2c_fast_plus_mode,
	.get_available_pipe_id = max96724_get_available_pipe_id,
	.get_ser_vc_id = max96724_get_ser_vc_id,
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
/* Max96717 only has one pipe, and its ID is 2 */
#define MAX96717_PIPE_ID 2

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
		    !ds5_dfu_fast_plus_capable(peer))
			continue;
		slot = bus->num_links++;
		bus->links[slot].ser_dev = get_device(peer->link->ser_dev);
		bus->links[slot].dser_dev = get_device(peer->link->dser_dev);
		bus->links[slot].ser_ops = peer->link->ser_ops;
		bus->links[slot].dser_ops = peer->link->dser_ops;
		bus->links[slot].link = peer->link->gmsl_link;
		ret = peer->link->ser_ops->set_i2c_fast_plus_mode(peer->link->ser_dev, true);
		if (!ret)
			ret = peer->link->dser_ops->set_i2c_fast_plus_mode(peer->link->dser_dev,
								 peer->link->gmsl_link, true);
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

/*
 * Resolve the serializer pipe id for the current SerDes topology.
 *
 * The ser_pipe_id mapping depends both on the serializer and deserializer identity:
 *   - MAX96717 serializer:       ser_pipe_id = 2 (fixed)
 *   - MAX9295 + MAX96712/MAX96724 dser: ser_pipe_id = ser_vc_id
 *   - MAX9295 + MAX9296 dser:    ser_pipe_id = dser_pipe_id
 */
static int serdes_get_ser_pipe_id(struct ds5 *state, int dser_pipe_id,
				  int ser_vc_id)
{
	if (state->link->ser_ops == &max96717_interface)
		return MAX96717_PIPE_ID;

	/* MAX9295 serializer: mapping depends on the deserializer */
	if (state->link->dser_ops == &max96712_interface ||
	    state->link->dser_ops == &max96724_interface)
		return ser_vc_id;

	/* MAX9295 + MAX9296 deserializer */
	return dser_pipe_id;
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
	int ser_pipe_id = serdes_get_ser_pipe_id(state, pipe_id, ser_vc_id);

	mutex_lock(&serdes_lock__);
	ret |= state->link->dser_ops->bind_ser_to_dser_pipe(state->link->dser_dev, pipe_id, ser_pipe_id,
				state->link->gmsl_link);
	dev_dbg(&state->client->dev,
			"set ser pipe %d, dser pipe %d, data_type1: 0x%x, data_type2: 0x%x, link: %u, ser_vc_id: %u, vc_id: %u\n",
			ser_pipe_id, pipe_id, data_type1, data_type2, state->link->gmsl_link,
			ser_vc_id, vc_id);
	/* A failed set_pipe may still arm the VC. Keep this attempt across
	 * retries so a later allocation error cannot skip its cleanup. */
	*ser_pipe_setup_attempted = true;
	ret |= state->link->dser_ops->set_pipe(state->link->dser_dev, pipe_id,
				data_type1, data_type2, state->link->gmsl_link, ser_vc_id);
	mutex_unlock(&serdes_lock__);
	/* The serializer is reached over the link, which a one-shot drops (RSDSO-21053). */
	ds5_io_read_lock();
	ret |= state->link->ser_ops->set_pipe(state->link->ser_dev, ser_pipe_id,
				data_type1, data_type2, ser_vc_id);
	ds5_io_read_unlock();
	if (ret)
		dev_warn(&state->client->dev,
			 "failed to set pipe %d, data_type1: 0x%x, data_type2: 0x%x, vc_id: %u\n",
			 pipe_id, data_type1, data_type2, vc_id);

	return ret;
}

static int ds5_release_pipe_for_reconfigure(struct ds5 *state,
					    struct ds5_sensor *sensor)
{
	int ret;

	if (sensor->pipe_id < 0)
		return 0;
	mutex_lock(&serdes_lock__);
	ret = state->link->dser_ops->release_pipe(state->link->dser_dev, sensor->pipe_id);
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
	if (!state->link->dser_ops->reset_oneshot_link)
		return false;
	ds5_io_write_lock();
	state->link->dser_ops->reset_oneshot_link(state->link->dser_dev, state->link->gmsl_link);
	ds5_io_write_unlock();
	return true;
}

static int ds5_set_ser_esync_tunneling(struct ds5 *state, bool enable)
{
	int ret;
	u32 fps = 0;

	if (!state || !state->link->ser_dev)
		return -EINVAL;
	if (state->link->dser_ops != &max96712_interface
	    && state->link->dser_ops != &max96724_interface
	   )
		return 0;

	dev_dbg(&state->client->dev,
		"%s(): serializer ESYNC %s requested\n",
		__func__, enable ? "enable" : "disable");

	if (state->link->ser_ops->set_sync_mfps) {
		u16 pid = state->ds5_dev ?
			  READ_ONCE(state->ds5_dev->d585_product_id) : 0;
		bool proto = pid == D585_2C_PROTO_PID || pid == D585_3C_PROTO_PID;

		ret = state->link->ser_ops->set_sync_mfps(state->link->ser_dev,
				proto ? D585_PROTO_SYNC_MFP : D585_SYNC_MFP_A,
				proto ? SER_SYNC_MFP_NONE : D585_SYNC_MFP_B);
		if (ret)
			return ret;
	}

	if (enable)
		ret = state->link->ser_ops->enable_gpio_tunneling(state->link->ser_dev);
	else
		ret = state->link->ser_ops->disable_gpio_tunneling(state->link->ser_dev);

	if (!ret && state->link->dser_ops->setup_fsync) {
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
			state->link->dser_ops->setup_fsync(state->link->dser_dev,
						     state->link->gmsl_link, fps) :
			state->link->dser_ops->disable_fsync(state->link->dser_dev,
						       state->link->gmsl_link);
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
}

/* Restore a D585 prototype's serializer alias and control tunnel.
 * Caller holds serdes_lock__. */
static int __ds5_d585_serdes_recover(struct ds5 *primary)
{
	int ret;

	ret = primary->link->ser_ops->reset_control(primary->link->ser_dev);
	if (!ret)
		ret = primary->link->dser_ops->recover_link(primary->link->dser_dev,
						      primary->link->ser_dev,
						      primary->link->gmsl_link);
	if (!ret)
		ret = primary->link->ser_ops->setup_control(primary->link->ser_dev);
	if (!ret)
		ret = primary->link->ser_ops->init_settings(primary->link->ser_dev);
	return ret;
}

/* 1 if the translation is intact, else the recovery result. Under one lock,
 * so a sibling's recover_link() link isolation cannot fake a lost check.
 * @force skips the check: an intact translation does not undo a failed
 * init_settings(). */
static int ds5_d585_serdes_retry(struct ds5 *primary, bool force)
{
	const struct ser_interface *ops = primary->link->ser_ops;
	int ret;

	mutex_lock(&serdes_lock__);
	if (!force && ops->check_control &&
	    !ops->check_control(primary->link->ser_dev))
		ret = 1;
	else
		ret = __ds5_d585_serdes_recover(primary);
	mutex_unlock(&serdes_lock__);
	return ret;
}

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

	if (!state->link->ser_primary)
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
	if (state->link->ser_control_setup) {
		state->link->ser_ops->reset_control(state->link->ser_dev);
		state->link->ser_control_setup = false;
	}
	if (state->link->ser_paired) {
		ret = state->link->ser_ops->sdev_unpair(state->link->ser_dev, state->link->g_ctx.s_dev);
		if (ret)
			dev_warn(dev, "serializer unpair failed: %d\n", ret);
		state->link->ser_paired = false;
	}
	if (state->link->dser_control_setup) {
		state->link->dser_ops->reset_control(state->link->dser_dev, state->link->g_ctx.s_dev);
		state->link->dser_control_setup = false;
	}
	if (state->link->dser_registered) {
		ret = state->link->dser_ops->sdev_unregister(state->link->dser_dev, state->link->g_ctx.s_dev);
		if (ret)
			dev_warn(dev, "deserializer unregister failed: %d\n", ret);
		state->link->dser_registered = false;
	}
	mutex_lock(&serdes_lock__);
	power_off = ds5_release_slot_locked(state);
	mutex_unlock(&serdes_lock__);
	if (power_off)
		state->link->dser_ops->power_off(state->link->dser_dev);
	mutex_lock(&serdes_lock__);
	if (dser_control && --dser_control->teardown_users == 0 &&
	    dser_control->users == 0)
		dser_control->dser_dev = NULL;
	mutex_unlock(&serdes_lock__);
}

static int ds5_setup_and_link(struct ds5 *state)
{
	int i;
	int err = 0;
	struct device *dev = &state->client->dev;

	mutex_lock(&serdes_lock__);
	ds5_init_global_slots_once();
	state->ds5_dev = NULL;
	state->link->ser_primary = false;
	state->link->dser_primary = false;
	/* A retiring DES stays reserved until its final hardware operation ends. */
	for (i = 0; i < MAX_DSER_NUM; i++) {
		if (dser_inited[i].dser_dev == state->link->dser_dev &&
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
			ds5_inited[i].ds5_primary->link->ser_dev == state->link->ser_dev;
		ready = ds5_inited[i].serdes_setup_complete;
		mutex_unlock(&ds5_inited[i].lock);
		if (match) { /* Same camera, different stream instance. */
			if (!ready) {
				err = -EPROBE_DEFER;
				goto out_unlock;
			}
			state->link->ser_primary = false;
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
				state->link->ser_primary = true;
				/* Look for matching deserializer */
				state->ds5_dev->dser_control = NULL;
				for (j = 0; j < MAX_DSER_NUM; j++) {
					if (dser_inited[j].dser_dev == state->link->dser_dev)
						state->ds5_dev->dser_control = &dser_inited[j];
					if (state->ds5_dev->dser_control)
						break;
				}
				if (NULL == state->ds5_dev->dser_control) {
				/* Setup and link new deserializer */
					for (j = 0; j < MAX_DSER_NUM; j++) {
						if (NULL == dser_inited[j].dser_dev) {
							dser_inited[j].dser_dev = state->link->dser_dev;
							state->ds5_dev->dser_control = &dser_inited[j];
							state->link->dser_primary = true;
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
					dev_info(dev, "Deserializer %s linked\n", dev_name(state->link->dser_dev));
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

	state->link->g_ctx.sdev_reg = state->client->addr;

	err = of_property_read_u32(node, "def-addr",
					&state->link->g_ctx.sdev_def);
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
	err = of_property_read_u32(ser_node, "reg", &state->link->g_ctx.ser_reg);
	dev_dbg(dev,  "serializer reg: 0x%x\n", state->link->g_ctx.ser_reg);
	if (err < 0) {
		dev_err(dev, "serializer reg not found\n");
		goto error;
	}

	/* The GMSL link is a static board fact stated on the serializer node. */
	if (of_property_read_u32(ser_node, "maxim,gmsl-link-id", &state->link->gmsl_link))
		state->link->gmsl_link = DS5_GMSL_LINK_UNSET;
	else if (state->link->gmsl_link >= DS5_MAX_GMSL_LINKS) {
		dev_err(dev, "illegal maxim,gmsl-link-id %u\n", state->link->gmsl_link);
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

	state->link->ser_dev = &ser_i2c->dev;
	/* Initialize serializer interface. Match by name prefix so device-tree
	 * nodes with link suffixes (e.g. max9295_a, max9295_b) are recognized. */
	if (!strncmp(ser_node->name, "max9295", strlen("max9295"))) {
		state->link->ser_ops = &max9295_interface;
	} else if (!strncmp(ser_node->name, "max96717", strlen("max96717"))) {
		state->link->ser_ops = &max96717_interface;
	} else {
		dev_err(dev, "%s: Unsupported serializer = %s\n", __func__, ser_node->name);
		err = -ENODEV;
		goto error;
	}
	dev_info(dev, "Using serializer %s\n", state->link->ser_ops->name);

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

	state->link->dser_dev = &dser_i2c->dev;
	/* Initialize deserializer interface. Match by name prefix so device-tree
	 * nodes with suffixes (e.g. max96712_a) are recognized. */
	if (!strncmp(dser_node->name, "max9296", strlen("max9296"))) {
		state->link->dser_ops = &max9296_interface;
	} else if (!strncmp(dser_node->name, "max96712", strlen("max96712"))) {
		state->link->dser_ops = &max96712_interface;
	} else if (!strncmp(dser_node->name, "max96724",
			    strlen("max96724"))) {
		state->link->dser_ops = &max96724_interface;
	} else {
		dev_err(dev, "%s: Unsupported deserializer = %s\n", __func__, dser_node->name);
		/* Should not be used, this is just to make sure we don't have NULL pointers */
		state->link->dser_ops = &max9296_interface;
		err = -ENODEV;
		goto error;
	}
	dev_info(dev, "Using deserializer %s\n", state->link->dser_ops->name);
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
	state->link->g_ctx.dst_csi_port =
		(!strcmp(str_value, "a")) ? GMSL_CSI_PORT_A : GMSL_CSI_PORT_B;

	err = of_property_read_string(gmsl, "src-csi-port", &str_value);
	if (err < 0) {
		dev_err(dev, "No src-csi-port found\n");
		goto error;
	}
	state->link->g_ctx.src_csi_port =
		(!strcmp(str_value, "a")) ? GMSL_CSI_PORT_A : GMSL_CSI_PORT_B;

	err = of_property_read_string(gmsl, "csi-mode", &str_value);
	if (err < 0) {
		dev_err(dev, "No csi-mode found\n");
		goto error;
	}

	if (!strcmp(str_value, "1x4")) {
		state->link->g_ctx.csi_mode = GMSL_CSI_1X4_MODE;
	} else if (!strcmp(str_value, "2x4")) {
		state->link->g_ctx.csi_mode = GMSL_CSI_2X4_MODE;
	} else if (!strcmp(str_value, "4x2")) {
		state->link->g_ctx.csi_mode = GMSL_CSI_4X2_MODE;
	} else if (!strcmp(str_value, "2x2")) {
		state->link->g_ctx.csi_mode = GMSL_CSI_2X2_MODE;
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
	state->link->g_ctx.serdes_csi_link =
		(!strcmp(str_value, "a")) ?
			GMSL_SERDES_CSI_LINK_A : GMSL_SERDES_CSI_LINK_B;

	err = of_property_read_u32(gmsl, "st-vc", &value);
	if (err < 0) {
		dev_err(dev, "No st-vc info\n");
		goto error;
	}
	state->link->g_ctx.st_vc = value;

	err = of_property_read_u32(gmsl, "vc-id", &value);
	if (err < 0) {
		dev_err(dev, "No vc-id info\n");
		goto error;
	}
	state->link->g_ctx.dst_vc = value;

	/* Overlays predating maxim,gmsl-link-id encode the link in vc-id. */
	if (state->link->gmsl_link == DS5_GMSL_LINK_UNSET) {
		state->link->gmsl_link = state->link->g_ctx.dst_vc / DS5_MAX_STREAMS;
		dev_warn(dev, "no maxim,gmsl-link-id, using link %u from vc-id %u\n",
			 state->link->gmsl_link, state->link->g_ctx.dst_vc);
	}

	err = of_property_read_u32(gmsl, "num-lanes", &value);
	if (err < 0) {
		dev_err(dev, "No num-lanes info\n");
		goto error;
	}
	state->link->g_ctx.num_csi_lanes = value;
	state->link->g_ctx.s_dev = dev;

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
	state->link->ser_i2c = i2c_new_client_device(adapter, &i2c_info_ser);

	i2c_info_des.addr = pdata->subdev_info[0].board_info.addr; //0x48, 0x4a, 0x68, 0x6a

	/* look for already registered max9296, use same context if found */
	mutex_lock(&serdes_lock__);
	ds5_init_global_slots_once();
	for (i = 0; i < MAX_DS5_NUM; i++) {
		struct ds5 *primary;

		mutex_lock(&ds5_inited[i].lock);
		primary = ds5_inited[i].ds5_primary;
		if (primary && primary->link->dser_i2c) {
			dev_info(dev, "MAX9296 found device on %d@0x%x\n",
				primary->link->dser_i2c->adapter->nr, primary->link->dser_i2c->addr);
			if (bus == primary->link->dser_i2c->adapter->nr
				&& primary->link->dser_i2c->addr == i2c_info_des.addr) {
				dev_info(dev, "MAX9296 AGGREGATION found device on 0x%x\n", i2c_info_des.addr);
				state->link->dser_i2c = primary->link->dser_i2c;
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

	if (!state->link->dser_i2c)
		state->link->dser_i2c = i2c_new_client_device(adapter, &i2c_info_des);

	if (state->link->ser_i2c == NULL) {
		err = -EPROBE_DEFER;
		dev_err(dev, "missing serializer client\n");
		goto error;
	}
	if (state->link->ser_i2c->dev.driver == NULL) {
		err = -EPROBE_DEFER;
		dev_err(dev, "missing serializer driver\n");
		goto error;
	}
	if (state->link->dser_i2c == NULL) {
		err = -EPROBE_DEFER;
		dev_err(dev, "missing deserializer client\n");
		goto error;
	}
	if (state->link->dser_i2c->dev.driver == NULL) {
		err = -EPROBE_DEFER;
		dev_err(dev, "missing deserializer driver\n");
		goto error;
	}

	// reg

	state->link->g_ctx.sdev_reg = state->client->addr;
	state->link->g_ctx.sdev_def = 0x10;// def-addr TODO: configurable
	// Address reassignment for d4xx-a 0x10->0x12
	dev_info(dev, "Address reassignment for %s-%c 0x%x->0x%x\n",
		pdata->subdev_info[0].board_info.type, suffix,
		state->link->g_ctx.sdev_def, state->link->g_ctx.sdev_reg);
	//0x42, 0x44, 0x62, 0x64
	state->link->g_ctx.ser_reg = pdata->subdev_info[0].ser_alias;
	dev_info(dev,  "serializer: i2c-%d@0x%x\n",
		state->link->ser_i2c->adapter->nr, state->link->g_ctx.ser_reg);

	if (err < 0) {
		dev_err(dev, "serializer reg not found\n");
		goto error;
	}

	state->link->ser_dev = &state->link->ser_i2c->dev;
	/* Initialize serializer interface (max9295 is the only supported ser) */
	state->link->ser_ops = &max9295_interface;

	dev_info(dev,  "deserializer: i2c-%d@0x%x\n",
		state->link->dser_i2c->adapter->nr, state->link->dser_i2c->addr);


	state->link->dser_dev = &state->link->dser_i2c->dev;
	/* Initialize deserializer interface */
	state->link->dser_ops = &max9296_interface;

	/* populate g_ctx from pdata */
	state->link->g_ctx.dst_csi_port = GMSL_CSI_PORT_A;
	state->link->g_ctx.src_csi_port = GMSL_CSI_PORT_B;
	state->link->g_ctx.csi_mode = GMSL_CSI_1X4_MODE;
	if (state->aggregated) { // aggregation
		dev_info(dev,  "configure GMSL port B\n");
		state->link->g_ctx.serdes_csi_link = GMSL_SERDES_CSI_LINK_B;
	} else {
		dev_info(dev,  "configure GMSL port A\n");
		state->link->g_ctx.serdes_csi_link = GMSL_SERDES_CSI_LINK_A;
	}
	state->link->g_ctx.st_vc = 0;
	state->link->g_ctx.dst_vc = 0;
	state->link->gmsl_link = 0;

	state->link->g_ctx.num_csi_lanes = 2;
	state->link->g_ctx.s_dev = dev;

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

	if (!state || !state->link->ser_dev || !state->link->dser_dev || !state->client)
		return -EINVAL;

	dev = &state->client->dev;

	mutex_lock(&serdes_lock__);

	if (state->link->dser_primary) {
		state->link->dser_ops->power_off(state->link->dser_dev);
		/* For now no separate power on required for serializer device */
		err = state->link->dser_ops->power_on(state->link->dser_dev);
		if (err)
			goto error;
		state->ds5_dev->dser_control->powered = true;
		/* Allow deserializer to stabilize after power cycle before I2C access.
		 * With REGCACHE_NONE the first register write goes straight to I2C;
		 * if the chip is still booting after XCLR deassert the write fails.
		 */
		msleep(600);
		if (state->link->ser_ops == &max96717_interface) {
			/* Longer boot time for max96717 based products */
			msleep(600);
		}

		dev_dbg(dev, "Setup SERDES addressing and control pipeline\n");
		/* setup serdes addressing and control pipeline */
		err = state->link->dser_ops->setup_link(state->link->dser_dev, &state->client->dev);
		if (err) {
			dev_err(dev, "gmsl deserializer link config failed\n");
			goto error;
		}
		msleep(100);
	}

	attempts = (DS5_SERDES_STARTUP_TIMEOUT_MS +
		DS5_SERDES_STARTUP_RETRY_DELAY_MS - 1) /
		DS5_SERDES_STARTUP_RETRY_DELAY_MS;
	for (retry = 0; retry < attempts; retry++) {
		err = state->link->ser_ops->setup_control(state->link->ser_dev);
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
	state->link->ser_control_setup = true;

	/* Reference-counted backends acquire control once per physical camera. */
	if (state->link->dser_primary || state->link->dser_ops != &max96712_interface) {
		des_err = state->link->dser_ops->setup_control(state->link->dser_dev, &state->client->dev);
		if (des_err) {
			dev_err(dev, "gmsl deserializer setup failed\n");
			err = des_err;
		} else {
			state->link->dser_control_setup = true;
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
	if (!state->link->ser_primary) {
		dev_info(&c->dev, "peer instance, skipping SERDES setup\n");
		return 0;
	}

	/* Pair sensor to serializer dev */
	ret = state->link->ser_ops->sdev_pair(state->link->ser_dev, &state->link->g_ctx);
	if (ret) {
		dev_err(&c->dev, "gmsl ser pairing failed\n");
		goto serdes_setup_end;
	}
	state->link->ser_paired = true;

	/* Register sensor to deserializer dev */
	ret = state->link->dser_ops->sdev_register(state->link->dser_dev, &state->link->g_ctx);
	if (ret) {
		dev_err(&c->dev, "gmsl deserializer register failed\n");
		goto serdes_setup_end;
	}
	state->link->dser_registered = true;

	ret = ds5_gmsl_serdes_setup(state);
	if (ret) {
		dev_err(&c->dev, "%s gmsl serdes setup failed\n", __func__);
		goto serdes_setup_end;
	}

	ret = state->link->ser_ops->init_settings(state->link->ser_dev);
	if (ret) {
		dev_warn(&c->dev, "%s, failed to init %s settings\n",
			__func__, state->link->ser_ops->name);
		goto serdes_setup_end;
	}

	if (state->link->dser_primary) {
		ret = state->link->dser_ops->init_settings(state->link->dser_dev);
		if (ret) {
			dev_warn(&c->dev, "%s, failed to init %s settings\n",
				__func__, state->link->dser_ops->name);
			goto serdes_setup_end;
		}
	}

serdes_setup_end:
	if (ret)
		ds5_serdes_cleanup(state);

	return ret;
}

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
	mutex_lock(&serdes_lock__);
	if (sensor->pipe_id >= 0) {
		sensor->ser_stop_pending = state->link->ser_ops->stream_stop != NULL;
		ret = state->link->dser_ops->release_pipe(state->link->dser_dev, sensor->pipe_id);
		if (ret < 0) {
			/* A partial release can disable the pipe; rebuild it on retry. */
			sensor->pipe_data_type1 = 0;
			sensor->pipe_data_type2 = 0;
			sensor->pipe_vc_id = 0xFFFF;
			dev_warn(&state->client->dev, "release pipe %d failed: %d\n",
				 sensor->pipe_id, ret);
		} else {
			sensor->pipe_id = PIPE_NOT_CONFIGURED;
		}
	}
	if (reset_oneshot && ds5_role(state, sensor) == DS5_MUX_PAD_IR &&
	    state->ir.sensor.config.format->data_type == GMSL_CSI_DT_RGB_888 &&
	    !ds5_reset_oneshot_link(state))
		state->link->dser_ops->reset_oneshot(state->link->dser_dev);
	mutex_unlock(&serdes_lock__);
	return ret;
}

/* Release host SerDes resources and retry any pending serializer stop. */
static int ds5_stop_serdes(struct ds5 *state, struct ds5_sensor *sensor, u16 vc_id,
			   bool reset_oneshot)
{
	int ret = 0;
	int err;

	if (sensor->pipe_id < 0 && !sensor->ser_stop_pending && !reset_oneshot)
		return 0;
	ret = ds5_release_dser_pipe(state, sensor, reset_oneshot);

	if (sensor->ser_stop_pending) {
		int ser_vc_id = state->link->dser_ops->get_ser_vc_id ?
			state->link->dser_ops->get_ser_vc_id(state->link->dser_dev,
						    state->link->gmsl_link, vc_id) :
			(int)vc_id;

		if (ser_vc_id < 0) {
			err = ser_vc_id;
		} else {
			/* The serializer is reached over the link (RSDSO-21053). */
			ds5_io_read_lock();
			err = state->link->ser_ops->stream_stop(state->link->ser_dev, ser_vc_id);
			ds5_io_read_unlock();
		}
		if (err < 0)
			dev_warn(&state->client->dev, "serializer stream %u stop failed: %d\n",
				 vc_id, err);
		else
			sensor->ser_stop_pending = false;
		if (!ret)
			ret = err;
	}
	ds5_msleep_range(100);
	return ret;
}

static_assert(MAX_DS5_NUM == DS5_MAX_CAMERAS, "DFU link table sized by DS5_MAX_CAMERAS");

static int ds5_serdes_direct_setup(struct ds5 *state)
{
	state->link = devm_kzalloc(&state->client->dev, sizeof(*state->link),
				   GFP_KERNEL);
	if (!state->link)
		return -ENOMEM;
	return ds5_serdes_setup(state);
}

static void ds5_serdes_direct_teardown(struct ds5 *state)
{
	if (!state->link)
		return;
	ds5_serdes_cleanup(state);
#ifndef CONFIG_OF
	if (state->link->ser_i2c)
		i2c_unregister_device(state->link->ser_i2c);
	if (state->link->dser_i2c && !state->aggregated)
		i2c_unregister_device(state->link->dser_i2c);
#endif
}

static bool ds5_serdes_direct_is_primary(struct ds5 *state)
{
	return state->link->ser_primary;
}

/* D58x on a MAX96712 deserializer runs the serdes link in PIXEL mode. */
static bool ds5_serdes_direct_d58x_pixel_mode(struct ds5 *state)
{
	return state->link->dser_ops == &max96712_interface;
}

/* DT's vc-id on a node pinned to one stream; one serving every stream counts
 * up from it in stream order.
 */
static u16 ds5_serdes_direct_stream_vc(struct ds5 *state, enum ds5_mux_pad role)
{
	if (state->role != DS5_ROLE_ANY)
		return state->link->g_ctx.dst_vc;
	return state->link->g_ctx.dst_vc + role - DS5_MUX_PAD_DEPTH;
}

/* (Re)build this stream's deserializer pipe when its DTs or VC changed, and
 * return the serializer-side VC the camera tags its metadata with.
 */
static int ds5_serdes_direct_stream_config(struct ds5 *state,
					 struct ds5_sensor *sensor,
					 enum ds5_mux_pad role, u16 data_type1,
					 u16 data_type2, u16 *md_vc,
					 bool *ser_pipe_setup_attempted)
{
	bool is_calib = (role == DS5_MUX_PAD_IR && (data_type1 == GMSL_CSI_DT_RGB_888));
	int ser_vc_id, pipe_id;
	u16 vc_id;
	int ret;

	vc_id = ds5_serdes_direct_stream_vc(state, role);
	/* vc_id is the deserializer-side VC, from DT and used by the VI graph.
	 * The serializer and the camera's own registers speak the serializer VC,
	 * which only the deserializer's remap table can resolve. */
	ser_vc_id = state->link->dser_ops->get_ser_vc_id ?
		state->link->dser_ops->get_ser_vc_id(state->link->dser_dev, state->link->gmsl_link, vc_id) :
		(int)vc_id;
	if (ser_vc_id < 0) {
		dev_err(&state->client->dev, "no serializer VC for link %u dser vc %u\n",
			state->link->gmsl_link, vc_id);
		return ser_vc_id;
	}
	*md_vc = ser_vc_id;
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
		/*
		 * A MAX96717 serializer funnels all of a camera's streams through
		 * a single serializer pipe carrying multiple VCs, so the
		 * deserializer must dedicate one sticky pipe to this camera's link
		 * and reuse it for every stream. All other serializers (MAX9295)
		 * keep allocating a fresh deserializer pipe per stream.
		 */
		if (state->link->ser_ops == &max96717_interface &&
		    state->link->dser_ops->get_multi_vc_pipe_id)
			pipe_id =
				state->link->dser_ops->get_multi_vc_pipe_id(state->link->dser_dev,
								      state->link->gmsl_link);
		else
			pipe_id =
				state->link->dser_ops->get_available_pipe_id(state->link->dser_dev, (int)vc_id);
		mutex_unlock(&serdes_lock__);
		if (pipe_id < 0) {
			/* Cache an allocated ID or the sentinel, never an errno:
			 * same-format retries must allocate and configure again. */
			sensor->pipe_id = PIPE_NOT_CONFIGURED;
			dev_err(&state->client->dev, "No free pipe in %s\n",state->link->dser_ops->name);
			return -ENOSR;
		}
		sensor->pipe_id = pipe_id;
		ret = ds5_setup_pipeline(state, data_type1, data_type2,
					 sensor->pipe_id, vc_id, ser_vc_id,
					 ser_pipe_setup_attempted);
		// reset data path when switching to Y12I
		if (is_calib) {
			mutex_lock(&serdes_lock__);
			if (!ds5_reset_oneshot_link(state))
				state->link->dser_ops->reset_oneshot(state->link->dser_dev);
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
	return 0;
}

/* ds5_stop_serdes() handles a retained pipe. A previous setup attempt still
 * needs cleanup if allocation lost the pipe ID.
 */
static void ds5_serdes_direct_stream_abort(struct ds5 *state,
					 struct ds5_sensor *sensor, u16 vc_id,
					 bool ser_pipe_setup_attempted)
{
	if (ser_pipe_setup_attempted && sensor->pipe_id < 0 &&
	    state->link->ser_ops->stream_stop)
		sensor->ser_stop_pending = true;
	ds5_stop_serdes(state, sensor, vc_id, false);
}

static void ds5_serdes_direct_retrigger(struct ds5 *state)
{
	if (state->link->dser_ops->retrigger_datapath)
		state->link->dser_ops->retrigger_datapath(state->link->dser_dev);
}

static bool ds5_serdes_direct_can_recover(struct ds5 *primary)
{
	return primary->link->dser_ops->recover_link != NULL;
}

static int ds5_serdes_direct_set_external_sync(struct ds5 *state, bool enable)
{
	return ds5_set_ser_esync_tunneling(state, enable);
}

static bool ds5_serdes_direct_fast_plus_capable(struct ds5 *state)
{
	return state->link && state->link->ser_ops && state->link->dser_ops &&
	       state->link->ser_ops->set_i2c_fast_plus_mode &&
	       state->link->dser_ops->set_i2c_fast_plus_mode;
}

static void ds5_serdes_direct_lock(struct ds5 *state)
{
	mutex_lock(&serdes_lock__);
}

static void ds5_serdes_direct_unlock(struct ds5 *state)
{
	mutex_unlock(&serdes_lock__);
}

/* Admission follows the prepared link, not the changing DFU state. */
static bool ds5_serdes_direct_dfu_admits(struct ds5_dfu_status *bus,
				       struct ds5 *state)
{
	unsigned int i;

	for (i = 0; i < bus->num_links; i++)
		if (bus->links[i].ser_dev == state->link->ser_dev &&
		    bus->links[i].dser_dev == state->link->dser_dev &&
		    bus->links[i].link == state->link->gmsl_link)
			return true;
	return false;
}

const struct ds5_link_ops ds5_serdes_direct_ops = {
	.setup			= ds5_serdes_direct_setup,
	.teardown		= ds5_serdes_direct_teardown,
	.is_primary		= ds5_serdes_direct_is_primary,
	.d58x_pixel_mode	= ds5_serdes_direct_d58x_pixel_mode,
	.stream_vc		= ds5_serdes_direct_stream_vc,
	.stream_config		= ds5_serdes_direct_stream_config,
	.release_pipe		= ds5_release_dser_pipe,
	.stream_stop		= ds5_stop_serdes,
	.stream_abort		= ds5_serdes_direct_stream_abort,
	.flush_link		= ds5_reset_oneshot_link,
	.retrigger		= ds5_serdes_direct_retrigger,
	.can_recover		= ds5_serdes_direct_can_recover,
	.recover		= ds5_d585_serdes_retry,
	.set_external_sync	= ds5_serdes_direct_set_external_sync,
	.fast_plus_capable	= ds5_serdes_direct_fast_plus_capable,
	.lock			= ds5_serdes_direct_lock,
	.unlock			= ds5_serdes_direct_unlock,
	.dfu_prepare		= d5xx_prepare_root_links,
	.dfu_restore		= d5xx_restore_root_links,
	.dfu_admits		= ds5_serdes_direct_dfu_admits,
};

#endif /* CONFIG_VIDEO_D4XX_SERDES */
