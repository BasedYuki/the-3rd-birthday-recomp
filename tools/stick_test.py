"""The right stick turns the camera as soon as Aya can be played, without walking first (players' reports:
"right stick doesn't work after a mission / after starting the game"). Aya stands still all the time.

  home   20 s in a mission (scene 25), back to the HQ from the pause menu (another field of view there)
  open   a mission with a long opening scene (80)
  gun    the tank's gun (73): the right stick and the mouse aim the gun, the view isn't turned away from it

TEST_EXE picks the exe, a list of cases runs only those: python tools/stick_test.py home gun"""
import json, os, re, shutil, struct, subprocess, sys
from concurrent.futures import ThreadPoolExecutor
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import drive, scenarios

EXE = os.environ.get("TEST_EXE", "ULUS10567")
SCENE = {"home": 25, "open": 80, "gun": 73}


def start(case):
    out = os.path.join(drive.SCRATCH, "stick_test", case)
    shutil.rmtree(out, ignore_errors=True); os.makedirs(out)
    save = os.path.join(out, "save"); shutil.copytree(drive.SAVES["user"][0], save)     # a copy
    f = os.path.join(save, "ULUS10567DATA00", "3RDDATA.BIN"); d = bytearray(open(f, "rb").read())
    struct.pack_into("<I", d, 0xB9D8, 0xFFFF0000 | SCENE[case]); open(f, "wb").write(d)
    g = drive.Port(out, save, exe=EXE, extra_env={"SR_TWINSTICK": "1", "SR_CAMSTYLE": "1", "SR_FREEAIM": "1", "SR_WINSIZE": "960x540",
                                                  "SR_VPAD": "1", "SR_SCALE": "1", "SR_VIEWLOG": "1"})
    scenarios.to_title_menu(g); g.press("cross"); g.wait(4); g.press("cross"); g.wait(20)
    for _ in range(4): g.press("cross"); g.wait(1)
    return g, out


def turned(g, out, mark, act):
    """how far the view turned (rad) while act runs, and the share of frames on a camera that isn't ours"""
    log = os.path.join(out, "port.err"); g.err.flush(); at = os.path.getsize(log)
    act(); g.shot(mark)
    v = [(float(a), b) for a, b in re.findall(r"viewlog: tick \d+ yaw (\S+) (\w+)", open(log, errors="replace").read()[at:])]
    return sum(abs((b[0] - a[0] + 3.14159) % 6.28318 - 3.14159) for a, b in zip(v, v[1:])), sum(x[1] == "special" for x in v) / max(1, len(v))


def run(case):
    g, out = start(case); res = []
    def stick(x):
        def act(): g._cmd("vaxis 2 %d" % x); g.wait(1.5); g._cmd("vaxis 2 0"); g.wait(.3)
        return act
    def mouse():
        for _ in range(40): g._cmd("mouse 25 0"); g.wait(.03)
    try:
        if case == "home":
            g.wait(8); g.press("start"); g.wait(2)
            for k, w in (("up", .5), ("up", .5), ("cross", 1.5), ("cross", 15), ("cross", 3), ("start", 4), ("cross", 4)): g.press(k); g.wait(w)
        for name, act in (("right", stick(26000)), ("left", stick(-26000))) + ((("mouse", mouse),) if case == "gun" else ()):
            t, sp = turned(g, out, name, act)
            # the gun turns with the game's own camera: it moves, and the camera stays the game's
            ok = t > .15 and sp > .9 if case == "gun" else t > .8 and sp < .1
            res.append(("PASS" if ok else "FAIL", "%s: %s" % (case, name), "view turned %.2f rad, game's own camera %d%%" % (t, sp * 100)))
    finally:
        g.close()
    return res


def apart(case):
    """each case in a process and a run folder of its own (drive.py picks the folder by SR_TEST_INST)"""
    inst = (os.environ.get("SR_TEST_INST") or "9") + str(1 + list(SCENE).index(case))
    p = subprocess.run([sys.executable, os.path.abspath(__file__), "--one", case], capture_output=True, text=True, env=dict(os.environ, SR_TEST_INST=inst))
    last = (p.stdout.strip().splitlines() or [""])[-1]
    return json.loads(last) if last.startswith("[") else [("FAIL", case, "the test stopped: " + p.stderr.strip()[-300:])]


if __name__ == "__main__":
    if sys.argv[1:2] == ["--one"]: print(json.dumps(run(sys.argv[2]))); sys.exit()
    with ThreadPoolExecutor(3) as ex: R = [r for rs in ex.map(apart, sys.argv[1:] or list(SCENE)) for r in rs]
    for r in R: print("%s  %-14s %s" % tuple(r))
    bad = sum(r[0] != "PASS" for r in R); print("%d/%d" % (len(R) - bad, len(R))); sys.exit(bad > 0)
