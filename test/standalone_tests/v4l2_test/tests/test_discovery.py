"""Device enumeration, format listing, and firmware version tests."""

import errno
import os

import pytest

from ..d4xx import constants as C
from ..d4xx.discovery import discover_cameras
from ..v4l2 import ioctls
from ..v4l2.device import V4L2Device
from ..v4l2.stream import StreamContext

# 2C advertises 25 fps colour at these sizes; 3C has no 25 fps video profile.
TWO_C_25FPS_SIZES = ((1280, 720), (1280, 960))
TWO_C_EXTRA_FPS = 25
# 2C colour shares the stereo sensors: above this rate it needs them to itself.
TWO_C_SHARED_MAX_FPS = 30
TWO_C_FAST_FPS = 60
LIMIT_CHECK_FRAMES = 5
# The limit tests run depth and colour at this size when listed: 640x360 raw
# colour beside depth at 30 fps gets no frames on current firmware.
LIMIT_CHECK_SIZE = (848, 480)
FRAME_TIMEOUT_S = 5.0
RAW_COLOUR_FORMATS = (ioctls.V4L2_PIX_FMT_UYVY, ioctls.V4L2_PIX_FMT_YUYV)
# None picks the first raw format the colour node lists.
COLOUR_FORMATS = (ioctls.V4L2_PIX_FMT_H264, ioctls.V4L2_PIX_FMT_MJPEG, None)
COLOUR_IDS = ("H264", "MJPG", "raw")


@pytest.mark.d457
class TestCameraDiscovery:
    """Verify D4XX cameras are detected and properly enumerated."""

    def test_at_least_one_camera(self, all_cameras):
        assert len(all_cameras) >= 1, "Expected at least one D4XX camera"

    def test_driver_name(self, camera):
        known = {n.decode() for n in C.KNOWN_DRIVER_NAMES}
        assert camera.driver in known, f"Unexpected driver: {camera.driver}"

    def test_six_devices_exist(self, camera):
        for path in camera.devices:
            if path:  # symlink discovery may leave missing streams as ""
                assert os.path.exists(path), f"Device node missing: {path}"
        assert len(camera.devices) == C.DEVICES_PER_CAMERA

    def test_fw_version_format(self, camera):
        if camera.fw_version is None:
            pytest.skip("FW version not available (tegra-video driver)")
        parts = camera.fw_version.split(".")
        assert len(parts) == 4, f"FW version not 4-part: {camera.fw_version}"
        major = int(parts[0])
        assert major == 5, f"Expected FW major version 5, got {major}"


@pytest.mark.d457
class TestDeviceCapabilities:
    """Verify QUERYCAP reports correct capabilities."""

    def test_depth_has_video_capture(self, depth_device):
        cap = depth_device.query_cap()
        assert cap.device_caps & ioctls.V4L2_CAP_VIDEO_CAPTURE, \
            "Depth device missing VIDEO_CAPTURE capability"

    def test_depth_has_streaming(self, depth_device):
        cap = depth_device.query_cap()
        assert cap.device_caps & ioctls.V4L2_CAP_STREAMING, \
            "Depth device missing STREAMING capability"

    def test_depth_md_has_meta_capture(self, depth_md_device):
        cap = depth_md_device.query_cap()
        assert cap.device_caps & ioctls.V4L2_CAP_META_CAPTURE, \
            "Depth metadata device missing META_CAPTURE capability"


