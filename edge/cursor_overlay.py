#!/usr/bin/python3
# edge/cursor_overlay.py
# ---------------------------------------------------------------------------
# WHAT THIS FILE DOES
#   Draws the pink hand cursor in front of EVERYTHING on the Pi's screen: the kiosk page, other windows (Krita), the
#   on-screen keyboard and the panel. The projected page can only draw inside its own window, so this is a separate
#   small click-through surface on the compositor's "overlay" layer (wlr layer-shell, via libgtk-layer-shell loaded
#   with ctypes, because the GtkLayerShell typelib is not installed on the Pi), drawn with GTK CSS.
#   It connects to the hub like a projected page (/display) and follows the same "action" messages: move / down / up
#   move and fill the cursor, hide hides it. It also hides it while a slide deck is presenting or the calibration
#   pattern is up (the cursor must not cover the markers).
#   Started by `python3 ips.py pi-start`; runs with the system Python (python3-gi), not the venv.
#   Usage: python3 edge/cursor_overlay.py --hub 127.0.0.1:8080
# ---------------------------------------------------------------------------
import argparse
import ctypes
import json
import os
import sys
import threading
import time

import gi

gi.require_version("Gtk", "3.0")
from gi.repository import GLib, Gtk  # noqa: E402

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from wsclient import WS, WSClosed  # noqa: E402

SIZE = 28  # same look as display.html's #cursor: 28 px circle, 3 px rose border, light fill (solid when pressed)
CSS = b"""
window { background: transparent; }
#dot { border-radius: 50%; border: 3px solid #e11d48; background: rgba(225,29,72,.25); }
#dot.down { background: #e11d48; }
"""

P, I = ctypes.c_void_p, ctypes.c_int


def c_lib(name, funcs):
    lib = ctypes.CDLL(name)
    for fn, (res, args) in funcs.items():
        getattr(lib, fn).restype = res
        getattr(lib, fn).argtypes = args
    return lib


# libgtk-layer-shell through ctypes (the Pi has the library but not its GObject typelib).
def layer_shell():
    return c_lib("libgtk-layer-shell.so.0", {
        "gtk_layer_is_supported": (I, []),
        "gtk_layer_init_for_window": (None, [P]),
        "gtk_layer_set_layer": (None, [P, I]),
        "gtk_layer_set_anchor": (None, [P, I, I]),
        "gtk_layer_set_margin": (None, [P, I, I]),
        "gtk_layer_set_exclusive_zone": (None, [P, I]),
        "gtk_layer_set_keyboard_interactivity": (None, [P, I]),
        "gtk_layer_set_namespace": (None, [P, ctypes.c_char_p]),
    })


# The C pointer behind a PyGObject object.
def gobject_ptr(obj):
    get = ctypes.pythonapi.PyCapsule_GetPointer
    get.restype = P
    get.argtypes = [ctypes.py_object, ctypes.c_char_p]
    return get(obj.__gpointer__, None)


# An empty input region on the window's GdkWindow: touches and clicks go to whatever is underneath. Done in C
# because PyGObject's cairo support (python3-gi-cairo) is not installed on the Pi.
def click_through(gdk_window):
    cairo = c_lib("libcairo.so.2", {"cairo_region_create": (P, []), "cairo_region_destroy": (None, [P])})
    gdk = c_lib("libgdk-3.so.0", {"gdk_window_input_shape_combine_region": (None, [P, P, I, I])})
    region = cairo.cairo_region_create()
    gdk.gdk_window_input_shape_combine_region(gobject_ptr(gdk_window), region, 0, 0)
    cairo.cairo_region_destroy(region)


