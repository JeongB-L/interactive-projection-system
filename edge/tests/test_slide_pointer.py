"""
edge/tests/test_slide_pointer.py
WHAT THIS FILE DOES
  Checks slides mode (agent --slides): only left / right swipes press arrow keys, the mouse is never used,
  the hand's return stroke is ignored, and the command line / hello message are wired up.
  A recording stand-in replaces pyautogui, and a hand-set clock replaces real time.
"""
import json
import os
import subprocess
import sys
import types
import unittest
from unittest import mock

EDGE = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, EDGE)
import agent  # noqa: E402


# Stands in for pyautogui and records every call, so a stray mouse action would be noticed.
class FakeGui(types.ModuleType):
    def __init__(self):
        super().__init__("pyautogui")
        self.calls = []

    def __getattr__(self, name):
        if name.startswith("__"):
            raise AttributeError(name)
        return lambda *a, **k: self.calls.append((name,) + a)


class SlidePointerTest(unittest.TestCase):
    def setUp(self):
        self.gui = FakeGui()
        for patcher in (mock.patch.dict(sys.modules, {"pyautogui": self.gui}),
                        mock.patch.dict(os.environ),
                        mock.patch("builtins.print")):
            patcher.start()
            self.addCleanup(patcher.stop)
        os.environ.pop("WAYLAND_DISPLAY", None)
        self.now = 100.0

    def pointer(self, **kw):
        return agent.SlidePointer(clock=lambda: self.now, **kw)

    def swipe(self, p, d, after=0.0):
        self.now += after
        p.apply({"kind": "swipe", "detail": d, "x": 5, "y": 5})

    def keys(self):
        return [c[1] for c in self.gui.calls if c[0] == "press"]

    def test_right_is_next_and_left_is_back(self):
        p = self.pointer()
        self.swipe(p, "right")
        self.swipe(p, "left", after=5)
        self.assertEqual(["right", "left"], self.keys())

    def test_reverse_swaps_the_keys(self):
        p = self.pointer(reverse=True)
        self.swipe(p, "left")
        self.swipe(p, "right", after=5)
        self.assertEqual(["right", "left"], self.keys())

    def test_nothing_but_horizontal_swipes_does_anything(self):
        p = self.pointer()
        for a in ({"kind": "move", "x": 1, "y": 1}, {"kind": "down", "x": 1, "y": 1}, {"kind": "up", "x": 1, "y": 1},
                  {"kind": "zoom", "detail": "in"}, {"kind": "home"}, {"kind": "hide"},
                  {"kind": "swipe", "detail": "up"}, {"kind": "swipe", "detail": "down"}, {"kind": "swipe"}):
            p.apply(a)
        self.assertEqual([], self.gui.calls)

    def test_the_return_stroke_does_not_undo_the_slide(self):
        p = self.pointer()
        self.swipe(p, "right")
        self.swipe(p, "left", after=0.6)
        self.assertEqual(["right"], self.keys())

    def test_the_return_stroke_does_not_extend_the_guard(self):
        p = self.pointer()
        self.swipe(p, "right")
        self.swipe(p, "left", after=1.0)
        self.swipe(p, "left", after=agent.SLIDE_RETURN_GUARD_S - 1.0 + 0.01)
        self.assertEqual(["right", "left"], self.keys())

    def test_several_slides_forward_in_a_row(self):
        p = self.pointer()
        for _ in range(3):
            self.swipe(p, "right", after=0.8)
            self.swipe(p, "left", after=0.4)  # hand coming back each time
        self.assertEqual(["right"] * 3, self.keys())

    def test_one_movement_reported_twice_moves_one_slide(self):
        p = self.pointer()
        self.swipe(p, "right")
        self.swipe(p, "right", after=0.45)
        self.assertEqual(["right"], self.keys())
        self.swipe(p, "right", after=agent.SLIDE_REPEAT_GUARD_S)
        self.assertEqual(["right", "right"], self.keys())

    def test_wayland_uses_the_arrow_key_codes_only(self):
        os.environ["WAYLAND_DISPLAY"] = "wayland-0"
        sent = []
        with mock.patch("shutil.which", side_effect=lambda n: "/usr/bin/ydotool" if n == "ydotool" else None):
            p = self.pointer()
        p._ydo = lambda *a: sent.append(a)
        p.apply({"kind": "move", "x": 1, "y": 1})
        self.swipe(p, "right")
        self.assertEqual([("key", "106:1", "106:0")], sent)

    def test_wayland_prefers_wtype_when_installed(self):
        os.environ["WAYLAND_DISPLAY"] = "wayland-0"
        with mock.patch("shutil.which", side_effect=lambda n: "/usr/bin/wtype" if n == "wtype" else None):
            p = self.pointer()
        with mock.patch("subprocess.Popen") as popen:
            p.apply({"kind": "move", "x": 1, "y": 1})
            self.swipe(p, "right")
            self.swipe(p, "left", after=agent.SLIDE_RETURN_GUARD_S)
        self.assertEqual([["wtype", "-k", "Right"], ["wtype", "-k", "Left"]],
                         [c.args[0] for c in popen.call_args_list])


class SlidesWiringTest(unittest.TestCase):
    def test_the_hello_message_asks_the_hub_for_actions(self):
        sent = []
        ws = mock.Mock(send_text=sent.append, recv_text=mock.Mock(side_effect=OSError))
        args = types.SimpleNamespace(hub="127.0.0.1:1", device="d", source="synthetic", cam_list=[0],
                                     os_pointer=False, touch_device="", slides=True, slides_reverse=False, calib=None)
        with mock.patch.object(agent, "WS", return_value=ws), mock.patch("builtins.print"), \
                mock.patch.dict(sys.modules, {"pyautogui": FakeGui()}), mock.patch.dict(os.environ):
            os.environ.pop("WAYLAND_DISPLAY", None)
            link = agent.Link(args)
        self.assertTrue(json.loads(sent[0])["os_pointer"])
        self.assertIsInstance(link.pointer, agent.SlidePointer)

    def test_slides_cannot_be_combined_with_mouse_or_touch_output(self):
        for extra in (["--os-pointer"], ["--touch-device", "x"]):
            r = subprocess.run([sys.executable, os.path.join(EDGE, "agent.py"), "--slides", *extra],
                               capture_output=True, text=True, timeout=60)
            self.assertEqual(2, r.returncode, r.stderr)
            self.assertIn("cannot be combined", r.stderr)


if __name__ == "__main__":
    unittest.main()
