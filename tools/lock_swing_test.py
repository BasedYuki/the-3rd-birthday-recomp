"""How fast the view swings when L locks on to an enemy (#31): scene 34 has four leaping monsters around Aya.
    python tools/lock_swing_test.py run <tag> [style 0-2] [freeaim 0/1] [seed] [presses] [scene]
    python tools/lock_swing_test.py show <tag>...
run turns the camera by a random amount and presses L, over and over (TEST_EXE picks the exe, SW_MODE=hold: long
holds with fire, =hand: the right stick takes over in the middle of the swing; SR_TEST_INST=<n> for several at
once). show: the fastest turn of the view a frame (30 fps), who was locked on to, and how long the view took to
catch up with the game's own. Fights differ from run to run: compare 30 presses or more."""
import math, os, random, re, shutil, struct, sys
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import drive, scenarios
RUNS = os.path.join(drive.SCRATCH, "lockswing")


def run(tag, style="1", fa="1", seed="1", n="10", scene="34"):
    out = os.path.join(RUNS, tag); shutil.rmtree(out, ignore_errors=True); os.makedirs(out)
    tmp = os.path.join(out, "save"); shutil.copytree(drive.SAVES["user"][0], tmp)
    f = os.path.join(tmp, "ULUS10567DATA00", "3RDDATA.BIN")
    d = bytearray(open(f, "rb").read()); struct.pack_into("<I", d, 0xB9D8, 0xFFFF0000 | int(scene)); open(f, "wb").write(d)
    g = drive.Port(out, tmp, exe=os.environ.get("TEST_EXE", "ULUS10567_new"), extra_env={
        "SR_TWINSTICK": "1", "SR_CAMSTYLE": style, "SR_FREEAIM": fa, "SR_LOCKLOG": "1", "SR_VIEWLOG": "1",
        "SR_WINSIZE": "960x540", "SR_WIDESCREEN": "1", "SR_SCALE": "1", "SR_VPAD": "1"})
    R = random.Random(int(seed)); mode = os.environ.get("SW_MODE", "")
    try:
        scenarios.to_title_menu(g); g.press("cross"); g.wait(4); g.press("cross"); g.wait(18)
        for i in (0, 1, 2): g._cmd("patch %d 1" % i)     # no damage, ammo
        g.stick(128, 1, 100); g.wait(1.8); g.press("cross"); g.wait(1); g.stick(128, 1, 100); g.wait(2.8)
        g._cmd("vaxis 4 -32768"); g._cmd("vaxis 5 -32768"); g.shot("start")
        for k in range(int(n)):
            x = R.choice((-1, 1)) * R.randint(16000, 30000)
            g._cmd("vaxis 2 %d" % x); g.wait(R.uniform(.2, .9)); g._cmd("vaxis 2 0"); g.wait(0.35)
            g.err.write("\nMARK p%d\n" % k); g.err.flush()
            if mode == "hold": g._cmd("btn 100 40"); g.wait(0.5); g._cmd("btn 300 200"); g.wait(4.2)
            elif mode == "hand": g._cmd("btn 100 90"); g.wait(0.22); g._cmd("vaxis 2 %d" % -x); g.wait(0.5); g._cmd("vaxis 2 0"); g.wait(1.6)
            else: g._cmd("btn 100 54"); g.wait(1.7)
        g.shot("end")
    finally: g.close()


LOCK = re.compile(r"locklog: n \d+ tick (\d+) L\+(\d+) lock (\w+) ")
ENEMY = re.compile(r"locklog:   enemy (\w+) flags (\w+) at \S+ \S+ \S+: (\S+) away, up \S+, camera off \S+, view off (\S+)")
GAME = re.compile(r"viewlog: game's special view fov \S+ eye (\S+) (\S+) (\S+) tgt (\S+) (\S+) (\S+)")
VIEW = re.compile(r"viewlog: tick (\d+) yaw \S+ (\w+) eye (\S+) (\S+) (\S+) tgt (\S+) (\S+) (\S+)")


def look(m, i):
    x = [float(c) for c in m.groups()[i:i + 6]]; v = [x[3 + j] - x[j] for j in range(3)]; n = math.hypot(*v) or 1
    return [c / n for c in v]


def angle(a, b): return math.degrees(math.acos(max(-1, min(1, sum(x * y for x, y in zip(a, b))))))


def show(tags):
    turns = []; behind = locked = presses = never = 0; times = []
    for tag in tags:
        P = []
        for l in open(os.path.join(RUNS, tag, "port.err"), errors="replace"):
            if l.startswith("MARK"): P.append(dict(m=l.split()[1], who=None, off=None, en=[], turn=0, lag=[])); prev = raw = None; continue
            if not P: continue
            p = P[-1]; m = LOCK.match(l)
            if m:
                p["fresh"] = m[3] != "ffffffff" and p["who"] is None and int(m[2]) < 60
                if p["fresh"]: p["who"] = m[3]
                continue
            m = ENEMY.match(l)
            if m and p.get("fresh"):
                if m[1] == p["who"]: p["off"] = abs(float(m[4]))
                continue
            m = GAME.match(l)
            if m: raw = look(m, 0); continue
            m = VIEW.match(l)
            if m:
                v = look(m, 2)
                if prev: p["turn"] = max(p["turn"], angle(prev, v))
                if raw and m[2] == "special": p["lag"].append(angle(raw, v))
                prev = v; raw = None
        for p in P:
            presses += 1; locked += p["who"] is not None; behind += (p["off"] or 0) > 1.05; turns.append(p["turn"])
            s = p["lag"]; a = next((i for i, x in enumerate(s) if x > 3), None)
            t = None if a is None else next((i for i in range(a, len(s)) if max(s[i:i + 4]) <= 3), -1)
            if t is not None and t >= 0: times.append((t - a) / 30)
            never += t == -1
            print("  %-10s %-4s lock %-4s %4.0f deg off the view, fastest turn %3.0f a frame%s" % (tag, p["m"], p["who"], math.degrees(p["off"] or 0), p["turn"],
                  "" if t is None else ", caught up in %.2f s" % ((t - a) / 30) if t >= 0 else ", never caught up"))
    turns.sort(); print("%d presses, %d locked, %d more than 60 deg off the view | fastest turn a frame: median %.0f, worst %.0f, over 12: %d | catching up: longest %.2f s, never %d"
                        % (presses, locked, behind, turns[len(turns) // 2], turns[-1], sum(t > 12.5 for t in turns), max(times or [0]), never))


if __name__ == "__main__":
    if sys.argv[1] == "run": run(*sys.argv[2:])
    else: show(sys.argv[2:])
