#!/usr/bin/env python3
# ips.py: the project's one command-line tool (build, start/stop the hub, fake Pi, control calls over the hub's
# HTTP API). Standard library only, so it needs no installs. Run `python ips.py --help` for the command list.
"""ips: one small command-line tool to run and poke the Interactive Projection System.

  python ips.py build            compile the hub (needs CMake + a C++ compiler, see docs/RUNBOOK.md)
  python ips.py start            start the hub in the background
  python ips.py stop             stop the simulator and the hub (recording is flushed)
  python ips.py status           show what the hub sees
  python ips.py sim              start a fake Pi with 1 camera (--seconds N, --cams N)
  python ips.py pi-start         ON THE PI: hub + camera agent + fullscreen display in one go
  python ips.py install-autostart  ON THE PI: run pi-start automatically at desktop login
  python ips.py open             open the projected display page (and `open status` for the status page)
  python ips.py launch snake     switch app (browser | ai | snake | launcher | any URL)
  python ips.py home             back to the launcher
  python ips.py slides on|off    slides mode: left / right swipes press the arrow keys (also a launcher tile)
  python ips.py calibrate auto   map the camera onto the projected surface automatically (no hand needed)
  python ips.py calibrate        older way: point at 4 markers and pinch (`calibrate reset` clears calibration)
  python ips.py brightness 0.5   dim the projected image (0..1)
  python ips.py ai "question"    ask the AI through the hub (key stays in .env)
  python ips.py sessions         list recorded sessions
  python ips.py assets           list stored files (video, logs) from the database
  python ips.py migrate-uri URI  point every stored file at a new storage location (cloud switch)
  python ips.py bench            run the simulator for N seconds and print a latency table
  python ips.py test             run all unit tests (add --e2e for the end-to-end test too)
  python ips.py logs             tail the hub log
"""
import argparse
import json
import os
import shutil
import sqlite3
import subprocess
import sys
import time
import urllib.error
import urllib.request
import webbrowser

# Paths: the repo folder, data folder, the compiled hub program, files that remember the
# background processes' ids (pid files), and their log files.
ROOT = os.path.dirname(os.path.abspath(__file__))
DATA = os.path.join(ROOT, "data")
BUILD = os.path.join(ROOT, "build")
EXE = os.path.join(BUILD, "ipsd.exe" if os.name == "nt" else "ipsd")
HUB_PID = os.path.join(DATA, "hub.pid")
SIM_PID = os.path.join(DATA, "sim.pid")
AGENT_PID = os.path.join(DATA, "agent.pid")   # real camera agent started by pi-start
OVERLAY_PID = os.path.join(DATA, "overlay.pid")  # hand cursor drawn above every window, started by pi-start
OVERLAY_LOG = os.path.join(DATA, "logs", "overlay.log")
KIOSK_PID = os.path.join(DATA, "kiosk.pid")   # fullscreen browser started by pi-start
LOG = os.path.join(DATA, "logs", "hub.log")
SIM_LOG = os.path.join(DATA, "logs", "sim.log")
AGENT_LOG = os.path.join(DATA, "logs", "agent.log")
KIOSK_LOG = os.path.join(DATA, "logs", "kiosk.log")
# Python used for the camera agent: the Pi's .venv (made by setup.sh --pi, has MediaPipe) if present.
VENV_PY = os.path.join(ROOT, ".venv", "Scripts" if os.name == "nt" else "bin", "python.exe" if os.name == "nt" else "python")
AGENT_PY = VENV_PY if os.path.exists(VENV_PY) else sys.executable
# Where the hub listens (override with the IPS_URL environment variable).
BASE = os.environ.get("IPS_URL", "http://127.0.0.1:8080")


def tool_env():
    """PATH that contains the MSYS2 runtime DLLs the hub needs on Windows."""
    env = dict(os.environ)
    # On Windows the hub needs the MSYS2 runtime DLLs: put that folder first on PATH.
    if os.name == "nt":
        for d in (r"C:\msys64\ucrt64\bin", os.path.dirname(shutil.which("g++") or "")):
            if d and os.path.isdir(d):  # must come FIRST: other toolchains on PATH ship clashing DLLs
                env["PATH"] = d + os.pathsep + env["PATH"]
                break
    return env


