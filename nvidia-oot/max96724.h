/* SPDX-License-Identifier: GPL-2.0 */
/*
 * max96724.h - MAX96724 GMSL2 Quad Deserializer driver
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

/**
 * @file
 * <b>MAX96724 API: For Analog Devices MAX96724 GMSL2 quad deserializer</b>
 *
 * @b Description: Defines elements used to set up and use an
 *  Analog Devices MAX96724 quad GMSL2 deserializer in Tunnel Mode or, with
 *  the adi,pixel-mode DT property, in Pixel Mode (one of the four video
 *  pipes per MAX9295 stream, or per MAX96717 camera).
 */

#ifndef __MAX96724_H__
#define __MAX96724_H__

#include <linux/types.h>
#include <media/gmsl-link.h>

/**
 * \defgroup max96724 MAX96724 deserializer driver
 *
 * Controls the MAX96724 quad GMSL2 deserializer module.
 *
 * @ingroup serdes_group
 * @{
 */

int max96724_get_available_pipe_id(struct device *dev, int vc_id);
/* Pixel mode: the pipe all of a MAX96717 link's VCs share. -EOPNOTSUPP in
 * tunnel mode. */
int max96724_get_multi_vc_pipe_id(struct device *dev, u32 link);
int max96724_set_pipe(struct device *dev, int pipe_id, u8 data_type1,
		      u8 data_type2, u32 link, u32 vc_id);
int max96724_release_pipe(struct device *dev, int pipe_id);
void max96724_reset_oneshot(struct device *dev);
/* Pixel mode: flush one link's line buffer. No-op in tunnel mode. */
void max96724_reset_oneshot_link(struct device *dev, u32 link);
/* True when the DT selects pixel mode (adi,pixel-mode). */
bool max96724_pixel_mode(struct device *dev);
/* Serializer VC that arrives on the CSI output as dser_vc. */
int max96724_get_ser_vc_id(struct device *dev, u32 link, u32 dser_vc);
void max96724_retrigger_datapath(struct device *dev);

/**
 * @brief  Assigns serializer addresses on all configured GMSL links.
 *
 * @param  [in]  dev          The deserializer device handle.
 * @param  [in]  s_dev        The sensor device handle.
 *
 * @return  0 for success, or negative error code.
 */
int max96724_setup_link(struct device *dev, struct device *s_dev);

/**
 * @brief  Sets up the deserializer link's control pipeline.
 *
 * Configures I2C pass-through and, in tunnel mode, the pipe routing
 * for the source.
 *
 * @param  [in]  dev          The deserializer device handle.
 * @param  [in]  s_dev        The sensor device handle.
 *
 * @return  0 for success, or negative error code.
 */
int max96724_setup_control(struct device *dev, struct device *s_dev);

/**
 * @brief  Resets the deserializer link control pipeline.
 *
 * @param  [in]  dev          The deserializer device handle.
 * @param  [in]  s_dev        The sensor device handle.
 *
 * @return  0 for success, or negative error code.
 */
int max96724_reset_control(struct device *dev, struct device *s_dev);

/**
 * @brief  Restores one serializer link after a remote power cycle.
 *
 * The target link is selected from the serializer's assigned I2C address.
 * Other enabled links are briefly gated for address isolation, then restored;
 * the shared deserializer is not reset or fully reconfigured.
 *
 * @param  [in]  dev          The deserializer device handle.
 * @param  [in]  ser_dev      The serializer device handle.
 *
 * @return  0 for success, or negative error code.
 */
int max96724_recover_link(struct device *dev, struct device *ser_dev, u32 link);

/**
 * @brief  Reports whether link setup skipped a link that did not lock.
 *
 * @param  [in]  dev          The deserializer device handle.
 * @param  [in]  link         The GMSL link index.
 *
 * @return  true if the link is kept disabled, false otherwise.
 */
bool max96724_link_skipped(struct device *dev, u32 link);

/**
 * @brief  Registers a source sensor device with the deserializer.
 *
 * @param  [in]  dev          The deserializer device handle.
 * @param  [in]  g_ctx        The gmsl_link_ctx structure handle.
 *
 * @return  0 for success, or negative error code.
 */
int max96724_sdev_register(struct device *dev, struct gmsl_link_ctx *g_ctx);

/**
 * @brief  Unregisters a source sensor device from the deserializer.
 *
 * @param  [in]  dev          The deserializer device handle.
 * @param  [in]  s_dev        The sensor device handle.
 *
 * @return  0 for success, or negative error code.
 */
int max96724_sdev_unregister(struct device *dev, struct device *s_dev);

/**
 * @brief  Powers on the MAX96724 deserializer module.
 *
 * Asserts shared reset GPIO and powers on the regulator.
 *
 * @param  [in]  dev          The deserializer device handle.
 *
 * @return  0 for success, or negative error code.
 */
int max96724_power_on(struct device *dev);

/**
 * @brief  Powers off the MAX96724 deserializer module.
 *
 * @param  [in]  dev          The deserializer device handle.
 */
void max96724_power_off(struct device *dev);

/**
 * @brief  Applies initial register settings for the deserializer.
 *
 * Configures the CSI output and, in tunnel mode, the fixed pipe mappings;
 * pixel mode leaves every pipe disabled until a stream claims it.
 *
 * @param  [in]  dev          The deserializer device handle.
 *
 * @return  0 for success, or negative error code.
 */
int max96724_init_settings(struct device *dev);
/* Caller selects a confirmed D585; false restores saved MST_BT. */
int max96724_set_i2c_fast_plus_mode(struct device *dev, u32 link, bool enable);

/**
 * @brief  Enables the MAX96724 internal FSYNC generator.
 *
 * Programs the deserializer as the FSYNC master and broadcasts the
 * generated sync signal over the configured GMSL GPIO channel. The
 * generator is one per deserializer and feeds every link, so the first
 * link to ask sets the rate and later links join it.
 *
 * @param  [in]  dev          The deserializer device handle.
 * @param  [in]  link         GMSL link to slave to the generator.
 * @param  [in]  fps          Desired frame-sync rate in Hz.
 *
 * @return  0 for success, or negative error code.
 */
int max96724_setup_fsync(struct device *dev, u32 link, u32 fps);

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
int max96724_disable_fsync(struct device *dev, u32 link);

/**
 * @brief  Maps deserializer pipe ID to serializer pipe ID.
 *
 * In tunnel mode with MAX96717, all data flows through a single pipe
 * per camera, so the mapping is fixed and this is a no-op. In pixel mode
 * it selects which link's serializer pipe feeds the deserializer pipe.
 *
 * @param  [in]  dev             The deserializer device handle.
 * @param  [in]  dser_pipe_id    Deserializer pipe ID.
 * @param  [in]  ser_pipe_id     Serializer pipe ID.
 * @param  [in]  link            GMSL link the serializer pipe lives on.
 *
 * @return  0 for success, or negative error code.
 */
int max96724_bind_ser_to_dser_pipe(struct device *dev, int dser_pipe_id,
				   int ser_pipe_id, u32 link);

/** @} */

#endif  /* __MAX96724_H__ */
