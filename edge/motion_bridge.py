# edge/motion_bridge.py
# ---------------------------------------------------------------------------
# WHAT THIS FILE DOES
#   Connects Johnny's hand tracker (kept untouched in edge/pi_hand_tracking_v2/) to our agent.
#   It loads two things from his folder WITHOUT modifying them:
#     - tracker.py : the MotionEngine (hand IDs, smoothing, prediction, pinch / swipe / zoom events)
#     - main.py    : the LatestFrameCamera (a capture thread that always hands over the newest frame)
#   and adds one small class, MotionBridge, that runs the MotionEngine on the hand landmarks our
#   agent already produces, so the hub receives BOTH our raw landmarks and Johnny's motion events.
# ---------------------------------------------------------------------------
import importlib.util
import os
import sys
import types

HERE = os.path.dirname(os.path.abspath(__file__))
V2_DIR = os.path.join(HERE, "pi_hand_tracking_v2")


# Load one of Johnny's files as a module, by path, under the given module name.
# The module is registered in sys.modules BEFORE it runs (required by dataclasses inside it).
def _load(name, filename):
    path = os.path.join(V2_DIR, filename)
    spec = importlib.util.spec_from_file_location(name, path)
    mod = importlib.util.module_from_spec(spec)
    sys.modules[name] = mod
    spec.loader.exec_module(mod)
    return mod


# Johnny's tracker.py (pure Python, no dependencies). Loaded once, under the name "tracker", because his
# main.py does "from tracker import ..." and finds it in sys.modules.
def tracker_module():
    if "tracker" not in sys.modules or not hasattr(sys.modules["tracker"], "MotionEngine"):
        _load("tracker", "tracker.py")
    return sys.modules["tracker"]


# Johnny's LatestFrameCamera class (needs picamera2 or OpenCV only when .start() is called).
def camera_class():
    tracker_module()
    if "pi_v2_main" not in sys.modules:
        _load("pi_v2_main", "main.py")
    return sys.modules["pi_v2_main"].LatestFrameCamera


# Runs Johnny's MotionEngine on our hand dictionaries, one engine per camera (each keeps its own hand IDs).
class MotionBridge:
    def __init__(self, max_hands=2):
        self.t = tracker_module()
        self.max_hands = max_hands
        self.engines = {}

    # Process one frame from one camera. `hands` is our list of {"right", "score", "pts": [[x,y,z] * 21]},
    # `t_s` is the frame time in seconds (any steady clock; only differences matter).
    # Returns a small JSON-friendly dict: tracked hands, how many were detected, and the events.
    def process(self, cam, hands, t_s):
        engine = self.engines.get(cam)
        if engine is None:
            engine = self.engines[cam] = self.t.MotionEngine(self.max_hands)
        detections = []
        for h in hands[:self.max_hands]:
            pts = h.get("pts", [])
            if len(pts) != 21:
                continue  # malformed hand: ignore it rather than crash the stream
            # HandDetection.from_landmarks wants objects with .x and .y
            points = [types.SimpleNamespace(x=p[0], y=p[1]) for p in pts]
            detections.append(self.t.HandDetection.from_landmarks(points, "Right" if h.get("right", True) else "Left"))
        out = engine.update(detections, t_s)
        return {"hands": out["hands"], "detected_hands": out["detected_hands"], "events": out["events"]}

    # Forget all hand IDs (used when a new session starts).
    def reset(self):
        self.engines.clear()


# ---------------------------------------------------------------- full field of view (Pi cameras)
# Without a sensor setting, libcamera picks the sensor mode closest to the requested picture size. For an 848x480
# picture on the Camera Module 3 (imx708) that is the 1536x864 mode, which is a CENTER CROP of the sensor (~2/3 of
# the field of view): the outer third of the projected screen is never seen. The code below picks a sensor mode
# that reads the whole sensor (binned) instead, and applies it WITHOUT editing Johnny's main.py.

