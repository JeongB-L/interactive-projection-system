import contextlib
import io
import subprocess
import unittest
from unittest import mock

from helpers import agent


class OpenDrawing(unittest.TestCase):
    def setUp(self):
        agent.drawing_state["t"] = None

    def run_open(self, m, krita="/usr/bin/krita", now=100.0, running=False):
        calls, runs = [], []

        def fake_run(cmd, **kw):
            runs.append(cmd)
            alive = running and cmd[0] == "pkill"
            return mock.Mock(returncode=0 if alive else 1)
        with mock.patch.object(subprocess, "Popen", side_effect=lambda cmd, **kw: calls.append((cmd, kw)) or mock.Mock()), \
                mock.patch.object(subprocess, "run", side_effect=fake_run), \
                contextlib.redirect_stdout(io.StringIO()):
            agent.open_drawing(m, which=lambda name: krita, clock=lambda: now)
        return calls, runs

    def test_opens_a_new_canvas_the_size_of_the_screen(self):
        calls, _ = self.run_open({"t": "open_drawing", "w": 1920, "h": 1080})
        self.assertEqual(len(calls), 1)
        cmd, kw = calls[0]
        self.assertEqual(cmd, ["/usr/bin/krita", "--nosplash", "--new-image", "RGBA,U8,1920,1080"])
        self.assertTrue(kw["start_new_session"])
        self.assertIs(kw["env"], agent.DESKTOP_ENV)

    def test_bad_sizes_are_clamped(self):
        calls, _ = self.run_open({"w": -5, "h": 10 ** 9}, now=100.0)
        self.assertEqual(calls[0][0][-1], "RGBA,U8,16,8192")
        calls, _ = self.run_open({}, now=200.0)
        self.assertEqual(calls[0][0][-1], "RGBA,U8,1920,1080")

    def test_nothing_runs_without_krita(self):
        calls, runs = self.run_open({"w": 100, "h": 100}, krita=None)
        self.assertEqual((calls, runs), ([], []))

    def test_old_krita_is_closed_before_the_new_canvas(self):
        calls, runs = self.run_open({}, running=True)
        self.assertEqual(runs[0], ["pkill", "-x", "krita"])
        self.assertEqual(len(calls), 1)

    def test_repeated_presses_while_starting_open_only_one(self):
        first, _ = self.run_open({}, now=100.0)
        again, runs = self.run_open({}, now=100.0 + agent.DRAWING_GUARD_S - 1)
        later, _ = self.run_open({}, now=100.0 + agent.DRAWING_GUARD_S + 1)
        self.assertEqual((len(first), len(again), len(later)), (1, 0, 1))
        self.assertEqual(runs, [])

    def test_opencv_qt_paths_do_not_reach_krita(self):
        __import__("cv2")
        self.assertNotIn("cv2", agent.DESKTOP_ENV.get("QT_QPA_PLATFORM_PLUGIN_PATH", ""))


if __name__ == "__main__":
    unittest.main()
