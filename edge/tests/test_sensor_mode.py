# edge/tests/test_sensor_mode.py
# ---------------------------------------------------------------------------
# WHAT THIS FILE TESTS
#   The full-field-of-view sensor mode for Pi cameras (motion_bridge.pick_full_fov_mode / full_fov_camera), with fake
#   sensor-mode data shaped like the Camera Module 3 (imx708) and a fake picamera2 module, so no camera is opened:
#     - the mode choice (whole sensor, fast enough for the frame rate, smallest that is big enough),
#     - the hook into Johnny's LatestFrameCamera.start() (adds sensor={...}, restores picamera2 afterwards),
#     - the fallbacks (modes unreadable, no mode fast enough, mode refused) and the agent's --sensor-mode option.
# ---------------------------------------------------------------------------
import sys
import time
import types
import unittest

import helpers  # noqa: F401  (makes edge/ importable)
from helpers import agent, motion_bridge

FULL = (16, 24, 4608, 2592)  # imx708 crop_limits of the binned / full-resolution modes: the whole sensor
CROP = (768, 432, 3072, 1728)  # crop_limits of the 1536x864 mode: the center ~2/3

IMX708 = [
    {"format": "SRGGB10_CSI2P", "unpacked": "SRGGB10", "bit_depth": 10, "size": (1536, 864), "fps": 120.13,
     "crop_limits": CROP, "exposure_limits": (9, None)},
    {"format": "SRGGB10_CSI2P", "unpacked": "SRGGB10", "bit_depth": 10, "size": (2304, 1296), "fps": 56.03,
     "crop_limits": FULL, "exposure_limits": (13, 77208384, None)},
    {"format": "SRGGB10_CSI2P", "unpacked": "SRGGB10", "bit_depth": 10, "size": (4608, 2592), "fps": 14.35,
     "crop_limits": FULL, "exposure_limits": (26, 112015443, None)},
]


class PickModeTest(unittest.TestCase):
    def pick(self, size, fps, modes=IMX708):
        mode = motion_bridge.pick_full_fov_mode(modes, size, fps)
        return mode and mode["size"]

    def test_agent_default_picks_binned_full_view(self):
        self.assertEqual((2304, 1296), self.pick((848, 480), 30))

    def test_never_picks_the_cropped_mode(self):
        for size in ((640, 360), (848, 480), (1280, 720), (1920, 1080)):
            self.assertEqual((2304, 1296), self.pick(size, 30), size)

    def test_huge_picture_at_low_fps_uses_full_resolution(self):
        self.assertEqual((4608, 2592), self.pick((3840, 2160), 10))

    def test_too_fast_for_any_full_view_mode(self):
        self.assertIsNone(self.pick((848, 480), 100))

    def test_order_and_junk_do_not_matter(self):
        modes = [{"format": "MJPEG"}] + list(reversed(IMX708))
        self.assertEqual((2304, 1296), self.pick((848, 480), 30, modes))

    def test_no_modes(self):
        self.assertIsNone(self.pick((848, 480), 30, []))
        self.assertIsNone(self.pick((848, 480), 30, None))

    def test_describe(self):
        self.assertEqual("2304x1296 10-bit", motion_bridge.describe_mode(IMX708[1]))


# Stand-in for picamera2.Picamera2: records the configuration it is given and delivers dummy frames.
class FakePicamera2:
    modes = IMX708
    refuse_sensor = False
    instances = []

    def __init__(self, index=0):
        self.index = index
        self.configured = None
        self.created = []
        FakePicamera2.instances.append(self)

    @property
    def sensor_modes(self):
        if isinstance(self.modes, Exception):
            raise self.modes
        return self.modes

    def create_video_configuration(self, main={}, controls={}, buffer_count=6, queue=True, sensor={}, **kw):
        cfg = {"main": main, "controls": controls, "buffer_count": buffer_count, "queue": queue, "sensor": sensor}
        self.created.append(cfg)
        return cfg

    def configure(self, camera_config=None):
        if self.refuse_sensor and camera_config.get("sensor"):
            raise RuntimeError("bad sensor config")
        self.configured = camera_config

    def start(self):
        pass

    def capture_array(self, name="main"):
        time.sleep(0.005)
        return "frame"

    def stop(self):
        pass

    def close(self):
        pass