# Call the hub's HTTP API: GET when no body is given, POST with JSON otherwise.
# Returns the parsed JSON, or None if the hub cannot be reached.
def api(path, body=None, timeout=5):
    data = None if body is None else json.dumps(body).encode()
    req = urllib.request.Request(BASE + path, data=data, method="POST" if body is not None else "GET")
    # A hub on another machine only accepts sensitive calls that carry the secret IPS_TOKEN (set it in your environment).
    if os.environ.get("IPS_TOKEN"):
        req.add_header("X-IPS-Token", os.environ["IPS_TOKEN"])
    try:
        with urllib.request.urlopen(req, timeout=timeout) as r:
            return json.loads(r.read().decode())
    # The hub answered with an error status: still return its JSON explanation if it sent one.
    except urllib.error.HTTPError as e:
        try:
            return json.loads(e.read().decode())
        except Exception:
            return {"ok": False, "error": "HTTP %d" % e.code}
    # Could not connect at all: the hub is not running.
    except (urllib.error.URLError, ConnectionError, OSError):
        return None


# True if the hub answers a quick status request.
def hub_up():
    return api("/api/status", timeout=1) is not None


# Stop with a friendly message when a command needs the hub but it is not running.
def need_hub():
    if not hub_up():
        sys.exit("hub is not running. Start it with: python ips.py start")


# Read a saved process id from a file (how we find the background hub / simulator).
def read_pid(p):
    try:
        return int(open(p).read().strip())
    except (OSError, ValueError):
        return None


# Is a process with this id still running? (Windows: tasklist; elsewhere: signal 0.)
def alive(pid):
    if not pid:
        return False
    if os.name == "nt":
        out = subprocess.run(["tasklist", "/FI", "PID eq %d" % pid], capture_output=True, text=True).stdout
        return str(pid) in out
    try:
        os.kill(pid, 0)
        return True
    except OSError:
        return False


# Force-stop a process and its children (Windows: taskkill /T; elsewhere: its whole process group).
def kill(pid):
    if os.name == "nt":
        subprocess.run(["taskkill", "/PID", str(pid), "/F", "/T"], capture_output=True)
    else:
        try:
            os.killpg(pid, 15)  # spawn() made the child a group leader, so this also stops its children
        except OSError:
            os.kill(pid, 15)


# Start a program in the background, detached from this terminal, sending its output to a log file,
# and remember its process id.
def spawn(cmd, log, pidfile):
    os.makedirs(os.path.dirname(log), exist_ok=True)
    out = open(log, "ab")
    # Windows-only flags that detach the child process from this console.
    flags = 0
    if os.name == "nt":
        flags = 0x00000008 | 0x00000200 | 0x08000000  # DETACHED | NEW_PROCESS_GROUP | NO_WINDOW
    # On Linux/macOS, start_new_session puts the child in its own session, so closing the terminal
    # or SSH connection (which sends a hang-up signal) does not kill it.
    p = subprocess.Popen(cmd, cwd=ROOT, stdout=out, stderr=out, stdin=subprocess.DEVNULL,
                         creationflags=flags, env=tool_env(), close_fds=True,
                         start_new_session=(os.name != "nt"))
    open(pidfile, "w").write(str(p.pid))
    return p.pid


# `build`: compile the hub and tests with CMake.
def cmd_build(a):
    # Find CMake (and Ninja, if installed), then configure and compile.
    cmake = shutil.which("cmake", path=tool_env()["PATH"])
    if not cmake:
        sys.exit("cmake not found. See docs/RUNBOOK.md, 'One-time setup'.")
    gen = ["-G", "Ninja"] if shutil.which("ninja", path=tool_env()["PATH"]) else []
    for c in ([cmake, "-S", ROOT, "-B", BUILD] + gen, [cmake, "--build", BUILD]):
        if subprocess.run(c, env=tool_env()).returncode:
            sys.exit("build failed")
    print("built", EXE)


# `start`: launch the hub in the background and wait until it answers.
def cmd_start(a):
    if hub_up():
        return print("hub already running at", BASE)
    if not os.path.exists(EXE):
        print("no build yet, building first...")
        cmd_build(a)
    spawn([EXE, "--config", os.path.join(ROOT, "config.json")], LOG, HUB_PID)
    # Wait up to about 8 seconds for the hub to start answering.
    for _ in range(40):
        if hub_up():
            print("hub running at", BASE)
            print("  display page:", BASE + "/ui/display.html")
            print("  status page :", BASE + "/status")
            return
        time.sleep(0.2)
    sys.exit("hub did not come up; see: python ips.py logs")