class Overlay(Gtk.Window):
    """A 28 px layer-shell surface on the overlay layer, anchored to the screen's top-left corner; moving the cursor
    changes its margins. Exclusive zone -1: panels and the keyboard do not shift it, 0,0 is the screen's corner."""

    LEFT, RIGHT, TOP, BOTTOM = 0, 1, 2, 3

    def __init__(self):
        super().__init__()
        self.ls = layer_shell()
        if not self.ls.gtk_layer_is_supported():
            sys.exit("cursor overlay: the compositor has no layer-shell support")
        self.w = gobject_ptr(self)
        ls, w = self.ls, self.w
        ls.gtk_layer_init_for_window(w)
        ls.gtk_layer_set_namespace(w, b"ips-cursor")
        ls.gtk_layer_set_layer(w, 3)  # GTK_LAYER_SHELL_LAYER_OVERLAY: above every window, panel and keyboard
        ls.gtk_layer_set_anchor(w, self.LEFT, 1)
        ls.gtk_layer_set_anchor(w, self.TOP, 1)
        ls.gtk_layer_set_exclusive_zone(w, -1)
        ls.gtk_layer_set_keyboard_interactivity(w, 0)
        visual = self.get_screen().get_rgba_visual()
        if visual is not None:
            self.set_visual(visual)
        css = Gtk.CssProvider()
        css.load_from_data(CSS)
        Gtk.StyleContext.add_provider_for_screen(self.get_screen(), css, Gtk.STYLE_PROVIDER_PRIORITY_APPLICATION)
        self.dot = Gtk.Box()
        self.dot.set_name("dot")
        self.dot.set_size_request(SIZE, SIZE)
        self.add(self.dot)
        self.set_default_size(SIZE, SIZE)
        self.connect("realize", lambda *_: click_through(self.get_window()))
        self.dot.show()
        self.x = self.y = 0.0
        self.shown = self.down = False
        self.blocked = {"presenting": False, "pattern": False}

    def update(self):
        visible = self.shown and not any(self.blocked.values())
        if visible:
            self.ls.gtk_layer_set_margin(self.w, self.LEFT, max(0, int(round(self.x - SIZE / 2))))
            self.ls.gtk_layer_set_margin(self.w, self.TOP, max(0, int(round(self.y - SIZE / 2))))
            ctx = self.dot.get_style_context()
            (ctx.add_class if self.down else ctx.remove_class)("down")
            if not self.get_visible():
                self.show()
                click_through(self.get_window())
        elif self.get_visible():
            self.hide()

    # One message from the hub (called on the GTK thread).
    def on_message(self, m):
        t = m.get("t")
        if t == "action":
            k = m.get("kind")
            if k == "hide":
                self.shown = self.down = False
            elif k in ("move", "down", "up") and "x" in m and "y" in m:
                self.x, self.y, self.shown = float(m["x"]), float(m["y"]), True
                if k != "move":
                    self.down = k == "down"
            else:
                return False
        elif t == "slides":
            self.blocked["presenting"] = bool(m.get("on") and m.get("deck"))
        elif t == "calib_pattern":
            self.blocked["pattern"] = bool(m.get("show"))
        else:
            return False
        self.update()
        return False

    def on_disconnect(self):
        self.shown = self.down = False
        self.update()
        return False


# Reads the hub's /display messages on a thread; reconnects every second while the hub is away.
def reader(overlay, host, port):
    while True:
        try:
            ws = WS(host, port, "/display")
            while True:
                m = json.loads(ws.recv_text())
                GLib.idle_add(overlay.on_message, m)
        except (WSClosed, OSError, ValueError):
            GLib.idle_add(overlay.on_disconnect)
            time.sleep(1.0)


def main():
    ap = argparse.ArgumentParser(description="hand cursor in front of every window (wlr layer-shell overlay)")
    ap.add_argument("--hub", default="127.0.0.1:8080", help="hub host:port")
    a = ap.parse_args()
    host, port = a.hub.rsplit(":", 1)
    overlay = Overlay()
    threading.Thread(target=reader, args=(overlay, host, int(port)), daemon=True).start()
    Gtk.main()


if __name__ == "__main__":
    main()