@pytest.mark.d457
class TestFormatEnumeration:
    """Verify format and frame size enumeration on each stream."""

    def test_depth_has_z16(self, depth_device):
        formats = depth_device.enum_formats()
        pixfmts = {f.pixelformat for f in formats}
        assert ioctls.V4L2_PIX_FMT_Z16 in pixfmts, \
            "Depth device missing Z16 format"

    def test_depth_framesizes(self, depth_device):
        sizes = depth_device.enum_framesizes(ioctls.V4L2_PIX_FMT_Z16)
        assert len(sizes) > 0, "No frame sizes for Z16"
        # Verify at least 848x480 is present (common across all D4XX models)
        dims = {(s.discrete.width, s.discrete.height) for s in sizes
                if s.type == ioctls.V4L2_FRMSIZE_TYPE_DISCRETE}
        assert (848, 480) in dims, f"848x480 not in depth sizes: {dims}"

    def test_depth_frameintervals(self, depth_device):
        intervals = depth_device.enum_frameintervals(
            ioctls.V4L2_PIX_FMT_Z16, 848, 480
        )
        assert len(intervals) > 0, "No frame intervals for Z16 848x480"
        fps_values = []
        for fi in intervals:
            if fi.type == ioctls.V4L2_FRMIVAL_TYPE_DISCRETE:
                if fi.discrete.numerator > 0:
                    fps_values.append(
                        fi.discrete.denominator / fi.discrete.numerator
                    )
        assert len(fps_values) > 0, "No discrete frame intervals found"
        assert 30.0 in fps_values, f"30 FPS not supported: {fps_values}"

    def test_rgb_has_uyvy(self, rgb_device):
        formats = rgb_device.enum_formats()
        pixfmts = {f.pixelformat for f in formats}
        assert (ioctls.V4L2_PIX_FMT_UYVY in pixfmts
                or ioctls.V4L2_PIX_FMT_YUYV in pixfmts), \
            f"RGB device missing UYVY/YUYV: {pixfmts}"

    def test_ir_has_grey_or_y8i(self, ir_device):
        formats = ir_device.enum_formats()
        pixfmts = {f.pixelformat for f in formats}
        ir_fmts = {ioctls.V4L2_PIX_FMT_GREY, ioctls.V4L2_PIX_FMT_Y8I,
                    ioctls.V4L2_PIX_FMT_Y12I}
        assert pixfmts & ir_fmts, f"IR device missing GREY/Y8I/Y12I: {pixfmts}"


def _discrete_fps(intervals):
    """Frame rates of the discrete intervals, in fps."""
    return [fi.discrete.denominator / fi.discrete.numerator for fi in intervals
            if fi.type == ioctls.V4L2_FRMIVAL_TYPE_DISCRETE
            and fi.discrete.numerator > 0]