# `stop`: stop the simulator / camera agent / kiosk browser, then ask the hub to shut down cleanly
# (which saves recordings).
def cmd_stop(a):
    # Stop the hand sources and the kiosk first, if running.
    for pidfile, name in ((SIM_PID, "simulator"), (AGENT_PID, "camera agent"), (OVERLAY_PID, "cursor overlay"),
                          (KIOSK_PID, "kiosk browser")):
        pid = read_pid(pidfile)
        if pid and alive(pid):
            kill(pid)
            print(name, "stopped")
    if hub_up():
        api("/api/shutdown", {})
        for _ in range(25):
            if not hub_up():
                break
            time.sleep(0.2)
        print("hub stopped (recording flushed)")
    # Last resort: force-stop the hub if it did not exit by itself.
    pid = read_pid(HUB_PID)
    if pid and alive(pid):
        kill(pid)
        print("hub force-stopped")
    # Remove the leftover pid files.
    for p in (HUB_PID, SIM_PID, AGENT_PID, OVERLAY_PID, KIOSK_PID):
        if os.path.exists(p):
            os.remove(p)


# `status`: print a readable summary of /api/status (or the raw JSON with --json).
def cmd_status(a):
    s = api("/api/status")
    if not s:
        return print("hub: NOT running")
    if a.json:
        return print(json.dumps(s, indent=2))
    print("hub: running, up %.0fs, app=%s, displays=%d" % (s["uptime_s"], s["app"], s["displays"]))
    print("edge:", ("connected (%s), session #%s" % (s["edge_device"], s["session"])) if s["edge_connected"] else "not connected")
    print("fps %.1f | hub ms p50/p95 %.3f/%.3f | e2e ms p50/p95 %.1f/%.1f | track ms avg %.1f | dropped %d"
          % (s["fps_total"], s["hub_ms"]["p50"], s["hub_ms"]["p95"], s["e2e_ms"]["p50"], s["e2e_ms"]["p95"],
             s["track_ms_avg"], s["dropped"]))
    print("cameras:", {c: ("%d frames, calibrated=%s" % (v["frames"], v["calibrated"])) for c, v in s["cameras"].items()})
    last = (s.get("auto_calib") or {}).get("last")
    if (s.get("auto_calib") or {}).get("active"):
        print("surface calibration: running")
    elif last:
        parts = [("cam%d %s %.1f px rms" % (r["cam"], r.get("quality", "?"), r.get("rms_px", 0))) if r.get("ok")
                 else ("cam%d failed: %s" % (r.get("cam", -1), r.get("reason", "?"))) for r in last.get("results", [])]
        print("surface calibration (last):", "; ".join(parts) or "failed: %s" % last.get("error"))
    sl = s.get("slides") or {}
    agent_note = (sl.get("agent") or {}).get("error") or ""
    print("slides mode:", ("ON" + (" (presenting a deck: cursor and pinches off)" if sl.get("presenting") else ""))
          if sl.get("on") else "off", ("| agent: " + agent_note) if agent_note else "")
    print("gestures acted on:", s["gesture_counts"], "(engine in charge: %s)" % s.get("gesture_source", "hub"))
    if s.get("motion_frames"):
        print("engine comparison (detected, excluding cursor moves):")
        print("   our hub rules  :", s["compare"]["hub"])
        print("   Johnny's engine:", s["compare"]["edge"], " (%d frames carried his data)" % s["motion_frames"])
    print("storage:", s["blob_base"])


# `sim`: start the fake Pi (edge/agent.py with synthetic hands) in the background.
def cmd_sim(a):
    need_hub()
    pid = read_pid(SIM_PID)
    if pid and alive(pid):
        return print("simulator already running (pid %d). `python ips.py stop` ends it." % pid)
    # The simulator is the same agent program a real Pi runs, just with fake hands as its source.
    cmd = [sys.executable, os.path.join(ROOT, "edge", "agent.py"), "--source", "synthetic",
           "--cams", *[str(i) for i in range(a.cams)], "--seconds", str(a.seconds)]
    pid = spawn(cmd, SIM_LOG, SIM_PID)
    print("simulator started (pid %d), %d camera(s), %s" % (pid, a.cams, ("%ss" % a.seconds) if a.seconds else "until `stop`"))


TOUCH_DEV = "/dev/virtual_touchscreen"


