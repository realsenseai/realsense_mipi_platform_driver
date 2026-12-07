/* SPDX-License-Identifier: GPL-2.0 */
/*
 * RealSense private media-bus codes and pixel formats for the Intel IPU build
 * (RSDEV-17056).
 *
 * On Jetson these live in a kernel UAPI patch because the Tegra VI format rows
 * are in-tree. The Intel build is out-of-tree and keeps the stock kernel, so
 * the codes are force-included instead.
 *
 * Values are the registry shared with the Jetson builds and the camera
 * firmware: keep them identical across platforms, and append only. Colour and
 * IR stereo, below, are the exception.
 */

#ifndef __INTEL_MEDIA_RS_FORMATS_H__
#define __INTEL_MEDIA_RS_FORMATS_H__

#include <linux/media-bus-format.h>
#include <linux/videodev2.h>

/* Carriers whose wire data type does not describe the payload, so the capture
 * driver picks geometry and surface handling from the code, not the DT.
 */
#ifndef MEDIA_BUS_FMT_RS_NV12_FLAT_1X8
#define MEDIA_BUS_FMT_RS_NV12_FLAT_1X8	0x5008
#endif
#ifndef MEDIA_BUS_FMT_RS_SBGGR10P_1X8
#define MEDIA_BUS_FMT_RS_SBGGR10P_1X8	0x5009
#endif
#ifndef MEDIA_BUS_FMT_RS_VARLEN_1X8
#define MEDIA_BUS_FMT_RS_VARLEN_1X8	0x500a
#endif
#ifndef MEDIA_BUS_FMT_RS_H264_1X8
#define MEDIA_BUS_FMT_RS_H264_1X8	0x500b
#endif
#ifndef MEDIA_BUS_FMT_RS_JPEG_1X8
#define MEDIA_BUS_FMT_RS_JPEG_1X8	0x500c
#endif

/* Colour and IR stereo take Intel's standard codes here, unlike Jetson's 0x500d
 * and 0x500e: the IPU D4XX patches, mc-setup.sh and librealsense key on these.
 * The code is a host-side label; the wire data type is YUV422-8 either way.
 */
#define MEDIA_BUS_FMT_RS_YUYV8_1X16	MEDIA_BUS_FMT_YUYV8_1X16
#define MEDIA_BUS_FMT_RS_Y8I_1X16	MEDIA_BUS_FMT_VYUY8_1X16

/* Z16, Y8I, Y12I, GREY and SGRBG16 are in v6.8. Y16I came upstream later, and
 * the other two are ours.
 */
#ifndef V4L2_PIX_FMT_Y16I
#define V4L2_PIX_FMT_Y16I	v4l2_fourcc('Y', '1', '6', 'I')
#endif
#ifndef V4L2_PIX_FMT_RW16
#define V4L2_PIX_FMT_RW16	v4l2_fourcc('R', 'W', '1', '6')
#endif
#ifndef V4L2_PIX_FMT_RS_VARLEN
#define V4L2_PIX_FMT_RS_VARLEN	v4l2_fourcc('R', 'S', 'V', 'L')
#endif

#endif /* __INTEL_MEDIA_RS_FORMATS_H__ */
