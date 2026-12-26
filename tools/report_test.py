"""Bug report test (F9, runtime/src/rt/report.c): plays scene 25, saves reports with the real key, the Esc
menu and the control channel, and checks every file.

    python tools/report_test.py [cost]
cost = instead: frame times with and without the history rings, and with 20 reports during play.
Writes scratchpad/report/. TEST_EXE picks the exe."""

import os
import re
import shutil
import struct
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import controls_test
import drive
import scenarios

OUT = os.path.join(drive.SCRATCH, "report")
FILES = ["camera.txt", "controls.cfg.txt", "graphics.cfg.txt", "report.txt", "run.txt", "screenshot.png", "twinstick.cfg.txt"]
rep = []


def check(label, ok, detail=""):
    rep.append(f"{'PASS' if ok else 'FAIL'}  {label}  {detail}"); print(rep[-1], flush=True)


def save_at(scene, out):
    tmp = os.path.join(out, "save"); shutil.copytree(drive.SAVES["user"][0], tmp)
    f = os.path.join(tmp, "ULUS10567DATA00", "3RDDATA.BIN")
    d = bytearray(open(f, "rb").read()); struct.pack_into("<I", d, 0xB9D8, 0xFFFF0000 | scene); open(f, "wb").write(d)
    return tmp


def start(tag, extra=None, scene=25, play=True):
    out = os.path.join(OUT, tag); shutil.rmtree(out, ignore_errors=True); os.makedirs(out)
    env = {"SR_TWINSTICK": "1", "SR_CAMSTYLE": "1", "SR_VPAD": "1", "SR_KEYLOG": "1", "SR_REPORTDIR": os.path.join(out, "bugreports")}
    env.update(extra or {})
    g = drive.Port(out, save_at(scene, out), extra_env=env)
    if play:
        scenarios.to_title_menu(g); g.press("cross"); g.wait(4); g.press("cross"); g.wait(25)
        g._cmd("vaxis 4 -32768"); g._cmd("vaxis 5 -32768")
    return g, out


def reports(out):
    d = os.path.join(out, "bugreports")
    return sorted(os.listdir(d)) if os.path.isdir(d) else []


def new_report(g, out, trigger, secs=6):
    """the folder a trigger makes, once its picture is complete"""
    old = set(reports(out)); trigger(); t0 = time.time()
    while time.time() - t0 < secs:
        time.sleep(0.2)
        t = open(os.path.join(out, "port.err"), errors="replace").read()
        new = [r for r in reports(out) if r not in old]
        if new and any(new[0] in l for l in t.splitlines() if l.startswith("report: Bug report")): return os.path.join(out, "bugreports", new[0])
    return None


def text(d, n): return open(os.path.join(d, n), "rb").read().decode("utf-8", "replace")