# `pi-start`: everything on one machine (the Raspberry Pi): hub + camera agent + fullscreen display.
def cmd_pi_start(a):
    # 1. The hub.
    cmd_start(a)
    # 2. The hand source (real camera by default), talking to the local hub.
    pid = read_pid(AGENT_PID)
    if pid and alive(pid):
        print("camera agent already running (pid %d)" % pid)
    else:
        cmd = [AGENT_PY, os.path.join(ROOT, "edge", "agent.py"), "--hub", BASE.split("//", 1)[1],
               "--source", a.source, "--cams", *[str(c) for c in a.cams]]
        slides = a.slides or a.slides_reverse
        if a.os_pointer:
            cmd.append("--os-pointer")
        if slides:
            cmd.append("--slides-reverse" if a.slides_reverse else "--slides")
        if a.mirror:
            cmd.append("--mirror")
        # Real touches (clicks work in external websites too) when the virtual touchscreen is set up (~/ts.sh).
        # Also with --slides: slides mode can be switched off at runtime, and then pinches should touch again.
        if not a.no_touch and os.access(TOUCH_DEV, os.W_OK):
            cmd += ["--touch-device", TOUCH_DEV]
            print("virtual touchscreen found: pinches become real touches")
        elif not a.no_touch:
            print("no writable %s: clicks only work in our own pages (after a reboot run: sudo ~/ts.sh)" % TOUCH_DEV)
        # On-screen keyboard (squeekboard) while the Browser app is shown, so a pinch can type into Google.
        if not a.no_kiosk and shutil.which("squeekboard"):
            start_squeekboard()
            cmd += ["--keyboard-apps", "browser"]
        # Leaving the Browser restarts the (private) kiosk window, so the next visit starts without any site data.
        if not a.no_kiosk:
            cmd += ["--kiosk-reset-apps", "browser"]
        if a.video:
            cmd += ["--video", os.path.abspath(a.video)]
        cmd += ["--max-hands", str(a.max_hands)]
        if a.sensor_mode != "full":
            cmd += ["--sensor-mode", a.sensor_mode]
        pid = spawn(cmd, AGENT_LOG, AGENT_PID)
        print("camera agent started (pid %d): source %s, camera(s) %s  (log: %s)" % (pid, a.source, a.cams, AGENT_LOG))
    # 3. The hand cursor above every window (kiosk, Krita, the on-screen keyboard): a layer-shell overlay that
    #    needs the desktop's Wayland session and the system Python's GTK bindings.
    pid = read_pid(OVERLAY_PID)
    if pid and alive(pid):
        print("cursor overlay already running (pid %d)" % pid)
    elif os.environ.get("WAYLAND_DISPLAY") and os.path.exists("/usr/bin/python3"):
        pid = spawn(["/usr/bin/python3", os.path.join(ROOT, "edge", "cursor_overlay.py"), "--hub", BASE.split("//", 1)[1]],
                    OVERLAY_LOG, OVERLAY_PID)
        print("cursor overlay started (pid %d): the hand cursor is drawn above every window" % pid)
    overlay = bool(read_pid(OVERLAY_PID) and alive(read_pid(OVERLAY_PID)))
    # 4. The projected page in a fullscreen browser on this machine's display (the projector).
    if a.no_kiosk:
        return
    start_kiosk(overlay)


# `kiosk-restart`: restart only the kiosk browser. The agent runs it when the Browser app is left: the kiosk runs in
# private browsing, so a fresh start forgets every website's cookies and saved data (e.g. an old drawing).
KIOSK_PROFILES = ("kiosk-profile", "kiosk-profile-2")
KIOSK_PROFILE_FILE = os.path.join(DATA, "kiosk-profile-in-use")


def kiosk_displays():
    st = api("/api/status", timeout=2)
    return st.get("displays", 0) if isinstance(st, dict) else 0


def cmd_kiosk_restart(a):
    old = read_pid(KIOSK_PID)
    overlay = bool(read_pid(OVERLAY_PID) and alive(read_pid(OVERLAY_PID)))
    try:
        current = open(KIOSK_PROFILE_FILE).read().strip()
    except OSError:
        current = KIOSK_PROFILES[0]
    nxt = KIOSK_PROFILES[1] if current == KIOSK_PROFILES[0] else KIOSK_PROFILES[0]
    before = kiosk_displays()
    if os.path.exists(KIOSK_PID):
        os.remove(KIOSK_PID)
    start_kiosk(overlay, nxt)
    new = read_pid(KIOSK_PID)
    if new and alive(new):
        for _ in range(200):
            if kiosk_displays() > before:
                time.sleep(1.5)
                break
            time.sleep(0.1)
    if old and alive(old) and old != new:
        kill(old)
        for _ in range(50):
            if not alive(old):
                break
            time.sleep(0.1)
    if shutil.which("busctl"):
        for delay in (0.5, 1.5, 3.0):
            time.sleep(delay)
            subprocess.run(["busctl", "--user", "call", "sm.puri.OSK0", "/sm/puri/OSK0", "sm.puri.OSK0", "SetVisible",
                            "b", "false"], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)


