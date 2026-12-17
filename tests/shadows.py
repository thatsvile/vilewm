"""Headless scene shadow regression test. Requires grim, Pillow, GTK4 and gtk4-layer-shell."""
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import time
from contextlib import ExitStack

from io import BytesIO

from PIL import Image


def launch(*args):
    child = subprocess.Popen(args, stderr=log)
    stack.callback(child.wait)
    stack.callback(child.terminate)
    return child


def capture():
    time.sleep(.65)
    return Image.open(BytesIO(subprocess.check_output(["grim", "-t", "ppm", "-"])))


def client(mode):
    import ctypes
    import gi
    ctypes.CDLL("libgtk4-layer-shell.so.0")
    gi.require_version("Gtk", "4.0")
    gi.require_version("Gtk4LayerShell", "1.0")
    from gi.repository import Gtk, Gtk4LayerShell as Shell, GLib
    window = Gtk.Window(title="Shadow test", decorated=False)
    window.set_default_size(320, 120)
    if mode != "--window":
        Shell.init_for_window(window)
        Shell.set_namespace(window, "shadow-test")
        Shell.set_layer(window, Shell.Layer.TOP)
        if mode == "--bar":
            for edge in (Shell.Edge.TOP, Shell.Edge.LEFT, Shell.Edge.RIGHT):
                Shell.set_anchor(window, edge, True)
    window.present()
    GLib.MainLoop().run()


if sys.argv[1:] in (["--layer"], ["--window"], ["--bar"]):
    client(sys.argv[1])
    sys.exit()

binary = sys.argv[1] if len(sys.argv) > 1 else "build/vilewm"
with tempfile.TemporaryDirectory() as runtime, ExitStack() as stack:
    os.environ.update(XDG_RUNTIME_DIR=runtime, WAYLAND_DISPLAY="wayland-0",
                      WLR_BACKENDS="headless", WLR_HEADLESS_OUTPUTS="1",
                      WLR_RENDERER="pixman", GDK_BACKEND="wayland", GTK_A11Y="none",
                      GSK_RENDERER="cairo", XDG_CONFIG_HOME=runtime)
    log = stack.enter_context(open(Path(runtime) / "log", "w"))
    config = Path(runtime) / "config"
    base = """[session]
desktop-portals = false
[animations]
enabled = false
[appearance]
background = #ffffff
border = 0
corner-radius = 12
shadow-opacity = 1
shadow-softness = 0
shadow-color = #ff0000
shadow-offset-x = 8
shadow-offset-y = 8
shadows = false
[window-rule test]
title = Shadow test
open-floating = true
width = 320
height = 120
[layer-rule shadow-*]
shadows = true
corner-radius = 12
blur = true
"""
    config.write_text(base)
    launch(binary, "--config", config, "--no-effects")
    for _ in range(100):
        if (Path(runtime) / "wayland-0").exists():
            break
        time.sleep(.03)
    bar = launch(sys.executable, __file__, "--layer")
    image = capture()
    x, y = image.width // 2, image.height // 2
    white, red, blue = (255, 255, 255), (255, 0, 0), (0, 0, 255)
    assert image.getpixel((x, y + 67)) == red
    assert image.getpixel((x, y + 68)) == white
    assert image.getpixel((x + 167, y + 67)) == white
    assert image.getpixel((x + 167, y)) == red
    config.write_text(base.replace("blur = true", "blur = false"))
    strip = (x - 140, y + 60, x + 140, y + 80)
    assert capture().crop(strip).tobytes() == image.crop(strip).tobytes()
    config.write_text(base + "[layer-rule shadow-test]\noutput = HEADLESS-1\ncorner-radius = 0\n"
                      "[layer-rule shadow-test]\noutput = OTHER\nshadows = false\n")
    assert capture().getpixel((x + 167, y + 67)) == red
    config.write_text(base + "shadow-color = #0000ff\nshadow-offset-x = -8\nshadow-offset-y = 0\n")
    image = capture()
    assert image.getpixel((x - 167, y)) == blue
    assert image.getpixel((x + 167, y)) == white
    config.write_text(base + "shadow-softness = 8\n")
    image = capture()
    assert 0 < image.getpixel((x, y + 72))[1] < image.getpixel((x, y + 80))[1] < 255
    bar.terminate()
    bar.wait()
    assert capture().getpixel((x, y + 63)) == white
    config.write_text(base + "corner-radius = 0\nshadow-offset-x = 4\nshadow-offset-y = 4\n")
    bar = launch(sys.executable, __file__, "--bar")
    image = capture()
    assert image.getpixel((3, 123)) == white
    assert image.getpixel((4, 123)) == red
    assert image.getpixel((image.width - 1, 123)) == red
    assert image.getpixel((image.width - 1, 124)) == white
    config.write_text(base + "output = HEADLESS-1\ncorner-radius = 0\n"
                      "shadow-offset-x = 0\nshadow-offset-y = 4\n")
    image = capture()
    assert all(image.getpixel((i, 123)) == red for i in range(image.width))
    bar.terminate()
    bar.wait()
    launch(sys.executable, __file__, "--window")
    assert capture().getpixel((x, y + 65)) == white
    config.write_text(base.replace("shadows = false", "shadows = true"))
    assert capture().getpixel((x, y + 65)) == red
    print("Window and layer shadows passed")
