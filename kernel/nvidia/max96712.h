/*
 * Copyright (c) 2018-2025, NVIDIA Corporation.  All rights reserved.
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

/**
 * @file
 * <b>MAX96712 API: For Maxim Integrated MAX96712 deserializer</b>
 *
 * @b Description: Defines elements used to set up and use a
 *  Maxim Integrated MAX96712 deserializer.
 */

#ifndef __MAX96712_H__
#define __MAX96712_H__

#include <linux/types.h>
#include <media/gmsl-link.h>
/**
 * \defgroup max96712 MAX96712 deserializer driver
 *
 * Controls the MAX96712 deserializer module.
 *
 * @ingroup serdes_group
 * @{
 */

int max96712_get_available_pipe_id(struct device *dev, int vc_id);
/**
 * @brief  Returns the multi-VC pipe dedicated to a GMSL link, allocating one on
 * first request. Used for MAX96717 serializers, which route all of a camera's
 * virtual channels through a single pipe. The pipe is sticky for the driver's
 * lifetime and is never freed by max96712_release_pipe().
 *
 * @param  [in]  dev   The deserializer device handle.
 * @param  [in]  link  GMSL link index of the requesting camera.
 *
 * @return  pipe id (>= 0) on success, negative error code otherwise.
 */
int max96712_get_multi_vc_pipe_id(struct device *dev, u32 link);
/**
 * @brief  Configure a deserializer pipe. vc_id is the serializer virtual
 * channel; the outgoing CSI virtual channel comes from the link's
 * "maxim,linkN-vc-remap" table. A link with no table gets a unity map (only
 * usable as-is on a single-link deserializer); a link with one maps exactly
 * the VCs it lists and rejects the rest.
 */
int max96712_set_pipe(struct device *dev, int pipe_id, u8 data_type1,
		     u8 data_type2, u32 link, u32 vc_id);
/**
 * @brief  Returns the serializer virtual channel that the link presents
 * as deserializer VC dser_vc, per "maxim,linkN-vc-remap".
 *
 * @return  serializer VC (>= 0) on success, negative error code if unmapped.
 */
int max96712_get_ser_vc_id(struct device *dev, u32 link, u32 dser_vc);
int max96712_release_pipe(struct device *dev, int pipe_id);
void max96712_reset_oneshot(struct device *dev);
/* RSDEV-12608: flush one GMSL link's pixel line buffer after a camera HW reset;
 * called per-link from d4xx's ds5_hw_reset_with_recovery(). */
void max96712_reset_oneshot_link(struct device *dev, u32 link);
/* RSDEV-16879: 1 while the pipe receives video, 0 if not, negative on error. */
int max96712_get_pipe_video_lock(struct device *dev, int pipe_id);
int max96712_setup_link(struct device *dev, struct device *s_dev);
int max96712_recover_link(struct device *dev, struct device *ser_dev, u32 link);
int max96712_setup_control(struct device *dev, struct device *s_dev);
int max96712_reset_control(struct device *dev, struct device *s_dev);
int max96712_sdev_register(struct device *dev, struct gmsl_link_ctx *g_ctx);
int max96712_sdev_unregister(struct device *dev, struct device *s_dev);
int max96712_power_on(struct device *dev);
void max96712_power_off(struct device *dev);
int max96712_init_settings(struct device *dev);
/**
 * @brief  Slaves one GMSL link to the MAX96712 internal FSYNC generator.
 *
 * Programs the deserializer as the FSYNC master and broadcasts the generated
 * sync signal over the GMSL GPIO channel the serializers listen on, so no host
 * sync signal has to reach the board. The generator is one per deserializer
 * and feeds every link, so the first link to ask sets the rate and later links
 * join it. A no-op on a board whose device tree sets "maxim,fsync-from-mfp",
 * which feeds the signal in on an MFP pin instead.
 *
 * @param  [in]  dev          The deserializer device handle.
 * @param  [in]  link         GMSL link to slave to the generator.
 * @param  [in]  fps          Desired frame-sync rate in Hz.
 *
 * @return  0 for success, or negative error code.
 */
int max96712_setup_fsync(struct device *dev, u32 link, u32 fps);

/**
 * @brief  Releases one GMSL link from the internal FSYNC generator.
 *
 * Stops the generator once no link is slaved to it any more, so a camera
 * leaving External sync keeps the trigger running for its siblings.
 *
 * @param  [in]  dev          The deserializer device handle.
 * @param  [in]  link         GMSL link to release.
 *
 * @return  0 for success, or negative error code.
 */
int max96712_disable_fsync(struct device *dev, u32 link);
/* Caller selects a confirmed D585; false restores saved MST_BT. */
int max96712_set_i2c_fast_plus_mode(struct device *dev, u32 link, bool enable);
/**
 * @brief  Maps dserializer to serializer pipe id
 *
 * @param [in]  dev             The deserializer device handle.
 * @param [in]  dser_pipe_id    Deserializer pipe id.
 * @param [in]  ser_pipe_id     Serializer pipe id.
 * @param [in]  link            GMSL link the serializer pipe lives on.
 */
int max96712_bind_ser_to_dser_pipe(struct device *dev, int dser_pipe_id, int ser_pipe_id,
								   u32 link);

#endif  /* __MAX96712_H__ */