def start_kiosk(overlay, profile_name="kiosk-profile"):
    pid = read_pid(KIOSK_PID)
    if pid and alive(pid):
        return print("kiosk browser already running (pid %d)" % pid)
    url = BASE + "/ui/display.html" + ("?overlay=1" if overlay else "")  # the page then hides its own cursor
    profile = os.path.join(DATA, profile_name)
    # Chromium-family browsers and Firefox take different flags for "fullscreen, no toolbars".
    chromium_flags = ["--kiosk", "--noerrdialogs", "--disable-infobars", "--no-first-run",
                      "--password-store=basic", "--user-data-dir=" + profile]
    # Firefox runs as a normal window, not --kiosk: a fullscreen window would hide the on-screen keyboard (labwc
    # draws fullscreen windows above it). The window has app id "ips-kiosk"; a labwc window rule
    # (~/.config/labwc/rc.xml) moves it to 0,0 at the full screen size without a title bar, and the profile's
    # userChrome.css hides the toolbars, so it looks like the kiosk and page pixels stay screen pixels.
    firefox_flags = ["--no-remote", "--profile", profile, "--name", "ips-kiosk"]
    candidates = [(b, chromium_flags) for b in ("chromium-browser", "chromium", "google-chrome", "msedge")] + \
                 [(b, firefox_flags) for b in ("firefox", "firefox-esr")]
    found = next(((b, f) for b, f in candidates if shutil.which(b)), None)
    if not found:
        return print("no browser found (looked for chromium, google-chrome, firefox). Install one with "
                     "`sudo apt install -y chromium`, or open %s fullscreen (F11) in any browser yourself." % url)
    browser, flags = found
    os.makedirs(profile, exist_ok=True)  # Firefox needs the profile folder to exist
    if browser.startswith("firefox"):
        prepare_firefox_kiosk_profile(profile)
    pid = spawn([browser] + flags + [url], KIOSK_LOG, KIOSK_PID)
    open(KIOSK_PROFILE_FILE, "w").write(profile_name)
    print("kiosk browser started (pid %d). `python3 ips.py stop` ends everything." % pid)


# Make a Firefox profile look like a kiosk without fullscreen: no toolbars or tabs, no first-run / restore pages.
def prepare_firefox_kiosk_profile(profile):
    prefs = {
        "toolkit.legacyUserProfileCustomizations.stylesheets": True,  # read chrome/userChrome.css
        "browser.tabs.inTitlebar": 1,              # no separate title bar (the tab strip is hidden below)
        "browser.shell.checkDefaultBrowser": False,
        "browser.aboutwelcome.enabled": False,
        "browser.startup.homepage_override.mstone": "ignore",
        "startup.homepage_welcome_url": "",
        "browser.sessionstore.resume_from_crash": False,
        "datareporting.policy.dataSubmissionEnabled": False,
        "browser.translations.automaticallyPopup": False,
        "full-screen-api.warning.timeout": 0,
        "browser.privatebrowsing.autostart": True,  # websites' cookies and saved data live only until the restart
        "ui.click_hold_context_menus": False,      # a long press is not a right click
        "dom.event.contextmenu.enabled": False,    # pages cannot open their own menus on a long press either
        "extensions.screenshots.disabled": True,   # no screenshot bar (it showed up after a stray menu pick)
        "browser.gesture.swipe.left": "",          # no back / forward on touch swipes
        "browser.gesture.swipe.right": "",
    }
    with open(os.path.join(profile, "user.js"), "w") as f:
        for k, v in prefs.items():
            f.write("user_pref(%s, %s);\n" % (json.dumps(k), json.dumps(v)))
    os.makedirs(os.path.join(profile, "chrome"), exist_ok=True)
    with open(os.path.join(profile, "chrome", "userChrome.css"), "w") as f:
        f.write("/* written by ips.py pi-start: hide all browser chrome (tabs, address bar, bookmarks) */\n"
                "#navigator-toolbox, #sidebar-box, #sidebar-main { visibility: collapse !important; }\n"
                "/* no right-click / long-press menu: a held pinch must not open it */\n"
                "#contentAreaContextMenu { display: none !important; }\n")


# Start the desktop's on-screen keyboard if it is not running yet. It stays hidden until the agent asks for it (the
# Browser app), and it keeps running after `stop` like any other desktop program.
def start_squeekboard():
    if subprocess.run(["pgrep", "-x", "squeekboard"], stdout=subprocess.DEVNULL).returncode == 0:
        return
    subprocess.Popen(["squeekboard"], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
                     stdin=subprocess.DEVNULL, start_new_session=True)
    print("on-screen keyboard (squeekboard) started; it pops up in the Browser app")


