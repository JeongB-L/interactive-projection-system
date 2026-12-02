# edge/tests/test_preview.py
# ---------------------------------------------------------------------------
# WHAT THIS FILE TESTS
#   The agent's live camera preview (--preview-fps) for the camera view panel: its rate limit, the small JPEG with the
#   hands drawn on it, that it shows the image the tracker saw (after --mirror), the binary message's marker byte,
#   and that a preview problem never stops hand tracking. Uses the stand-in camera / tracker of test_camera_paths.
# ---------------------------------------------------------------------------
import contextlib
import io
import time
import unittest

import helpers
from helpers import FakeLink, agent, hand, make_args, motion_bridge

if helpers.HAVE_CV:
    import cv2
    import numpy as np
    from test_camera_paths import FakeCamera, FakeTracker


class FakeClock:
    def __init__(self):
        self.t = 100.0

    def __call__(self):
        return self.t


class RateLimit(unittest.TestCase):
    def test_five_per_second_per_camera(self):
        clock = FakeClock()
        p = agent.Preview(5, clock=clock)
        sent = []
        for i in range(60):  # 2 seconds of 30 fps frames
            clock.t = 100.0 + i / 30
            sent.append(p.due(0))
        self.assertEqual(10, sum(sent))
        clock.t = 103.0
        self.assertTrue(p.due(1))  # every camera has its own schedule
        self.assertTrue(p.due(0))

    def test_a_long_pause_does_not_cause_a_burst(self):
        clock = FakeClock()
        p = agent.Preview(5, clock=clock)
        self.assertTrue(p.due(0))
        clock.t += 10
        self.assertTrue(p.due(0))
        clock.t += 0.01
        self.assertFalse(p.due(0))

    def test_zero_fps_means_off(self):
        p = agent.Preview(0)
        self.assertFalse(any(p.due(0) for _ in range(5)))

    def test_preview_messages_carry_the_marker_bit(self):
        class WS:
            def send_binary(self, b):
                self.b = b
        link = agent.Link.__new__(agent.Link)  # no network: only the framing is under test
        link.ws = WS()
        link.send_preview(2, b"\xff\xd8")
        self.assertEqual(b"\x82\xff\xd8", link.ws.b)
        link.send_jpeg(2, b"\xff\xd8")
        self.assertEqual(b"\x02\xff\xd8", link.ws.b)  # recording frames keep the old format


@unittest.skipUnless(helpers.HAVE_CV, "needs OpenCV + numpy")
class Render(unittest.TestCase):
    def test_small_jpeg_with_the_hand_drawn_and_the_input_untouched(self):
        frame = np.full((480, 848, 3), 60, np.uint8)
        before = frame.copy()
        p = agent.Preview(5, width=424, quality=60)
        plain = cv2.imdecode(np.frombuffer(p.render(frame, []), np.uint8), cv2.IMREAD_COLOR)
        drawn = cv2.imdecode(np.frombuffer(p.render(frame, [hand(0.5, 0.5)]), np.uint8), cv2.IMREAD_COLOR)
        self.assertEqual((240, 424, 3), drawn.shape)
        self.assertTrue(np.array_equal(before, frame))
        tip = (int(0.5 * 240), int(0.5 * 424))  # the index fingertip of a pointing hand is at (0.5, 0.5)
        self.assertGreater(int(np.abs(drawn[tip].astype(int) - plain[tip].astype(int)).sum()), 100)
        self.assertLess(len(p.render(frame, [hand(0.5, 0.5)])), 30000)

    def test_a_small_frame_is_not_enlarged(self):
        jpg = agent.Preview(5, width=424).render(np.zeros((48, 64, 3), np.uint8), [])
        self.assertEqual((48, 64, 3), cv2.imdecode(np.frombuffer(jpg, np.uint8), cv2.IMREAD_COLOR).shape)


# A camera whose left half is white, so a mirrored image can be told apart.
class HalfWhiteCamera(FakeCamera if helpers.HAVE_CV else object):
    def newest(self, last_seq, timeout=2.0):
        got = super().newest(last_seq, timeout)
        if got is None:
            return None
        frame = np.zeros((48, 64, 3), np.uint8)
        frame[:, :32] = 255
        return frame, got[1], got[2]


@unittest.skipUnless(helpers.HAVE_CV, "needs OpenCV + numpy")
class InTheLoops(unittest.TestCase):
    def setUp(self):
        FakeCamera.instances.clear()
        self._saved = (agent.HandTracker, motion_bridge.camera_class)
        agent.HandTracker = FakeTracker
        motion_bridge.camera_class = lambda: HalfWhiteCamera
        self.addCleanup(self.restore)

    def restore(self):
        agent.HandTracker, motion_bridge.camera_class = self._saved

    def run_camera(self, **kw):
        link = FakeLink()
        agent.run_camera(link, make_args(source="picamera", seconds=0.6, fps=30, **kw))
        return link

    def test_camera_sends_a_few_previews_alongside_every_hand_message(self):
        link = self.run_camera(preview=agent.Preview(5))
        self.assertGreater(len(link.sent), 30)          # tracking ran at full speed
        self.assertTrue(2 <= len(link.previews) <= 5, len(link.previews))
        self.assertEqual(0, link.previews[0][0])
        self.assertEqual(b"\xff\xd8", link.previews[0][1][:2])
        self.assertEqual([], link.jpegs)                # nothing for the recording

    def test_no_previews_when_off(self):
        self.assertEqual([], self.run_camera(preview=None).previews)

    def test_the_preview_is_the_mirrored_image_the_tracker_saw(self):
        for mirror, white_side in ((False, "left"), (True, "right")):
            link = self.run_camera(preview=agent.Preview(5), mirror=mirror)
            img = cv2.imdecode(np.frombuffer(link.previews[0][1], np.uint8), cv2.IMREAD_GRAYSCALE)
            left, right = img[:, :24].mean(), img[:, 40:].mean()
            self.assertEqual(white_side, "left" if left > right else "right", (mirror, left, right))

    def test_a_preview_error_turns_previews_off_but_tracking_goes_on(self):
        p = agent.Preview(30)

        def broken(*a):
            raise ValueError("encoder broke")
        p.render = broken
        buf = io.StringIO()
        with contextlib.redirect_stdout(buf):
            link = self.run_camera(preview=p)
        self.assertGreater(len(link.sent), 30)
        self.assertEqual(1, buf.getvalue().count("preview turned off"))

    def test_video_source_sends_previews_too(self):
        import os
        import tempfile
        path = os.path.join(tempfile.mkdtemp(), "hands.png")
        cv2.imwrite(path, np.zeros((48, 64, 3), np.uint8))
        link = FakeLink()
        agent.run_video(link, make_args(source="video", video=path, seconds=0.5, fps=60, preview=agent.Preview(5)))
        self.assertTrue(2 <= len(link.previews) <= 4, len(link.previews))


if __name__ == "__main__":
    unittest.main()