def main():
    import PIL.Image
    user, home, pc = os.environ["USERNAME"], os.environ["USERPROFILE"], os.environ["COMPUTERNAME"]
    controls_test.KEYS["f9"] = (0x78, 0x43, 0)
    g, out = start("main")
    try:
        # lines a player's log could hold: the profile path in several spellings, somebody else's
        dirty = [home + r"\Games\3rd\game.iso", home.replace("\\", "/") + "/x", home.replace("\\", "\\\\") + "\\\\y", home.upper() + "\\Z",
                 r"D:\Users\Somebody Else\a.txt", r"C:\Users\Public\b.txt", f"user {user} on {pc}.", f"x{user}x stays"]
        for i, l in enumerate(dirty): g.err.write(f"\nDIRTY{i} {l}\n")
        g.err.flush()
        kb = controls_test.Keys(controls_test.hwnd_of(g.p.pid))
        g.stick(128, 1, 200); g._cmd("vaxis 2 20000"); g.wait(1); g._cmd("vaxis 2 0"); g._cmd("btn 100 50"); g.wait(1.5)
        a = new_report(g, out, lambda: kb.tap("f9"))
        check("F9 makes a folder", a is not None, a or "")
        have = sorted(os.listdir(a)); check("all files", all(f in have for f in FILES), str(have))
        im = PIL.Image.open(os.path.join(a, "screenshot.png")); im.load()
        check("screenshot is a picture", im.size[0] >= 480 and len(im.convert("RGB").resize((48, 27)).getcolors(9999)) > 50, str(im.size))
        r = text(a, "report.txt"); print(r)
        for k in ("Version", "CPU", "Memory", "Windows", "Graphics", "Driver", "Window", "Scene"):
            m = re.search(rf"^{k}: +(\S.*)$", r, re.M); check(f"report.txt {k}", bool(m) and "?" not in m.group(1), m.group(1).strip() if m else "")
        check("scene is 25", re.search(r"^Scene: +25\r?$", r, re.M) is not None)
        stat = [l.split() for l in r.splitlines() if re.match(r"^ +\d+ +\d+ +\d+ +\d+ ms", l)]
        check("speed of the last seconds", len(stat) == 30 and 55 <= int(stat[-3][2]) <= 65, str(stat[-3:]))
        c = text(a, "camera.txt"); v = re.findall(r"^viewlog: .* ms (-?[\d.]+)\r$", c, re.M); p = re.findall(r"^movelog: .* btn (\w+) .* ms (-?[\d.]+)\r$", c, re.M)
        check("camera history", len(v) > 340 and len(p) == 720 and float(p[0][1]) < -10000, f"{len(v)} views, {len(p)} pad samples from {p[0][1]} ms")
        check("the L press is in it", any(int(b, 16) & 0x100 for b, _ in p))
        check("Aya is in it", len(re.findall(r"live 1", c)) > 1000)
        log = text(a, "run.txt"); got = {int(m[0]): m[1].strip() for m in re.findall(r"^DIRTY(\d) (.*)$", log, re.M)}
        for i, l in sorted(got.items()): print("  ", dirty[i], "->", l)
        check("profile path replaced", all(got[i].startswith("%USERPROFILE%") for i in range(4)))
        check("another profile's name replaced", got[4] == r"D:\Users\<user>\a.txt" and got[5] == dirty[5])
        check("user and computer name replaced", got[6] == "user <user> on <pc>.")
        whole = {f: open(os.path.join(a, f), "rb").read() for f in have}
        left = [f for f, b in whole.items() for w in (user, pc) if f != "screenshot.png" and re.search(rb"(?i)(?<![a-z0-9_])" + re.escape(w.encode()) + rb"(?![a-z0-9_])", b)]
        check("no user or computer name in any file", not left, str(left))
        check("nothing but the expected files", set(have) <= set(FILES) | {"cheats.cfg.txt"}, str(have))
        # the Esc menu's entry: from Resume two up (Quit, then the report)
        kb.tap("esc"); time.sleep(.6); kb.tap("up"); kb.tap("up"); g.wait(.3)
        b = new_report(g, out, lambda: kb.tap("enter")); g.shot("menu_saved"); kb.tap("esc"); g.wait(.6)
        check("Esc menu entry saves one", b is not None and b != a, b or "")
        before = {f: whole[f] for f in have}
        c1 = new_report(g, out, lambda: g._cmd("report")); g.shot("toast")
        check("control channel saves one", c1 is not None, c1 or "")
        check("older report untouched", all(open(os.path.join(a, f), "rb").read() == before[f] for f in have))
        # another key for it (Controls page: two up from the options' end), and the press that binds it saves nothing
        n0 = len(reports(out)); cfg = os.path.join(out, "controls.cfg")
        kb.tap("esc"); time.sleep(.5); kb.tap("down"); kb.tap("enter"); time.sleep(.5)
        for _ in range(10): kb.tap("up", .1)                  # Back, Reset, 7 options, then the last action
        g.shot("controls_page"); kb.tap("enter"); kb.tap("b"); time.sleep(.5); g.shot("controls_bound"); kb.tap("esc"); time.sleep(.3)
        g.shot("menu_key"); kb.tap("esc"); g.wait(1)
        check("bound to B on the Controls page", "bug_report = B, " in open(cfg).read())
        check("binding it saves no report", len(reports(out)) == n0)
        kb.tap("f9"); g.wait(1.5); check("F9 does nothing now", len(reports(out)) == n0)
        check("B saves one", new_report(g, out, lambda: kb.tap("b")) is not None)
        kb.tap("esc"); time.sleep(.5); kb.tap("down"); kb.tap("enter"); time.sleep(.5)
        for _ in range(10): kb.tap("up", .1)
        kb.tap("enter"); kb.tap("f9"); time.sleep(.5); kb.tap("esc"); time.sleep(.3); kb.tap("esc"); g.wait(1)
        # a folder of that second exists already
        now = time.time(); names = [time.strftime("%Y-%m-%d_%H-%M-%S", time.localtime(now + k)) for k in range(6)]
        for n in names: os.makedirs(os.path.join(out, "bugreports", n), exist_ok=True)
        g._cmd("report"); g.wait(3)
        check("a taken name gets a number", any(n + "_2" in reports(out) for n in names) and all(not os.listdir(os.path.join(out, "bugreports", n)) for n in names))
        # a very long log
        g.err.write(("x" * 99 + "\n") * 60000); g.err.flush()
        e = new_report(g, out, lambda: g._cmd("report"))
        log = text(e, "run.txt"); check("log capped", len(log) < 2.1 * 1024 * 1024 and "of the log left out" in log and "sdl3vk: init ok" in log, f"{len(log)} bytes")
        n0 = len(reports(out)); kb.down("f9"); g.wait(2.5); kb.up("f9"); g.wait(1)
        check("holding the key makes one", len(reports(out)) == n0 + 1)
        check("game still running", g.p.poll() is None)
    finally:
        g.close()
    # a controls.cfg from before, with the player's own F9
    out = os.path.join(OUT, "ownf9"); shutil.rmtree(out, ignore_errors=True); os.makedirs(out)
    open(os.path.join(out, "controls.cfg"), "w").write("binds_version = 2\nsquare = F9,  | x\n")
    g = drive.Port(out, None, extra_env={"SR_TWINSTICK": "1", "SR_KEYLOG": "1", "SR_REPORTDIR": os.path.join(out, "bugreports")})
    try:
        g.wait(8); controls_test.Keys(controls_test.hwnd_of(g.p.pid)).tap("f9"); g.wait(2)
        check("a player's own F9 stays", not reports(out) and "keys: buttons 0x8000" in open(os.path.join(out, "port.err"), errors="replace").read())
    finally:
        g.close()
    # not writable: "bugreports" is a file
    g, out = start("blocked", {"SR_REPORTDIR": os.path.join(OUT, "blocked", "bugreports")}, play=False)
    try:
        open(os.path.join(out, "bugreports"), "w").write("x")
        for _ in range(12): g._cmd("report"); g.wait(1)         # while the game boots
        t = open(os.path.join(out, "port.err"), errors="replace").read()
        check("folder can't be made: a message, no crash", "Bug report not saved: can't write" in t and g.p.poll() is None)
    finally:
        g.close()
    # all through booting and loading
    g, out = start("loading", play=False)
    try:
        for i in range(60):
            g._cmd("report"); g.press("cross"); g.wait(0.7)
        n = [r for r in reports(out)]
        full = [r for r in n if len(os.listdir(os.path.join(out, "bugreports", r))) >= 7]
        check("reports while booting / loading", g.p.poll() is None and len(n) > 10 and len(full) >= len(n) - 1, f"{len(n)} reports, {len(full)} complete")
        rs = [re.search(r"^Scene: +(.*?)\r", text(os.path.join(out, "bugreports", r), "report.txt"), re.M).group(1) for r in full]
        print("   scene while loading:", rs)
    finally:
        g.close()
    open(os.path.join(OUT, "result.txt"), "w").write("\n".join(rep) + "\n")
    print("%d/%d" % (sum(r.startswith("PASS") for r in rep), len(rep)))