# `install-autostart`: start everything when the Pi's desktop logs in (Linux desktop autostart entry).
def cmd_autostart(a):
    path = os.path.join(os.path.expanduser("~"), ".config", "autostart", "ips.desktop")
    if a.remove:
        if os.path.exists(path):
            os.remove(path)
        return print("autostart removed")
    if os.name == "nt":
        sys.exit("install-autostart is for the Raspberry Pi / Linux desktop")
    os.makedirs(os.path.dirname(path), exist_ok=True)
    cams = " ".join(str(c) for c in a.cams)
    extra = "".join(" --" + name.replace("_", "-") for name in ("os_pointer", "slides", "slides_reverse", "mirror")
                    if getattr(a, name))
    if a.sensor_mode != "full":
        extra += " --sensor-mode " + a.sensor_mode
    with open(path, "w") as f:
        f.write("[Desktop Entry]\nType=Application\nName=Interactive Projection System\n"
                "Exec=%s %s pi-start --source %s --cams %s%s\nX-GNOME-Autostart-enabled=true\n"
                % (sys.executable, os.path.join(ROOT, "ips.py"), a.source, cams, extra))
    print("autostart installed:", path, "\nIt runs `ips.py pi-start` at desktop login. Remove with: install-autostart --remove")


# `open`: open the projected display page (or the status page) in the default browser.
def cmd_open(a):
    need_hub()
    webbrowser.open(BASE + ("/status" if a.page == "status" else "/ui/display.html"))


# `launch`: switch the app shown on the projector.
def cmd_launch(a):
    need_hub()
    print(api("/api/launch", {"app": a.app}))


# `slides`: switch slides mode on / off (left / right swipes press the arrow keys on the Pi), or show it.
def cmd_slides(a):
    need_hub()
    r = api("/api/slides", {"on": a.state == "on"}) if a.state in ("on", "off") else api("/api/slides")
    if not r:
        return print("no answer from the hub")
    print("slides mode:", "ON" if r.get("on") else "off", "(presenting a deck)" if r.get("presenting") else "")
    agent = r.get("agent")
    if agent and agent.get("error"):
        print("agent:", agent["error"])
    elif r.get("on") and not agent:
        print("(no answer from the camera agent yet: is it running? `python3 ips.py status` shows it)")


# `home`: go back to the launcher.
def cmd_home(a):
    need_hub()
    api("/api/home", {})
    print("ok")


# `calibrate`:
#   auto     the projector shows a marker pattern and the camera agent measures it (edge/surface_calib.py); waits
#            for the result and prints its accuracy. Needs the agent running (pi-start).
#   cancel   give up a running automatic calibration (takes the pattern down)
#   pattern / hide   show / hide the pattern without measuring (to record a calibration video; see tools/surface_calib.py)
#   start    the older way: point at four yellow dots and pinch at each
#   reset    forget the calibration (cameras go back to plain scaling)
def cmd_calibrate(a):
    need_hub()
    if a.action in ("pattern", "hide"):
        cmd = [AGENT_PY, os.path.join(ROOT, "tools", "surface_calib.py"), "pattern"] + (["--hide"] if a.action == "hide" else [])
        sys.exit(subprocess.run(cmd, env=dict(os.environ, IPS_URL=BASE)).returncode)
    if a.action == "auto":
        return calibrate_auto(a.timeout)
    if a.action == "cancel":
        api("/api/calibrate/cancel", {})
        return print("automatic calibration cancelled")
    api("/api/calibrate/" + ("reset" if a.action == "reset" else "start"), {})
    print("calibration markers shown; point at each yellow dot and pinch" if a.action != "reset" else "calibration cleared")


# Run the automatic surface calibration and report the outcome per camera.
def calibrate_auto(timeout):
    r = api("/api/calibrate/auto", {})
    if not r or not r.get("ok"):
        sys.exit("cannot calibrate: %s" % ((r or {}).get("error") or "no answer from the hub"))
    rid = r["id"]
    print("pattern on the projector; measuring with the camera (keep the view clear)...", flush=True)
    end = time.time() + timeout
    last = None
    while time.time() < end:
        time.sleep(0.5)
        s = api("/api/status") or {}
        last = (s.get("auto_calib") or {}).get("last")
        if last and last.get("id") == rid:
            break
    else:
        api("/api/calibrate/cancel", {})
        sys.exit("no answer from the camera agent within %d s; calibration cancelled.\n"
                 "Is the agent running with a camera or video source? See `python3 ips.py logs` and data/logs/agent.log" % timeout)
    for res in last.get("results", []):
        if res.get("ok"):
            print("camera %d: calibrated (%s): %d/%d markers, error %.1f px rms (%.1f px worst)" % (
                res["cam"], res.get("quality", "?"), res.get("markers", 0), res.get("of", 0),
                res.get("rms_px", 0), res.get("max_px", 0)))
            if res.get("quality") == "poor":
                print("  the fit is usable but loose: is the surface flat? Is the whole picture in the camera's view?")
        else:
            print("camera %d: FAILED: %s" % (res.get("cam", -1), res.get("reason", "unknown")))
    if not last.get("ok"):
        print("hints: the camera must see the projected picture; dim room light helps; check with "
              "`python3 ips.py calibrate pattern` and a photo from the camera, then `calibrate hide`")
        sys.exit(1)


