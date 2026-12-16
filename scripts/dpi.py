"""Check fractional and high-DPI rendering in an isolated Xvfb session."""
import ctypes as c
import json
import os
from pathlib import Path
import struct
import subprocess
import sys
import tempfile

from smoke import cursor_hotspot, tiny_png, wait_for


class ClientMessage(c.Structure):
    _fields_ = [("type", c.c_int), ("serial", c.c_ulong), ("send_event", c.c_int),
                ("display", c.c_void_p), ("window", c.c_ulong), ("message_type", c.c_ulong),
                ("format", c.c_int), ("data", c.c_long * 5)]


class X11:
    def __init__(self):
        self.lib = c.CDLL("libX11.so.6")
        ptr, num, integer = c.c_void_p, c.c_ulong, c.c_int
        signatures = {
            "XOpenDisplay": (ptr, c.c_char_p),
            "XCloseDisplay": (integer, ptr),
            "XDefaultRootWindow": (num, ptr),
            "XCreateSimpleWindow": (num, ptr, num, integer, integer, c.c_uint, c.c_uint,
                                    c.c_uint, num, num),
            "XDestroyWindow": (integer, ptr, num),
            "XInternAtom": (num, ptr, c.c_char_p, integer),
            "XChangeProperty": (integer, ptr, num, num, num, integer, integer, c.c_char_p, integer),
            "XSetSelectionOwner": (integer, ptr, num, num, num),
            "XSendEvent": (integer, ptr, num, integer, c.c_long, ptr),
            "XSync": (integer, ptr, integer),
            "XGetImage": (ptr, ptr, num, integer, integer, c.c_uint, c.c_uint, num, integer),
            "XGetPixel": (num, ptr, integer, integer),
            "XDestroyImage": (integer, ptr),
        }
        for name, (result, *args) in signatures.items():
            function = getattr(self.lib, name)
            function.restype, function.argtypes = result, args
        self.display = self.lib.XOpenDisplay(None)
        assert self.display, "Run under Xvfb"
        self.root = self.lib.XDefaultRootWindow(self.display)
        self.serial = 0

    def atom(self, name):
        return self.lib.XInternAtom(self.display, name, False)

    def resource(self, dpi):
        data = f"Xft.dpi: {dpi}\n".encode()
        self.lib.XChangeProperty(self.display, self.root, self.atom(b"RESOURCE_MANAGER"),
                                 self.atom(b"STRING"), 8, 0, data, len(data))
        self.lib.XSync(self.display, False)

    def settings(self, dpi, window=None, endian="<"):
        self.serial += 1
        property_atom = self.atom(b"_XSETTINGS_SETTINGS")
        new = window is None
        if new:
            window = self.lib.XCreateSimpleWindow(self.display, self.root, 0, 0, 1, 1, 0, 0, 0)
        data = struct.pack(endian + "B3xII", int(endian == ">"), self.serial, 3)
        for kind, name, value in [
            (1, b"Net/ThemeName", struct.pack(endian + "I", 3) + b"ABC\0"),
            (2, b"Gtk/Color", struct.pack(endian + "4H", 0, 0, 0, 65535)),
            (0, b"Xft/DPI", struct.pack(endian + "i", dpi * 1024)),
        ]:
            data += struct.pack(endian + "BxH", kind, len(name)) + name + bytes(-len(name) % 4)
            data += struct.pack(endian + "I", self.serial) + value
        self.lib.XChangeProperty(self.display, window, property_atom, property_atom, 8, 0, data, len(data))
        if new:
            selection = self.atom(b"_XSETTINGS_S0")
            self.lib.XSetSelectionOwner(self.display, selection, window, 0)
            event = ClientMessage(type=33, display=self.display, window=self.root,
                                  message_type=self.atom(b"MANAGER"), format=32)
            event.data[1], event.data[2] = selection, window
            buffer = c.create_string_buffer(24 * c.sizeof(c.c_long))
            c.memmove(buffer, c.byref(event), c.sizeof(event))
            self.lib.XSendEvent(self.display, self.root, False, 1 << 17, buffer)
        self.lib.XSync(self.display, False)
        return window

    def destroy(self, window):
        self.lib.XDestroyWindow(self.display, window)
        self.lib.XSync(self.display, False)

    def pixel(self, window, x, y):
        image = self.lib.XGetImage(self.display, window, x, y, 1, 1, c.c_ulong(-1), 2)
        assert image, "Could not sample the viewer window"
        try:
            return self.lib.XGetPixel(image, 0, 0)
        finally:
            self.lib.XDestroyImage(image)


