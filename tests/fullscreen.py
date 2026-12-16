"""Run with python3 tests/fullscreen.py [binary]. Requires foot, grim, Xwayland and libX11."""
import json
import os
from pathlib import Path
import re
import socket
import subprocess
import sys
import tempfile
import time
from contextlib import ExitStack


def request(command="state"):
    with socket.socket(socket.AF_UNIX) as client:
        client.connect(str(ipc))
        client.sendall((command + "\n").encode())
        with client.makefile() as reader:
            return json.loads(reader.readline())


def check(color):
    time.sleep(.7)
    ppm = subprocess.check_output(["grim", "-t", "ppm", "-"])
    pixels = ppm.split(b"\n", 3)[3]
    count = pixels.count(bytes.fromhex(color))
    print(color, count)
    assert count > 1280 * 720 * (.99 if color != "aa2222" else .25)


def launch(*args, **kwargs):
    child = subprocess.Popen(args, **kwargs)
    stack.callback(child.wait)
    stack.callback(child.terminate)
    return child


with tempfile.TemporaryDirectory() as runtime, ExitStack() as stack:
    os.environ.update(XDG_RUNTIME_DIR=runtime, WAYLAND_DISPLAY="wayland-0",
                      WLR_BACKENDS="headless", WLR_HEADLESS_OUTPUTS="1", WLR_RENDERER="pixman")
    config = Path(runtime) / "config"
    config.write_text("[session]\ndesktop-portals = false\n[output HEADLESS-1]\nposition = 0,233\n")
    ipc = Path(runtime) / "wayland-0.vilewm.sock"
    log = stack.enter_context(open(Path(runtime) / "wm.log", "w"))
    wm = launch(sys.argv[1] if len(sys.argv) > 1 else "build/vilewm",
                "--config", config, "--no-effects", stderr=log)
    for i in range(100):
        if ipc.exists():
            break
        time.sleep(.05)
    for color, flags in [("aa2222", []), ("2255aa", ["-F"])]:
        launch("foot", "-c", "/dev/null", "-o", "colors-dark.background=" + color,
               *flags, "sleep", "30")
        check(color)
    state = request()
    tile, game = state["windows"]
    current, spare = state["outputs"][0]["workspaces"]
    for kind, item, color in [("window", tile, "aa2222"), ("window", game, "2255aa"),
                              ("workspace", spare, None), ("workspace", current, "2255aa")]:
        assert request(f"focus-{kind} {item['id']}")["ok"]
        if color:
            check(color)
        else:
            time.sleep(.3)

    display = re.search(r"Xwayland display (:[0-9]+)", Path(log.name).read_text())
    assert display
    os.environ["DISPLAY"] = display[1]
    fixture = Path(runtime) / "game"
    subprocess.run(["cc", Path(__file__).with_name("x11-game.c"), "-lX11", "-o", fixture], check=True)
    launch(fixture)
    check("33bb55")
    xgame = request()["windows"][-1]
    assert xgame["id"] != game["id"]
    for kind, item, color in [("window", tile, "aa2222"), ("window", xgame, "33bb55"),
                              ("workspace", spare, None), ("workspace", current, "33bb55")]:
        assert request(f"focus-{kind} {item['id']}")["ok"]
        if color:
            check(color)
        else:
            time.sleep(.3)