# Pick a full-field-of-view sensor mode from Picamera2's `sensor_modes` list.
# Full field of view = the largest crop_limits area (the part of the sensor the mode reads). Among those modes keep
# the ones fast enough for `fps`, prefer one at least as big as the wanted picture `size`, then the smallest (cheaper,
# faster to read out). Returns the mode dict, or None if no full-field-of-view mode can deliver `fps`.
def pick_full_fov_mode(modes, size, fps):
    modes = [m for m in modes or [] if m.get("size") and m.get("crop_limits")]
    if not modes:
        return None
    area = lambda m: m["crop_limits"][2] * m["crop_limits"][3]
    widest = max(area(m) for m in modes)
    full = [m for m in modes if area(m) >= 0.98 * widest]  # tolerate a few pixels of difference between modes
    fast = [m for m in full if m.get("fps", 0) >= fps - 0.5]
    if not fast:
        return None
    big_enough = lambda m: m["size"][0] >= size[0] and m["size"][1] >= size[1]
    return min(fast, key=lambda m: (not big_enough(m), m["size"][0] * m["size"][1], -m.get("bit_depth", 0)))


# Text for the log line, e.g. "2304x1296 10-bit".
def describe_mode(mode):
    text = "%dx%d" % tuple(mode["size"])
    return text + (" %d-bit" % mode["bit_depth"] if mode.get("bit_depth") else "")


# Wrap Johnny's camera class so its Pi-camera backend uses a full-field-of-view sensor mode.
# Hook: during start(), `picamera2.Picamera2` is temporarily replaced by a subclass whose create_video_configuration
# adds sensor={"output_size", "bit_depth"} for the chosen mode. Johnny's start() does `from picamera2 import
# Picamera2` at call time, so it builds that subclass; the rest of his code runs unchanged. If choosing the mode
# fails, or the camera refuses the configuration, a warning is logged and his original configuration is used.
def full_fov_camera(Camera, log=None):
    log = log or (lambda msg: print(msg, flush=True))

    class FullFovCamera(Camera):
        def start(self):
            if getattr(self, "backend", None) != "picamera2":  # (test stand-ins may not have .backend)
                return super().start()
            try:
                import picamera2
            except ImportError:
                return super().start()  # his start() reports the missing package
            original = picamera2.Picamera2
            cam = self
            fallback = "using the default sensor mode, which may crop the field of view"

            class FullFovPicamera2(original):
                _ips_plain = None  # (args, kwargs) of the configuration without our sensor setting

                def create_video_configuration(self, *args, **kwargs):
                    if not kwargs.get("sensor"):
                        try:
                            mode = pick_full_fov_mode(self.sensor_modes, (cam.width, cam.height), cam.fps)
                            if mode is None:
                                log("camera %d: no full-field-of-view sensor mode reaches %s fps; %s" % (cam.index, cam.fps, fallback))
                        except Exception as exc:
                            log("camera %d: could not read the sensor modes (%s); %s" % (cam.index, exc, fallback))
                            mode = None
                        if mode is not None:
                            self._ips_plain = (args, dict(kwargs))
                            kwargs["sensor"] = {"output_size": tuple(mode["size"]), "bit_depth": mode["bit_depth"]}
                            log("camera %d: sensor mode %s (full field of view)" % (cam.index, describe_mode(mode)))
                    return super().create_video_configuration(*args, **kwargs)

                def configure(self, camera_config=None):
                    try:
                        return super().configure(camera_config)
                    except Exception as exc:
                        if self._ips_plain is None:
                            raise
                        args, kwargs = self._ips_plain
                        self._ips_plain = None
                        log("camera %d: the full-field-of-view mode was refused (%s); %s" % (cam.index, exc, fallback))
                        return super().configure(super().create_video_configuration(*args, **kwargs))

            picamera2.Picamera2 = FullFovPicamera2
            try:
                return super().start()
            finally:
                picamera2.Picamera2 = original

    FullFovCamera.__name__ = Camera.__name__
    return FullFovCamera
