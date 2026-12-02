"""
edge/tests/test_slide_pointer.py
WHAT THIS FILE DOES
  Checks slides mode (agent --slides): only left / right swipes press arrow keys, the mouse is never used,
  the hand's return stroke is ignored, the hello message carries the state, and the hub's {"t":"slides"} message
  switches the agent between its normal output and the arrow keys at runtime.
  A recording stand-in replaces pyautogui, a mock replaces subprocess.Popen (the real wtype never runs), and a
  hand-set clock replaces real time.
"""
import json
import os
import sys
import time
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
    """The agent's side of the runtime switch: hello carries the state, {"t":"slides"} swaps the output."""

    def make_link(self, messages=(), **kw):
        """A Link whose hub sends `messages` and then hangs up; returns (link, messages the agent sent)."""
        sent = []
        incoming = [json.dumps(m) for m in messages]

        def recv():
            if incoming:
                return incoming.pop(0)
            raise OSError("closed")
        ws = mock.Mock(send_text=sent.append, recv_text=recv)
        args = types.SimpleNamespace(hub="127.0.0.1:1", device="d", source="synthetic", cam_list=[0], os_pointer=False,
                                     touch_device="", screen="1920x1080", slides=False, slides_reverse=False, calib=None)
        for k, v in kw.items():
            setattr(args, k, v)
        with mock.patch.object(agent, "WS", return_value=ws):
            link = agent.Link(args)
        deadline = time.time() + 5
        while link.alive and time.time() < deadline:  # the reader thread ends when the fake hub hangs up
            time.sleep(0.01)
        return link, [json.loads(s) for s in sent]

    def setUp(self):
        self.popen = mock.MagicMock()
        for patcher in (mock.patch("builtins.print"), mock.patch.dict(os.environ, {"WAYLAND_DISPLAY": "wayland-0"}),
                        mock.patch("shutil.which", side_effect=lambda n: "/usr/bin/wtype" if n == "wtype" else None),
                        mock.patch("subprocess.Popen", self.popen)):  # never runs the real wtype
            patcher.start()
            self.addCleanup(patcher.stop)

    def keys(self):
        return [c.args[0] for c in self.popen.call_args_list]

    def test_the_hello_message_says_slides_mode_is_on(self):
        link, sent = self.make_link(slides=True)
        self.assertTrue(sent[0]["slides"])
        self.assertFalse(sent[0]["os_pointer"])  # no touches / mouse: the page does its own clicks
        self.assertIsInstance(link.pointer, agent.SlidePointer)

    def test_the_hub_switches_slides_mode_on_and_off(self):
        touch = mock.Mock()
        with mock.patch.object(agent, "TouchPointer", return_value=touch):
            link, sent = self.make_link([
                {"t": "action", "kind": "down", "x": 1, "y": 1},
                {"t": "slides", "on": True},
                {"t": "action", "kind": "swipe", "detail": "right", "x": 1, "y": 1},
                {"t": "action", "kind": "down", "x": 1, "y": 1},
                {"t": "slides", "on": False},
                {"t": "action", "kind": "swipe", "detail": "left", "x": 1, "y": 1},
            ], touch_device="/dev/virtual_touchscreen")
        self.assertFalse(sent[0]["slides"])
        self.assertTrue(sent[0]["os_pointer"])
        # The touchscreen got the first press, a "hide" (lifting it) when slides mode began, then the swipe after it ended.
        self.assertEqual(["down", "hide", "swipe"], [c.args[0]["kind"] for c in touch.apply.call_args_list])
        self.assertEqual([["wtype", "-k", "Right"]], self.keys())  # only the swipe made in slides mode pressed a key
        states = [m for m in sent if m.get("t") == "slides_state"]
        self.assertEqual([True, False], [m["on"] for m in states])
        self.assertTrue(all(m["ok"] for m in states))
        self.assertEqual("wtype", states[0]["keys"])
        self.assertFalse(link.args.slides)  # a reconnect's hello says "off"
        self.assertIs(link.pointer, touch)

    def test_switching_on_twice_keeps_the_repeat_guards(self):
        link, sent = self.make_link([
            {"t": "slides", "on": True},
            {"t": "action", "kind": "swipe", "detail": "right"},
            {"t": "slides", "on": True},
            {"t": "action", "kind": "swipe", "detail": "left"},  # the hand travelling back: ignored
        ])
        self.assertEqual([["wtype", "-k", "Right"]], self.keys())
        self.assertTrue(link.args.slides)  # a reconnect's hello says "on"

    def test_without_a_way_to_press_keys_it_reports_the_problem_and_keeps_tracking(self):
        os.environ.pop("WAYLAND_DISPLAY")
        with mock.patch.dict(sys.modules, {"pyautogui": None}):  # "import pyautogui" fails
            link, sent = self.make_link([{"t": "slides", "on": True},
                                         {"t": "action", "kind": "swipe", "detail": "right"}])
        state = [m for m in sent if m.get("t") == "slides_state"][0]
        self.assertFalse(state["on"])
        self.assertFalse(state["ok"])
        self.assertIn("cannot press keys", state["error"])
        self.assertIsNone(link.pointer)
        self.assertEqual([], self.keys())


if __name__ == "__main__":
    unittest.main()