class FullFovCameraTest(unittest.TestCase):
    def setUp(self):
        self.saved = sys.modules.get("picamera2")
        self.fake = types.ModuleType("picamera2")
        self.fake.Picamera2 = FakePicamera2
        sys.modules["picamera2"] = self.fake
        FakePicamera2.modes, FakePicamera2.refuse_sensor, FakePicamera2.instances = IMX708, False, []
        self.logs = []
        self.Camera = motion_bridge.full_fov_camera(motion_bridge.camera_class(), self.logs.append)

    def tearDown(self):
        if self.saved is None:
            sys.modules.pop("picamera2", None)
        else:
            sys.modules["picamera2"] = self.saved

    def run_camera(self, width=848, height=480, fps=30):
        cam = self.Camera("picamera2", 0, width, height, fps).start()
        try:
            self.assertIsNotNone(cam.newest(0, timeout=2.0))  # his capture thread still works
        finally:
            cam.stop()
        self.assertIs(FakePicamera2, self.fake.Picamera2)  # the module is restored after start()
        return FakePicamera2.instances[-1]

    def test_adds_full_view_sensor_setting(self):
        pc = self.run_camera()
        self.assertEqual({"output_size": (2304, 1296), "bit_depth": 10}, pc.configured["sensor"])
        # Everything Johnny asked for is passed through unchanged.
        self.assertEqual({"size": (848, 480), "format": "RGB888"}, pc.configured["main"])
        self.assertEqual((3, False), (pc.configured["buffer_count"], pc.configured["queue"]))
        self.assertEqual({"FrameDurationLimits": (33333, 33333)}, pc.configured["controls"])
        self.assertEqual(["camera 0: sensor mode 2304x1296 10-bit (full field of view)"], self.logs)

    def test_unreadable_modes_fall_back(self):
        FakePicamera2.modes = RuntimeError("no modes")
        pc = self.run_camera()
        self.assertFalse(pc.configured["sensor"])
        self.assertIn("could not read the sensor modes", self.logs[0])

    def test_too_fast_falls_back(self):
        pc = self.run_camera(fps=100)
        self.assertFalse(pc.configured["sensor"])
        self.assertIn("no full-field-of-view sensor mode reaches 100 fps", self.logs[0])

    def test_refused_mode_falls_back(self):
        FakePicamera2.refuse_sensor = True
        pc = self.run_camera()
        self.assertFalse(pc.configured["sensor"])
        self.assertEqual({"size": (848, 480), "format": "RGB888"}, pc.configured["main"])
        self.assertIn("was refused", self.logs[-1])

    def test_opencv_backend_untouched(self):
        Plain = motion_bridge.camera_class()
        self.assertTrue(issubclass(self.Camera, Plain))
        self.assertEqual("LatestFrameCamera", self.Camera.__name__)


class AgentOptionTest(unittest.TestCase):
    def parse(self, *argv):
        saved, sys.argv = sys.argv, ["agent.py", *argv]
        captured = {}
        saved_link = agent.Link

        class Stop(Exception):
            pass

        def fake_link(args):
            captured["args"] = args
            raise Stop()
        agent.Link = fake_link
        try:
            with self.assertRaises(Stop):
                agent.main()
        finally:
            agent.Link, sys.argv = saved_link, saved
        return captured["args"]

    def test_default_full_and_auto(self):
        self.assertEqual("full", self.parse().sensor_mode)
        self.assertEqual("auto", self.parse("--sensor-mode", "auto").sensor_mode)


if __name__ == "__main__":
    unittest.main()