# `brightness`: dim the projected image (0 = black, 1 = full).
def cmd_brightness(a):
    need_hub()
    api("/api/brightness", {"value": a.value})
    print("ok")


# `ai`: ask the AI through the hub; the API key stays in the hub's .env file.
def cmd_ai(a):
    need_hub()
    r = api("/api/ai", {"prompt": " ".join(a.prompt)}, timeout=60)
    print(r.get("text") if r and r.get("ok") else "AI unavailable: %s" % (r or {}).get("error", "no response"))


# `sessions`: list recorded sessions from the database.
def cmd_sessions(a):
    need_hub()
    for s in api("/api/sessions"):
        print("#%-3d %s -> %s  %s (%s)" % (s["id"], s["started_utc"], s["ended_utc"] or "running", s["device"], s["source"]))


# `assets`: list stored files (video, event logs) from the database index.
def cmd_assets(a):
    need_hub()
    rows = api("/api/assets" + ("?kind=" + a.kind if a.kind else ""))
    for r in rows:
        print("#%-3d s%-3d %-14s %9d B  %s" % (r["id"], r["session_id"], r["kind"], r["bytes"], r["uri"]))
    print(len(rows), "asset(s)")


# `migrate-uri`: rewrite every stored file's URI from its key onto a new base location
# (only needed if the storage location ever moves).
def cmd_migrate(a):
    db = os.path.join(DATA, "ips.db")
    # Open the catalog database directly (no hub needed).
    con = sqlite3.connect(db)
    base = a.new_base.rstrip("/")
    n = con.execute("SELECT COUNT(*) FROM assets").fetchone()[0]
    if a.dry_run:
        for key, in con.execute("SELECT key FROM assets LIMIT 3"):
            print("would set uri =", base + "/" + key)
        return print(n, "row(s) would change")
    # Rebuild each URI as <new base>/<key>; the key (path inside the store) never changes.
    con.execute("UPDATE assets SET uri = ? || '/' || key", (base,))
    con.commit()
    print("%d row(s) now point at %s\nAlso copy the files there and set blob_uri in config.json." % (n, base))


# `bench`: run the simulator for a while and print latency / throughput numbers.
def cmd_bench(a):
    need_hub()
    # Remember the frame counters first so we can report only this run's frames.
    before = api("/api/status")
    print("running %ds, %d camera(s) of synthetic hands..." % (a.seconds, a.cams))
    subprocess.run([sys.executable, os.path.join(ROOT, "edge", "agent.py"), "--source", "synthetic",
                    "--cams", *[str(i) for i in range(a.cams)], "--seconds", str(a.seconds), "--fps", str(a.fps)],
                   stdout=subprocess.DEVNULL)
    time.sleep(0.5)
    s = api("/api/status")
    frames = sum(c["frames"] for c in s["cameras"].values()) - sum(c["frames"] for c in before["cameras"].values())
    print("\n  frames received        : %d (%.1f/s)" % (frames, frames / a.seconds))
    print("  hub processing ms      : p50 %.3f   p95 %.3f   (parse + fuse + recognize + send)" % (s["hub_ms"]["p50"], s["hub_ms"]["p95"]))
    print("  end-to-end ms          : p50 %.2f   p95 %.2f   (agent timestamp -> action; same machine, so clocks agree)" % (s["e2e_ms"]["p50"], s["e2e_ms"]["p95"]))
    print("  dropped (seq gaps)     : %d" % s["dropped"])
    print("  gestures               : %s" % s["gesture_counts"])
    print("\nThese are loopback numbers with fake hands. Real latency needs the Pi, camera, and projector.")