def main(binary, x11, root):
    config = root / "view"
    config.mkdir()
    (config / "config").write_text(
        "check_updates = false\nxresources = false\nwidth = 800\nheight = 600\n"
        "color.surface = #312345\ncolor.canvas = #452331\n")
    picture = root / "test.png"
    picture.write_bytes(tiny_png((210, 67, 150)))
    env = dict(os.environ, XDG_RUNTIME_DIR=str(root), XDG_CONFIG_HOME=str(root))

    def cli(*args):
        return subprocess.run([binary, *args], env=env, capture_output=True, text=True, timeout=15)

    def status():
        result = cli("status")
        return json.loads(result.stdout) if result.returncode == 0 else {}

    def xdo(*args):
        return subprocess.check_output(["xdotool", *map(str, args)], text=True, timeout=10)

    def geometry(window):
        fields = dict(line.split("=") for line in xdo("getwindowgeometry", "--shell", window).splitlines())
        return int(fields["WIDTH"]), int(fields["HEIGHT"])

    surface, canvas = 0x312345, 0x452331
    x11.resource(144)
    with subprocess.Popen([binary], env=env, stderr=subprocess.PIPE) as viewer:
        try:
            window = int(xdo("search", "--sync", "--onlyvisible", "--class", "^view$"))
            assert geometry(window) == (1200, 900)
            wait_for(lambda: x11.pixel(window, 4, 80) == surface)
            assert x11.pixel(window, 4, 100) == canvas

            manager = x11.settings(192)
            wait_for(lambda: x11.pixel(window, 4, 100) == surface)
            # The open button is at logical (409, 30) in the 600-wide window.
            xdo("windowfocus", window, "mousemove", "--window", window, 818, 60, "click", 1)
            xdo("type", picture)
            xdo("key", "Return")
            wait_for(lambda: status().get("kind") == "image")
            assert cli("actual").returncode == 0 and status()["zoom"] == 100
            wait_for(lambda: x11.pixel(window, 560, 472) == 0xd24396)
            assert x11.pixel(window, 559, 472) == canvas
            assert x11.pixel(window, 639, 472) == 0xd24396
            assert x11.pixel(window, 640, 472) == canvas

            xdo("mousemove", "--window", window, 600, 470, "keydown", "Control_L")
            wait_for(lambda: cursor_hotspot() == (10, 10))
            x11.settings(120, manager, endian=">")
            wait_for(lambda: cursor_hotspot() == (6, 6))
            wait_for(lambda: x11.pixel(window, 4, 80) == canvas)
            assert status()["zoom"] == 100
            xdo("keyup", "Control_L")
            x11.settings(-1, manager)
            wait_for(lambda: x11.pixel(window, 4, 80) == surface)
            assert x11.pixel(window, 4, 100) == canvas
            replacement = x11.settings(192)
            wait_for(lambda: x11.pixel(window, 4, 100) == surface)
            x11.destroy(manager)
            x11.destroy(replacement)
            wait_for(lambda: x11.pixel(window, 4, 100) == canvas)
            x11.resource("NaN")
            wait_for(lambda: x11.pixel(window, 4, 80) == canvas)
            assert cli("quit").returncode == 0
            assert viewer.wait(timeout=8) == 0 and not viewer.stderr.read()
        finally:
            if viewer.poll() is None:
                viewer.terminate()

    x11.settings(384)
    screen = tuple(map(int, xdo("getdisplaygeometry").split()))
    with subprocess.Popen([binary], env=env, stderr=subprocess.PIPE) as viewer:
        try:
            window = int(xdo("search", "--sync", "--onlyvisible", "--class", "^view$"))
            original = min(3200, screen[0]), min(2400, screen[1])
            assert geometry(window) == original
            wait_for(lambda: x11.pixel(window, 4, 230) == surface)
            assert x11.pixel(window, 4, 260) == canvas
            assert cli("fullscreen", "on").returncode == 0
            wait_for(lambda: geometry(window) == screen and x11.pixel(window, 4, 230) == canvas)
            assert cli("fullscreen", "off").returncode == 0
            wait_for(lambda: geometry(window) == original)
            assert cli("quit").returncode == 0
            assert viewer.wait(timeout=8) == 0 and not viewer.stderr.read()
        finally:
            if viewer.poll() is None:
                viewer.terminate()
    print("Session DPI, live XSETTINGS, scaled input, pixel-accurate images, and fullscreen passed.")


if __name__ == "__main__":
    x11 = X11()
    try:
        with tempfile.TemporaryDirectory(prefix="view-dpi-") as directory:
            main(Path(sys.argv[1]).resolve(), x11, Path(directory))
    finally:
        x11.lib.XCloseDisplay(x11.display)
