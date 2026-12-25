"""One continuous take, every frame's camera logged: aim start / release from several camera angles, turning
near walls, walking while turning. argv: tag scene|new style freeaim [part: aim|turn|tap]
new = a new game (first street, handgun, tutorial); tap = short L presses in a row, turning and walking.
AW_PRE="square:90 ..." presses buttons first (button[+button]:frames, or wait:seconds);
AW_SAVE=clear (with new): new game plus from the clear save, handgun up, rifles left / down, sniper right; AW_WEAPON=up|left|right|down picks from the weapon wheel (hold Square, press the direction).
Then: python tools/camera_jumps.py <tag>... SR_TEST_INST=<n> runs several at once (drive.py)."""
import os, shutil, struct, sys, time
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import drive, scenarios
tag, scene, style, fa = sys.argv[1], sys.argv[2] if sys.argv[2] == "new" else int(sys.argv[2]), sys.argv[3], sys.argv[4]; part = sys.argv[5] if len(sys.argv) > 5 else "aim"
out = os.path.join(drive.SCRATCH, "camscan", tag); shutil.rmtree(out, ignore_errors=True); os.makedirs(out)
tmp = os.path.join(out, "save"); shutil.copytree(drive.SAVES[os.environ.get("AW_SAVE", "user")][0], tmp)
f = os.path.join(tmp, "ULUS10567DATA00", "3RDDATA.BIN")
if scene != "new":
    d = bytearray(open(f, "rb").read()); struct.pack_into("<I", d, 0xB9D8, 0xFFFF0000 | scene); open(f, "wb").write(d)
env = {"SR_TWINSTICK": "1", "SR_CAMSTYLE": style, "SR_FREEAIM": fa, "SR_WINSIZE": "960x540", "SR_WIDESCREEN": "1", "SR_VPAD": "1",
       "SR_SCALE": "1", "SR_VIEWLOG": "1", "SR_MOVELOG": "1", "SR_AIMLOG": "1", "SR_WALLLOG": "1"}
env.update(dict(a.split("=", 1) for a in os.environ.get("AW_ENV", "").split() if "=" in a))
g = drive.Port(out, tmp, exe=os.environ.get("AW_EXE", "ULUS10567_new"), extra_env=env)
def rs(x, y, t):
    g._cmd("vaxis 2 %d" % x); g._cmd("vaxis 3 %d" % y); time.sleep(t); g._cmd("vaxis 2 0"); g._cmd("vaxis 3 0")
def mark(s): g.err.write("\nMARK %s\n" % s); g.err.flush()
try:
    scenarios.to_title_menu(g)
    if scene == "new" and os.environ.get("AW_SAVE") == "clear":   # new game plus: more weapons
        g.press("cross"); g.wait(4); g.press("cross"); g.wait(6)
        for _ in range(8): g.press("cross"); g.wait(2.5)
        g.wait(4)
    elif scene == "new":
        g.press("up"); g.wait(1)
        for _ in range(8): g.press("cross"); g.wait(2.5)
        g.wait(4)
    else:
        g.press("cross"); g.wait(4); g.press("cross"); g.wait(25)
    for w in os.environ.get("AW_PRE", "").split():
        b, n = w.split(":")
        if b == "wait": g.wait(float(n))
        else: g.press(b, int(n))
    w = os.environ.get("AW_WEAPON")
    if w:                                            # btn sends one mask at a time: Square, then both, then Square
        for m, t in ((drive.BTN["square"], 40), (drive.BTN["square"] | drive.BTN[w], 12), (drive.BTN["square"], 10)):
            g._cmd("btn %x %d" % (m, t)); g.wait(t / 60 - 0.03)
        g.wait(1.5)
    if w or os.environ.get("AW_PRE"): g.shot("weapon")
    g._cmd("vaxis 4 -32768"); g._cmd("vaxis 5 -32768"); g.shot("start")
    if part == "aim":
        for k, (x, t) in enumerate([(0, 0), (22000, .5), (22000, 1.0), (-22000, .8), (32000, 1.0), (-32000, .5)]):
            mark("stand%d" % k)
            if t: rs(x, 0, t); g.wait(0.25)
            g._cmd("btn 100 50"); g.wait(1.9)
        for k, (lx, ly) in enumerate([(128, 1), (255, 128), (128, 255), (1, 60)]):
            mark("walk%d" % k); rs(20000, 0, 0.4); g.stick(lx, ly, 130); g.wait(0.6); g._cmd("btn 100 40"); g.wait(2.0)
        g.shot("end")
    elif part == "tap":
        for k, (x, hold, gap) in enumerate([(0, 10, .3), (22000, 14, .2), (-26000, 20, .25), (0, 25, .1), (32000, 30, .15), (-32000, 8, .1)]):
            mark("tap%d" % k)
            for _ in range(4):
                if x: rs(x, 0, 0.35)
                g._cmd("btn 100 %d" % hold); g.wait(hold / 60 + gap)
            g.wait(0.6)
        for k, (lx, ly) in enumerate([(128, 1), (255, 128), (128, 255), (1, 128)]):
            mark("walktap%d" % k); g.stick(lx, ly, 200)
            for _ in range(4): rs(16000 if k % 2 else -16000, 0, 0.3); g._cmd("btn 100 16"); g.wait(0.5)
            g.wait(0.4)
        mark("trigger")                              # the analog trigger, pulled slowly
        for _ in range(3):
            for v in range(-32768, 32768, 8000): g._cmd("vaxis 4 %d" % v); g.wait(0.03)
            g.wait(0.9); g._cmd("vaxis 4 -32768"); g.wait(0.7)
        g.shot("end")
    else:
        mark("turn_stand"); rs(20000, 0, 5); g.wait(0.3); mark("turn_back"); rs(-28000, 0, 3); g.wait(0.3)
        mark("tilt"); rs(0, -20000, 1.2); rs(0, 20000, 2.4); rs(0, -20000, 1.0)
        for k, (lx, ly) in enumerate([(128, 1), (255, 128), (128, 255), (1, 128)]):
            mark("walkturn%d" % k); g.stick(lx, ly, 170); rs(18000 if k % 2 else -18000, 0, 2.8); g.wait(0.4)
        g.shot("end")
finally:
    g.close()
