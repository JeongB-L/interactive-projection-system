# edge/tests/test_keyboard.py
# The agent's on-screen keyboard (OnScreenKeyboard, --keyboard-apps) and thumbs gestures (ThumbsWatcher hold logic):
# the keyboard is hidden on every app switch, shown by thumbs up and hidden by thumbs down only inside the listed apps,
# and never touched without apps or busctl. subprocess.Popen is replaced, nothing runs; MediaPipe is not needed.
import contextlib
import io
import subprocess
import unittest
from unittest import mock

from helpers import agent


def keyboard(apps):
    with mock.patch.object(agent.shutil, "which", return_value="/usr/bin/busctl"):
        return agent.OnScreenKeyboard(apps)


def calls_of(fn):
    calls = []
    with mock.patch.object(subprocess, "Popen", side_effect=lambda cmd, **kw: calls.append(cmd)), \
            contextlib.redirect_stdout(io.StringIO()):
        fn()
    return calls


class Keyboard(unittest.TestCase):
    def test_hidden_on_switch_thumbs_only_in_listed_apps(self):
        kb = keyboard("browser")

        def run():
            kb.gesture("Thumb_Up")      # launcher not entered yet / not a keyboard app: ignored
            kb.app_changed("browser")   # hidden
            kb.gesture("Thumb_Up")      # shown
            kb.gesture("Thumb_Down")    # hidden
            kb.gesture("Open_Palm")     # ignored
            kb.app_changed("snake")     # hidden
            kb.gesture("Thumb_Up")      # ignored outside the browser
        self.assertEqual([c[-1] for c in calls_of(run)], ["false", "true", "false", "false"])

    def test_call_is_squeekboard_set_visible(self):
        kb = keyboard(" browser , ai ")
        kb.app = "ai"
        self.assertEqual(calls_of(lambda: kb.gesture("Thumb_Up")),
                         [["/usr/bin/busctl", "--user", "call", "sm.puri.OSK0", "/sm/puri/OSK0", "sm.puri.OSK0",
                           "SetVisible", "b", "true"]])

    def test_off_without_apps_or_busctl(self):
        kb = agent.OnScreenKeyboard("")
        self.assertEqual(calls_of(lambda: (kb.app_changed("browser"), kb.gesture("Thumb_Up"))), [])
        with mock.patch.object(agent.shutil, "which", return_value=None):
            kb = agent.OnScreenKeyboard("browser")
        self.assertEqual(calls_of(lambda: (kb.app_changed("browser"), kb.gesture("Thumb_Up"))), [])


class ThumbsHold(unittest.TestCase):
    def watcher(self, fired):
        w = agent.ThumbsWatcher.__new__(agent.ThumbsWatcher)  # skip MediaPipe; only the hold logic is tested
        w.on_gesture, w.hold_s, w.cand, w.since, w.fired = fired.append, 0.5, None, 0.0, False
        return w

    def test_fires_once_per_hold_and_again_after_the_hand_changes(self):
        fired = []
        w = self.watcher(fired)
        for label, t in [("Thumb_Up", 0.0), ("Thumb_Up", 0.3), ("Thumb_Up", 0.6), ("Thumb_Up", 0.9),
                         (None, 1.0), ("Thumb_Up", 1.1), ("Thumb_Up", 1.7), ("Thumb_Down", 1.8), ("Thumb_Down", 2.4)]:
            w.step(label, t)
        self.assertEqual(fired, ["Thumb_Up", "Thumb_Up", "Thumb_Down"])

    def test_short_flicker_does_not_fire(self):
        fired = []
        w = self.watcher(fired)
        for label, t in [("Thumb_Down", 0.0), ("Thumb_Down", 0.2), (None, 0.3), ("Thumb_Down", 0.4)]:
            w.step(label, t)
        self.assertEqual(fired, [])


if __name__ == "__main__":
    unittest.main()