def _macroblocks(pixels):
    """H.264 macroblocks spanning a picture edge of this many pixels."""
    return -(-pixels // C.H264_MACROBLOCK_EDGE_PX)


def _size_with_fps(dev, pixfmt, fps, preferred=None):
    """`preferred` if it lists `fps` for `pixfmt`, else the first discrete
    size that does, or None."""
    sizes = [(fs.discrete.width, fs.discrete.height)
             for fs in dev.enum_framesizes(pixfmt)
             if fs.type == ioctls.V4L2_FRMSIZE_TYPE_DISCRETE]
    if preferred in sizes:
        sizes.insert(0, preferred)
    for wh in sizes:
        if fps in _discrete_fps(dev.enum_frameintervals(pixfmt, *wh)):
            return wh
    return None


def _set_rate(dev, fps, what):
    """Set the frame rate and read it back. set_parm() swallows refusals, so a node
    left at another rate would make a refusal look like the rate limit."""
    dev.set_parm(fps)
    try:
        tpf = dev.get_parm().parm.capture.timeperframe
    except OSError as err:
        pytest.fail(f"{what}: cannot read back the frame rate ({err})")
    active = tpf.denominator / tpf.numerator if tpf.numerator else 0
    if round(active) != fps:
        pytest.fail(f"{what}: asked for {fps} fps, node reports "
                    f"{tpf.denominator}/{tpf.numerator}")


def _stream_refused(path, pixfmt, width, height, fps):
    """True if STREAMON fails with EAGAIN, d4xx's code for a camera refusal.
    Host-side steps and any other STREAMON error raise."""
    with V4L2Device(path) as dev:
        dev.set_format(width, height, pixfmt)
        _set_rate(dev, fps, "colour alone")
        stream = StreamContext(dev)
        try:
            stream._reqbufs()
            stream._mmap_buffers()
            stream._queue_all()
            return _streamon_refused(stream)
        finally:
            stream.__exit__(None, None, None)


def _streamon_refused(stream):
    """STREAMON on prepared buffers: True on EAGAIN, any other error raises."""
    try:
        stream._streamon()
    except OSError as err:
        if err.errno != errno.EAGAIN:
            raise
        return True
    return False


@pytest.mark.d585
class TestCompressedColourFormats:
    """3C and 2C list H.264/MJPEG with frame sizes; 2C adds its 25 fps rate."""

    @pytest.mark.parametrize("pixfmt", [ioctls.V4L2_PIX_FMT_H264,
                                        ioctls.V4L2_PIX_FMT_MJPEG])
    def test_rgb_lists_compressed(self, d58x_camera, d58x_is_2c, pixfmt):
        with V4L2Device(d58x_camera.rgb_path) as dev:
            pixfmts = {f.pixelformat for f in dev.enum_formats()}
            sizes = dev.enum_framesizes(pixfmt) if pixfmt in pixfmts else []
            dims = {(fs.discrete.width, fs.discrete.height) for fs in sizes
                    if fs.type == ioctls.V4L2_FRMSIZE_TYPE_DISCRETE}
            rates = {wh: _discrete_fps(dev.enum_frameintervals(pixfmt, *wh))
                     for wh in dims & set(TWO_C_25FPS_SIZES)}
        name = ioctls.FOURCC_TO_NAME[pixfmt]
        assert pixfmt in pixfmts, f"RGB device missing {name}: {pixfmts}"
        assert len(sizes) > 0, f"No frame sizes for {name}"
        for (width, height) in TWO_C_25FPS_SIZES:
            listed = TWO_C_EXTRA_FPS in rates.get((width, height), [])
            assert listed == d58x_is_2c, (
                f"{name} {width}x{height} {TWO_C_EXTRA_FPS} fps listed={listed} "
                f"on {'2C' if d58x_is_2c else '3C'}")

    def test_h264_rates_within_level40(self, d58x_camera):
        """Every offered H.264 size and rate fits level 4.0's MB rate."""
        pixfmt = ioctls.V4L2_PIX_FMT_H264
        with V4L2Device(d58x_camera.rgb_path) as dev:
            listed = [f.pixelformat for f in dev.enum_formats()]
            sizes = [(fs.discrete.width, fs.discrete.height)
                     for fs in dev.enum_framesizes(pixfmt)
                     if fs.type == ioctls.V4L2_FRMSIZE_TYPE_DISCRETE]
            rates = {wh: _discrete_fps(dev.enum_frameintervals(pixfmt, *wh))
                     for wh in sizes}
        assert pixfmt in listed, "H.264 is not listed on the colour node"
        assert sizes, "No discrete H.264 frame sizes"
        over = []
        for (width, height), fps_list in rates.items():
            assert fps_list, f"No H.264 frame rates at {width}x{height}"
            mbs = _macroblocks(width) * _macroblocks(height)
            over += [f"{width}x{height}@{fps:g}" for fps in fps_list
                     if mbs * fps > C.H264_LEVEL40_MAX_MBPS]
        assert not over, (f"H.264 profiles over level 4.0 "
                          f"({C.H264_LEVEL40_MAX_MBPS} MB/s): {over}")


@pytest.mark.d585
class TestTwoCColourFpsLimit:
    """On 2C, colour beside depth is refused above 30 fps, for every format.

    Both cases start depth and colour back to back at the same rate, inside the
    camera's build window, so only the rate differs between refused and accepted."""

    @staticmethod
    def _colour_size(camera, pixfmt, fps):
        with V4L2Device(camera.rgb_path) as dev:
            listed = {f.pixelformat for f in dev.enum_formats()}
            if pixfmt is None:
                pixfmt = next((f for f in RAW_COLOUR_FORMATS if f in listed), None)
            assert pixfmt in listed, f"colour node lists no {pixfmt}: {listed}"
            size = _size_with_fps(dev, pixfmt, fps, LIMIT_CHECK_SIZE)
        name = ioctls.FOURCC_TO_NAME[pixfmt]
        assert size, f"2C lists no {name} size at {fps} fps"
        return pixfmt, name, size

    @staticmethod
    def _depth_device(camera, fps):
        """Depth set up at fps, for the caller to close; any setup failure closes it here."""
        dev = V4L2Device(camera.depth_path)
        dev.open()
        try:
            size = _size_with_fps(dev, ioctls.V4L2_PIX_FMT_Z16, fps,
                                  LIMIT_CHECK_SIZE)
            if not size:
                pytest.fail(f"depth lists no Z16 size at {fps} fps")
            dev.set_format(*size, ioctls.V4L2_PIX_FMT_Z16)
            _set_rate(dev, fps, "depth")
        except BaseException:
            dev.close()
            raise
        return dev

    @pytest.mark.parametrize("pixfmt", COLOUR_FORMATS, ids=COLOUR_IDS)
    def test_fast_colour_refused_beside_depth(self, d58x_camera, d58x_is_2c,
                                              pixfmt):
        if not d58x_is_2c:
            pytest.skip("3C colour has its own sensor: no shared-sensor limit")
        pixfmt, name, size = self._colour_size(d58x_camera, pixfmt,
                                               TWO_C_FAST_FPS)
        # Precondition: the rate itself is accepted while colour runs alone.
        assert not _stream_refused(d58x_camera.rgb_path, pixfmt, *size,
                                   TWO_C_FAST_FPS), (
            f"2C refused {name} {size[0]}x{size[1]} at {TWO_C_FAST_FPS} fps alone")
        depth = self._depth_device(d58x_camera, TWO_C_FAST_FPS)
        colour = V4L2Device(d58x_camera.rgb_path)
        colour.open()
        stream = StreamContext(colour)
        try:
            colour.set_format(*size, pixfmt)
            _set_rate(colour, TWO_C_FAST_FPS, "colour beside depth")
            stream._reqbufs()
            stream._mmap_buffers()
            stream._queue_all()
            # Colour starts right after depth, inside the build window, as the
            # accepted case does: only the rate can refuse it.
            with StreamContext(depth):
                assert _streamon_refused(stream), (
                    f"2C accepted {name} {size[0]}x{size[1]} at "
                    f"{TWO_C_FAST_FPS} fps beside depth at the same rate")
        finally:
            stream.__exit__(None, None, None)
            colour.close()
            depth.close()

    @pytest.mark.parametrize("pixfmt", COLOUR_FORMATS, ids=COLOUR_IDS)
    def test_colour_at_limit_streams_beside_depth(self, d58x_camera,
                                                  d58x_is_2c, pixfmt):
        if not d58x_is_2c:
            pytest.skip("3C colour has its own sensor: no shared-sensor limit")
        pixfmt, name, size = self._colour_size(d58x_camera, pixfmt,
                                               TWO_C_SHARED_MAX_FPS)
        depth = self._depth_device(d58x_camera, TWO_C_SHARED_MAX_FPS)
        colour = V4L2Device(d58x_camera.rgb_path)
        colour.open()
        try:
            colour.set_format(*size, pixfmt)
            _set_rate(colour, TWO_C_SHARED_MAX_FPS, "colour beside depth")
            # Back to back: a colour start after the depth graph is built is refused.
            with StreamContext(depth), StreamContext(colour) as stream:
                frames = stream.capture_frames(LIMIT_CHECK_FRAMES,
                                               timeout=FRAME_TIMEOUT_S)
            assert len(frames) == LIMIT_CHECK_FRAMES, (
                f"{name} {size[0]}x{size[1]} at {TWO_C_SHARED_MAX_FPS} fps "
                "beside depth delivered too few frames")
            # A capture timeout returns an error-flagged buffer: not a frame.
            errored = [buf.sequence for buf, _ in frames
                       if buf.flags & ioctls.V4L2_BUF_FLAG_ERROR]
            assert not errored, (
                f"{name} beside depth: frames {errored} came back with the "
                "error flag")
        finally:
            colour.close()
            depth.close()


@pytest.mark.d457
class TestDFUDevice:
    """Verify the DFU character device exists."""

    def test_dfu_device_exists(self, camera):
        # DFU device is typically /dev/d4xx-dfu-*
        import glob
        dfu_devs = glob.glob("/dev/d4xx-dfu-*")
        assert len(dfu_devs) >= 1, "No DFU device found (/dev/d4xx-dfu-*)"
