"""Frames where the shown camera jumps: change of view direction (deg) and of the eye relative to Aya, beyond both neighbours.
Aya = how far she herself moved in that frame (a hit throws her; the camera then only seems to jump)."""
import math, os, re, sys
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import drive
def load(tag):
    rows, L, mk = [], None, ""; lp = lr = -999; wall = 1.0; notes = []
    for l in open(os.path.join(drive.SCRATCH, "camscan", tag, "port.err"), errors="replace"):
        if l.startswith("MARK "): mk = l.split()[1]; continue
        m = re.match(r"movelog: tick (\d+) .* btn (\w+)", l)
        if m:
            b = int(m.group(2), 16) & 0x100
            if b and not L: lp = int(m.group(1))
            if L and not b: lr = int(m.group(1))
            L = b; continue
        if l.startswith("WALL"): wall = float(l.split()[1]); continue
        if l.startswith("twinstick:") and ("cut" in l or "camera (" in l or "direction from" in l): notes.append(l[11:60].strip())
        m = re.match(r"viewlog: tick (\d+) yaw \S+ (\w+) eye (\S+) (\S+) (\S+) tgt (\S+) (\S+) (\S+) aya (\S+) (\S+) (\S+) lock (\w+)", l)
        if m and mk:
            v = [float(x) for x in m.group(3, 4, 5, 6, 7, 8, 9, 10, 11)]
            rows.append(dict(t=int(m.group(1)), s=m.group(2), e=v[:3], g=v[3:6], a=v[6:], lock=m.group(12) != "ffffffff", mk=mk, lp=lp, lr=lr, wall=wall, n=notes)); notes = []
    return rows
def ang(p, q):
    u = [p["g"][i] - p["e"][i] for i in range(3)]; v = [q["g"][i] - q["e"][i] for i in range(3)]
    c = sum(x * y for x, y in zip(u, v)) / ((math.hypot(*u) * math.hypot(*v)) or 1); return math.degrees(math.acos(max(-1, min(1, c))))
def rel(p, q): return math.dist([p["e"][i] - p["a"][i] for i in range(3)], [q["e"][i] - q["a"][i] for i in range(3)])
for tag in sys.argv[1:]:
    R = load(tag); D = [(0, 0)] + [(ang(p, q), rel(p, q)) for p, q in zip(R, R[1:])] + [(0, 0)]
    dist = sorted(math.dist(r["e"], r["g"]) for r in R)[len(R) // 2] if R else 0
    span = (R[-1]["t"] - R[0]["t"]) / 60 if R else 0
    ev = []
    for i in range(1, len(R) - 1):
        ra, re_ = D[i][0] - max(D[i - 1][0], D[i + 1][0]), D[i][1] - max(D[i - 1][1], D[i + 1][1])
        if ra > 4 or re_ > 0.12 * dist: ev.append((max(ra / 4, re_ / (0.12 * dist)), i, D[i]))
    print("== %s: %d frames, %.1f fps, eye distance %.0f, jumps %d" % (tag, len(R), len(R) / span if span else 0, dist, len(ev)))
    for _, i, d in sorted(ev, reverse=True)[:9]:
        r = R[i]; print("   %-11s turn %5.1f deg  eye %4.0f  Aya %4.0f  %-7s L+%-4d rel+%-4d lock %d wall %.2f  %s" % (r["mk"], d[0], d[1], math.dist(r["a"], R[i - 1]["a"]), r["s"], min(r["t"] - r["lp"], 9999), min(r["t"] - r["lr"], 9999), r["lock"], r["wall"], "; ".join(r["n"])[:80]))