def cost():
    """walk about for 40 s: rings off, rings on, 20 screenshots (F12), 20 reports (F9)"""
    import ctypes
    from ctypes import wintypes as w
    controls_test.KEYS["f9"] = (0x78, 0x43, 0)
    def cpu(h):
        t = [w.FILETIME() for _ in range(4)]
        ctypes.WinDLL("kernel32").GetProcessTimes(w.HANDLE(int(h)), *[ctypes.byref(x) for x in t])
        return sum(((x.dwHighDateTime << 32) | x.dwLowDateTime) / 1e7 for x in t[2:])
    for tag, env, key in (("off", {"SR_REPORTRING": "0"}, None), ("on", {}, None), ("off2", {"SR_REPORTRING": "0"}, None), ("on2", {}, None),
                          ("shots", {}, "f12"), ("reports", {}, "f9")):
        g, out = start("cost_" + tag, dict(env, SR_PACELOG="1", SR_INTERP="1", SR_INTERP_ADAPT="0"))
        try:
            kb = controls_test.Keys(controls_test.hwnd_of(g.p.pid)); g.wait(3)
            _, pos = controls_test.log_since(os.path.join(out, "port.err"), 0); c0 = cpu(g.p._handle)
            for i in range(20):
                g.stick(*((128, 1), (255, 128), (128, 255), (1, 128))[i % 4], 100); g._cmd("vaxis 2 %d" % (12000 if i % 2 else -12000))
                if key: kb.down(key); time.sleep(0.1); kb.up(key)
                else: g.wait(0.1)
                g.wait(1.9)
            c = cpu(g.p._handle) - c0; g._cmd("vaxis 2 0")
            t, _ = controls_test.log_since(os.path.join(out, "port.err"), pos)
            s = [(int(a), int(b), int(m)) for a, b, m in re.findall(r"SCREEN 5s: (\d+) frames, gaps >25ms (\d+), max (\d+) ms", t)]
            print("%-8s cpu %.2f s in 40 s; per 5 s: frames %s, gaps >25 ms %s, longest %s ms" % (tag, c, [x[0] for x in s], [x[1] for x in s], [x[2] for x in s]), flush=True)
            if key == "f9":
                r = reports(out); print("   %d reports, all complete: %s" % (len(r), all(set(FILES) <= set(os.listdir(os.path.join(out, "bugreports", d))) for d in r)))
        finally:
            g.close()


if __name__ == "__main__":
    cost() if "cost" in sys.argv else main()