# `test`: run the C++ unit tests (building first if needed).
def cmd_test(a):
    exe = os.path.join(BUILD, "ips_tests.exe" if os.name == "nt" else "ips_tests")
    if not os.path.exists(exe):
        cmd_build(a)
    py = AGENT_PY  # the Pi's .venv when present (so tests that need MediaPipe / OpenCV can run), else this Python
    suites = [("C++ hub tests", [exe]),
              ("Python agent + motion tests", [py, "-m", "unittest", "discover", "-s", os.path.join(ROOT, "edge", "tests")]),
              ("Johnny's own tracker tests", [py, "-m", "unittest", "discover", "-s",
                                              os.path.join(ROOT, "edge", "pi_hand_tracking_v2", "tests")])]
    if a.e2e:
        suites.append(("End-to-end (real hub + agent)", [py, os.path.join(ROOT, "tests", "e2e.py")]))
    failed = []
    for name, cmd in suites:
        print("\n===== %s =====" % name, flush=True)
        if subprocess.run(cmd, env=tool_env(), cwd=ROOT).returncode:
            failed.append(name)
    print("\n" + ("ALL TEST SUITES PASSED (%d)" % len(suites) if not failed else "FAILED: " + ", ".join(failed)))
    sys.exit(1 if failed else 0)


# `logs`: print the last lines of the hub's log file.
def cmd_logs(a):
    if not os.path.exists(LOG):
        return print("no log yet")
    lines = open(LOG, "rb").read().decode(errors="replace").splitlines()
    print("\n".join(lines[-a.n:]))


# Define every sub-command and its arguments, then run the one that was typed.
def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest="cmd", required=True)

    def add(name, fn, *args):
        p = sub.add_parser(name)
        for a_, kw in args:
            p.add_argument(a_, **kw)
        p.set_defaults(fn=fn)
        return p

    add("build", cmd_build)
    add("start", cmd_start)
    add("stop", cmd_stop)
    add("kiosk-restart", cmd_kiosk_restart)
    add("status", cmd_status, ("--json", dict(action="store_true")))
    add("sim", cmd_sim, ("--seconds", dict(type=float, default=0)), ("--cams", dict(type=int, default=1)))
    pi_args = (("--source", dict(default="picamera", choices=["picamera", "camera", "synthetic", "video"])),
               ("--video", dict(default="", help="video or photo file for --source video")),
               ("--cams", dict(type=int, nargs="+", default=[0])),
               ("--os-pointer", dict(action="store_true")),
               ("--slides", dict(action="store_true", help="start in slides mode: left / right swipes press the arrow keys "
                                                          "(switch it at any time: launcher tile or `ips.py slides on|off`)")),
               ("--slides-reverse", dict(action="store_true", help="slideshow control with swipe left = next slide")),
               ("--mirror", dict(action="store_true", help="flip the camera image (use when you face the camera)")),
               ("--no-touch", dict(action="store_true", help="do not use the virtual touchscreen even if it is set up")),
               ("--max-hands", dict(type=int, choices=[1, 2], default=1, help="hands to track (2 enables two-hand zoom, uses more CPU)")),
               ("--sensor-mode", dict(default="full", choices=["full", "auto"],
                                      help="Pi camera: full = whole field of view (default); auto = libcamera's choice (a center crop)")))
    add("pi-start", cmd_pi_start, *pi_args, ("--no-kiosk", dict(action="store_true")))
    add("install-autostart", cmd_autostart, *pi_args, ("--remove", dict(action="store_true")))
    add("open", cmd_open, ("page", dict(nargs="?", default="display", choices=["display", "status"])))
    add("launch", cmd_launch, ("app", dict()))
    add("home", cmd_home)
    add("slides", cmd_slides, ("state", dict(nargs="?", default="status", choices=["on", "off", "status"])))
    add("calibrate", cmd_calibrate, ("action", dict(nargs="?", default="start",
                                                    choices=["auto", "start", "reset", "cancel", "pattern", "hide"])),
        ("--timeout", dict(type=int, default=25, help="calibrate auto: seconds to wait for the camera agent")))
    add("brightness", cmd_brightness, ("value", dict(type=float)))
    add("ai", cmd_ai, ("prompt", dict(nargs="+")))
    add("sessions", cmd_sessions)
    add("assets", cmd_assets, ("--kind", dict(default="")))
    add("migrate-uri", cmd_migrate, ("new_base", dict()), ("--dry-run", dict(action="store_true")))
    add("bench", cmd_bench, ("--seconds", dict(type=int, default=15)), ("--cams", dict(type=int, default=1)),
        ("--fps", dict(type=float, default=30)))
    add("test", cmd_test, ("--e2e", dict(action="store_true", help="also run the end-to-end test (starts a real hub on port 8099)")))
    add("logs", cmd_logs, ("-n", dict(type=int, default=30)))
    a = ap.parse_args()
    a.fn(a)


if __name__ == "__main__":
    main()
